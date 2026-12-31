/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The data path: TCP send/recv, datagram send/recv, and their sendto/
 * recvfrom/sendmsg/recvmsg LVO fronts. Registers per the NDK sfd; every
 * path takes the core lock around lwIP work and blocks via sb_wait_to
 * (which drops the lock).
 */

#include "sb_base.h"

#include <minlist.h>

#include <lwip/raw.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/ip.h>
#include <lwip/prot/ip4.h>
#include <lwip/inet_chksum.h>

#include <debug.h>

#include "netstack.h"
#include "netdev_if.h"
#include "netif_base.h"
#include "nsprof.h"

/* ----------------------------------------------------------------- send --- */

/* The block-or-bail tail shared by every "cannot write more right now" case
 * in sb_tcp_send: push queued data, then either bail out (nonblocking) or
 * sleep until progress/timeout. Returns TRUE to retry the send loop (lock
 * held); FALSE with *ret set to sb_tcp_send's final result (lock released). */
static BOOL sb_send_block(struct SocketBase *base, struct SbSocket *s,
                          LONG sent, BOOL dontwait, struct SbTimedWait *tw,
                          BOOL output, LONG *ret)
{
    if (output)
    {
        PERF_T0(&ns_perf, t_out);
        tcp_output(s->pcb.tcp);
        PERF_ADD(&ns_perf, NSP_SEND_OUTPUT, t_out);
    }
    if (dontwait)
    {
        netstack_unlock();
        *ret = sent > 0 ? sent : sb_fail(base, SB_EWOULDBLOCK);
        return FALSE;
    }
    PERF_T0(&ns_perf, t_sleep);
    LONG we = sb_wait_to(base, s->sndTimeoMs, tw);
    PERF_ADD(&ns_perf, NSP_SEND_SLEEP, t_sleep);
    if (we != 0)
    {
        netstack_unlock();
        *ret = sent > 0 ? sent : sb_fail(base, we);
        return FALSE;
    }
    return TRUE;
}

static LONG sb_tcp_send(struct SocketBase *base, struct SbSocket *s,
                        const UBYTE *buf, LONG len, LONG flags)
{
    KprintfT("[bsdsocket] %s: len %ld flags 0x%lx\n", __func__, len, (ULONG)flags);
    LONG sent = 0;
    BOOL dontwait = s->nonblock || (flags & SB_MSG_DONTWAIT);
    /* MSG_OOB: BSD semantics — the LAST byte of this write is urgent. The
     * mark is armed by flagging the tcp_write call that enqueues that byte;
     * if a nonblocking partial write never gets there, no mark is set and
     * the caller's retry (with MSG_OOB and the rest) arms it instead. */
    BOOL oob = (flags & SB_MSG_OOB) != 0 && len > 0;
    struct SbTimedWait tw = { 0, FALSE };
    LONG ret;

    PERF_T0(&ns_perf, t_lock);
    netstack_lock();
    PERF_ADD(&ns_perf, NSP_SEND_LOCKWAIT, t_lock);
    base->txSinceBlock = TRUE; /* see sb_rx_awaiting() */
    while (sent < len)
    {
        if (s->pcb.tcp == NULL || s->err != 0)
        {
            LONG e = s->err != 0 ? s->err : SB_EPIPE;
            netstack_unlock();
            if (sent > 0)
                return sent;
            return sb_fail(base, e);
        }
        if (s->shut_wr)
        {
            netstack_unlock();
            return sb_fail(base, SB_ESHUTDOWN);
        }
        if (s->connecting)
        {
            /* Hold sends until the connection is established. lwIP would
             * happily queue data in SYN_SENT, but the SYN-ACK shrinks
             * pcb->mss to the peer's MSS option and RESETS snd_wnd_max to
             * the raw handshake window (tcp_in.c), stranding pre-queued
             * full-MSS segments above the new mss_local (the fork's
             * tcp_write now retires such tails instead of asserting, but
             * queueing before ESTABLISHED stays wrong). Mirrors
             * sb_sock_writable, which reports not-writable while
             * connecting. */
            if (!sb_send_block(base, s, sent, dontwait, &tw, FALSE, &ret))
                return ret;
            continue;
        }
        if (!s->connected)
        {
            /* Never connected — a connect() that never left the ground (no
             * route) leaves a live pcb in CLOSED. tcp_write() there trips an
             * lwIP argument guard; BSD says ENOTCONN. Mirrors
             * sb_sock_writable, which reports not-writable in this state. */
            netstack_unlock();
            if (sent > 0)
                return sent;
            return sb_fail(base, SB_ENOTCONN);
        }

        ULONG avail = tcp_sndbuf(s->pcb.tcp);
        if (avail == 0)
        {
            if (!sb_send_block(base, s, sent, dontwait, &tw, TRUE, &ret))
                return ret;
            continue;
        }

        ULONG chunk = (ULONG)(len - sent);
        if (chunk > avail)
            chunk = avail;
        /* Cap the per-hold work: tcp_write memcpys the chunk into pbufs
         * and tcp_output pushes it to the driver, all under ns_Core — an
         * uncapped 64 KB chunk holds the lock long enough to starve RX
         * injection into ring overruns. 16 KB + the lock break below
         * bounds the hold. */
        if (chunk > 16384)
            chunk = 16384;

        u8_t wf = TCP_WRITE_FLAG_COPY;
        if ((LONG)(sent + (LONG)chunk) < len)
            wf |= TCP_WRITE_FLAG_MORE;
        else if (oob)
            wf |= TCP_WRITE_FLAG_URG; /* this chunk carries the urgent byte */

        PERF_T0(&ns_perf, t_write);
        err_t r = tcp_write(s->pcb.tcp, buf + sent, (u16_t)chunk, wf);
        PERF_ADD(&ns_perf, NSP_SEND_WRITE, t_write);
        if (r == ERR_MEM)
        {
            if (!sb_send_block(base, s, sent, dontwait, &tw, TRUE, &ret))
                return ret;
            continue;
        }
        if (r != ERR_OK)
        {
            netstack_unlock();
            if (sent > 0)
                return sent;
            return sb_fail(base, sb_map_err(r));
        }
        sent += (LONG)chunk;

        if (sent < len && netstack.ns_Core.ss_QueueCount > 0)
        {
            /* Lock break between chunks — but only when someone is
             * actually queued on ns_Core (the pri-10 unit task blocked
             * on RX injection): push what's queued and hand the FIFO
             * semaphore over. The racy ss_QueueCount read is safe: a
             * waiter arriving right after the check just waits out one
             * more chunk. The loop head re-validates the socket state
             * after the break. */
            PERF_T0(&ns_perf, t_out);
            tcp_output(s->pcb.tcp);
            PERF_ADD(&ns_perf, NSP_SEND_OUTPUT, t_out);
            netstack_unlock();
            PERF_T0(&ns_perf, t_relock);
            netstack_lock();
            PERF_ADD(&ns_perf, NSP_SEND_LOCKWAIT, t_relock);
        }
    }
    if (s->pcb.tcp != NULL)
    {
        PERF_T0(&ns_perf, t_out);
        tcp_output(s->pcb.tcp);
        PERF_ADD(&ns_perf, NSP_SEND_OUTPUT, t_out);
    }
    netstack_unlock();
    return sent;
}

/* Complete an IP_HDRINCL header the way the BSD/Linux kernels do — lwIP
 * itself transmits it verbatim. Per Linux raw(7): total length and header
 * checksum are ALWAYS set by the stack; source address and id are filled
 * only when the app left them zero. Core lock held (the id counter and the
 * route query rely on it). Returns 0 or an SB_* errno. */
static LONG sb_hdrincl_complete(struct SbSocket *s, struct pbuf *p,
                                const ip_addr_t *dst)
{
    static u16_t sb_hdrincl_id;

    /* the IPv4-only ip_route() macro discards its source argument */
    LWIP_UNUSED_ARG(s);

    if (p->len < IP_HLEN)
        return SB_EINVAL;

    struct ip_hdr *iphdr = (struct ip_hdr *)p->payload;
    u16_t hlen = IPH_HL_BYTES(iphdr);
    if (IPH_V(iphdr) != 4 || hlen < IP_HLEN || hlen > p->tot_len)
        return SB_EINVAL;

    IPH_LEN_SET(iphdr, lwip_htons(p->tot_len));

    if (IPH_ID(iphdr) == 0)
        IPH_ID_SET(iphdr, lwip_htons(++sb_hdrincl_id));

    if (ip4_addr_get_u32(&iphdr->src) == 0)
    {
        struct netif *nif = ip_route(&s->pcb.raw->local_ip, dst);
        if (nif == NULL)
            return SB_ENETUNREACH;
        const ip_addr_t *src = ip_netif_get_local_ip(nif, dst);
        if (src == NULL)
            return SB_ENETUNREACH;
        ip4_addr_copy(iphdr->src, *ip_2_ip4(src));
    }

    IPH_CHKSUM_SET(iphdr, 0);
    IPH_CHKSUM_SET(iphdr, inet_chksum(iphdr, hlen));

    return 0;
}

/* Room for the whole datagram: lwIP sends a datagram's fragments in one go
 * and ignores one the interface drops, so a datagram waits until the
 * interface can take all of it - blocking like Linux's UDP send buffer,
 * EWOULDBLOCK when nonblocking. @dst NULL means the connected peer; @len is
 * the payload. Core lock held; returns 0 with it held and *to resolved,
 * else an errno with it released. */
static LONG sb_dgram_room(struct SocketBase *base, struct SbSocket *s,
                          const ip_addr_t *dst, ULONG len, LONG flags,
                          const ip_addr_t **to)
{
    BOOL dontwait = s->nonblock || (flags & SB_MSG_DONTWAIT);
    struct SbTimedWait tw = { 0, FALSE };
    for (;;)
    {
        /* re-resolved per pass: the pcb may change while we sleep */
        *to = dst;
        ULONG l3len = len;
        if (s->type == SBT_UDP && s->pcb.udp != NULL)
        {
            if (*to == NULL)
                *to = &s->pcb.udp->remote_ip;
            l3len += UDP_HLEN;
        }
        else if (s->type == SBT_RAW && s->pcb.raw != NULL)
        {
            if (*to == NULL)
                *to = &s->pcb.raw->remote_ip;
            if ((raw_flags(s->pcb.raw) & RAW_FLAGS_HDRINCL) && l3len >= IP_HLEN)
                l3len -= IP_HLEN;
        }
        else
            return 0; /* no pcb: the send itself reports it */

        if (netifbase_tx_admit(ip_2_ip4(*to), l3len))
            return 0;
        if (dontwait)
        {
            netstack_unlock();
            return SB_EWOULDBLOCK;
        }
        sb_tx_want_space(s); /* enrol for the wake, then do the sleeping here */
        LONG we = sb_wait_to(base, s->sndTimeoMs, &tw);
        if (we != 0)
        {
            netstack_unlock();
            return we;
        }
    }
}

/* One datagram, gathered from @iov (@iovcnt pieces), to @dst/@port or to the
 * connected peer when @dst is NULL: everything send/sendto/sendmsg share past
 * argument parsing, for UDP and raw sockets alike. */
static LONG sb_dgram_send(struct SocketBase *base, struct SbSocket *s,
                          const struct sb_iovec *iov, ULONG iovcnt, LONG flags,
                          const ip_addr_t *dst, u16_t port)
{
    ULONG total = 0;
    for (ULONG i = 0; i < iovcnt; i++)
        total += iov[i].iov_len;
    KprintfT("[bsdsocket] %s: len %lu have_dst %ld port %lu\n", __func__, total, (LONG)(dst != NULL), (ULONG)port);
    if (total > 0xFFFF)
        return sb_fail(base, SB_EMSGSIZE);

    PERF_T0(&ns_perf, t_lock);
    netstack_lock();
    PERF_ADD(&ns_perf, NSP_SEND_LOCKWAIT, t_lock);
    /* no destination: valid only on a connected datagram socket - settled
     * before any wait for room */
    if (s->type == SBT_UDP && s->pcb.udp != NULL && dst == NULL &&
        !(s->pcb.udp->flags & UDP_FLAGS_CONNECTED))
    {
        netstack_unlock();
        return sb_fail(base, SB_EDESTADDRREQ);
    }
    const ip_addr_t *to;
    LONG room = sb_dgram_room(base, s, dst, total, flags, &to);
    if (room != 0)
        return sb_fail(base, room); /* lock already released */
    base->txSinceBlock = TRUE; /* see sb_rx_awaiting() */
    PERF_T0(&ns_perf, t_send);
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)total, PBUF_RAM);
    if (p == NULL)
    {
        netstack_unlock();
        return sb_fail(base, SB_ENOBUFS);
    }
    ULONG off = 0;
    for (ULONG i = 0; i < iovcnt; i++)
    {
        if (iov[i].iov_len != 0)
        {
            pbuf_take_at(p, iov[i].iov_base, (u16_t)iov[i].iov_len, (u16_t)off);
            off += iov[i].iov_len;
        }
    }

    LONG e = 0;
    err_t r = ERR_VAL;
    if (s->type == SBT_UDP && s->pcb.udp != NULL)
        r = dst != NULL ? udp_sendto(s->pcb.udp, p, dst, port)
                        : udp_send(s->pcb.udp, p);
    else if (s->type == SBT_RAW && s->pcb.raw != NULL)
    {
        if (raw_flags(s->pcb.raw) & RAW_FLAGS_HDRINCL)
            e = sb_hdrincl_complete(s, p, to);
        if (e == 0)
            r = dst != NULL ? raw_sendto(s->pcb.raw, p, dst)
                            : raw_send(s->pcb.raw, p);
    }

    pbuf_free(p);
    PERF_ADD(&ns_perf, NSP_UDP_SEND, t_send);
    netstack_unlock();

    if (e != 0)
        return sb_fail(base, e);
    if (r != ERR_OK)
        return sb_fail(base, sb_map_err(r));
    return (LONG)total;
}

LONG bsd_sendto(LONG sock asm("d0"), APTR buf asm("a0"), LONG len asm("d1"),
                LONG flags asm("d2"), APTR to asm("a1"), LONG tolen asm("d3"),
                struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: fd %ld len %ld flags 0x%lx\n", __func__, sock, len, (ULONG)flags);
    struct SbSocket *s = sb_fd_get(base, sock);
    if (s == NULL)
        return sb_fail(base, SB_EBADF);
    if (buf == NULL || len < 0)
        return sb_fail(base, SB_EINVAL);

    if (s->type == SBT_TCP)
        return sb_tcp_send(base, s, buf, len, flags);

    /* urgent data is a TCP concept; BSD refuses it on datagram sockets */
    if (flags & SB_MSG_OOB)
        return sb_fail(base, SB_EOPNOTSUPP);

    struct sb_iovec iov = { buf, (ULONG)len };
    if (to == NULL)
        return sb_dgram_send(base, s, &iov, 1, flags, NULL, 0);
    ip_addr_t ip;
    u16_t port;
    LONG e = sb_addr_in(to, tolen, &ip, &port);
    if (e != 0)
        return sb_fail(base, e);
    return sb_dgram_send(base, s, &iov, 1, flags, &ip, port);
}

LONG bsd_send(LONG sock asm("d0"), APTR buf asm("a0"), LONG len asm("d1"),
              LONG flags asm("d2"), struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: fd %ld len %ld flags 0x%lx\n", __func__, sock, len, (ULONG)flags);
    return bsd_sendto(sock, buf, len, flags, NULL, 0, base);
}

LONG bsd_sendmsg(LONG sock asm("d0"), APTR msg asm("a0"), LONG flags asm("d1"),
                 struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: sock=%ld flags=%ld\n", __func__, sock, flags);
    const struct sb_msghdr *mh = msg;
    struct SbSocket *s = sb_fd_get(base, sock);

    if (s == NULL)
        return sb_fail(base, SB_EBADF);
    if (mh == NULL || (mh->msg_iovlen != 0 && mh->msg_iov == NULL))
        return sb_fail(base, SB_EINVAL);
    /* ancillary data (SCM_RIGHTS etc.) is not supported; like 4.4BSD's
     * datagram output paths we free/ignore it rather than fail the send */
    if (mh->msg_control != NULL && mh->msg_controllen != 0)
        KprintfT("[bsdsocket] %s: msg_control ignored (%lu bytes)\n", __func__,
                 mh->msg_controllen);

    if (s->type == SBT_TCP)
    {
        /* stream: iovs are just consecutive sends. MSG_OOB marks the last
         * byte of the whole message, so only the final non-empty iov may
         * carry the flag down to sb_tcp_send. */
        ULONG lastiov = 0;
        if (flags & SB_MSG_OOB)
            for (ULONG i = 0; i < mh->msg_iovlen; i++)
                if (mh->msg_iov[i].iov_len != 0)
                    lastiov = i;

        LONG total = 0;
        for (ULONG i = 0; i < mh->msg_iovlen; i++)
        {
            const struct sb_iovec *iv = &mh->msg_iov[i];
            if (iv->iov_len == 0)
                continue;
            LONG f = ((flags & SB_MSG_OOB) && i != lastiov) ? flags & ~SB_MSG_OOB
                                                            : flags;
            LONG n = bsd_send(sock, iv->iov_base, (LONG)iv->iov_len, f, base);
            if (n < 0)
                return total > 0 ? total : -1;
            total += n;
            if ((ULONG)n < iv->iov_len)
                break;
        }
        return total;
    }

    /* urgent data is a TCP concept; BSD refuses it on datagram sockets */
    if (flags & SB_MSG_OOB)
        return sb_fail(base, SB_EOPNOTSUPP);

    /* datagram: one message from all iovs */
    if (mh->msg_name == NULL)
        return sb_dgram_send(base, s, mh->msg_iov, mh->msg_iovlen, flags, NULL, 0);
    ip_addr_t ip;
    u16_t port;
    LONG e = sb_addr_in(mh->msg_name, (LONG)mh->msg_namelen, &ip, &port);
    if (e != 0)
        return sb_fail(base, e);
    return sb_dgram_send(base, s, mh->msg_iov, mh->msg_iovlen, flags, &ip, port);
}

/* ----------------------------------------------------------------- recv --- */

/* A program that reads at least half its receive window within this time
 * may need a larger one. */
#define SB_RX_WINDOW_TICKS (250u / NETSTACK_TICK_MS)

/* Decide whether @s needs a larger receive window: the program has just read
 * @bytes. The window is what the peer may send before it hears from us again,
 * so on a fast or a long line a small one leaves the peer waiting. It is also
 * what a program that stops reading leaves in memory, so only reading makes it
 * grow. It doubles when, within SB_RX_WINDOW_TICKS, the program has read half
 * of it and has left less than half unread: then the program keeps up, and the
 * window may be what holds the connection back.
 * It never shrinks: the peer may already have sent what it was promised.
 * Core lock held. */
static void sb_rx_window(struct SbSocket *s, ULONG bytes)
{
    struct tcp_pcb *pcb = s->pcb.tcp;
    if (pcb == NULL || TCP_WND_MAX(pcb) == TCP_WND)
        return;

    ULONG now = s->rootBase->stackTicks;
    if (now - s->rxReadTick >= SB_RX_WINDOW_TICKS)
    {
        s->rxReadTick = now;
        s->rxReadBytes = 0;
    }
    s->rxReadBytes += bytes;

    ULONG half = TCP_WND_MAX(pcb) / 2;
    if (s->rxReadBytes < half || s->rxBytes >= half || netdevif_rx_memory_low())
        return;

    tcp_rcv_wnd_grow(pcb);
    s->rxReadTick = now;
    s->rxReadBytes = 0;
}

static LONG sb_tcp_recv(struct SocketBase *base, struct SbSocket *s,
                        UBYTE *buf, LONG len, LONG flags)
{
    KprintfT("[bsdsocket] %s: len %ld flags 0x%lx\n", __func__, len, (ULONG)flags);
    BOOL dontwait = s->nonblock || (flags & SB_MSG_DONTWAIT);
    BOOL peek = (flags & SB_MSG_PEEK) != 0;
    BOOL waitall = (flags & SB_MSG_WAITALL) != 0;
    LONG copied = 0;
    struct SbTimedWait tw = { 0, FALSE };

    /* MSG_OOB: read the single out-of-band byte (4.4BSD PRU_RCVOOB).
     * EINVAL when there is no unconsumed mark — never marked, byte already
     * read, mark passed, or SO_OOBINLINE (the byte is in-band then). MARKED
     * means the mark is known but its byte is still in flight: BSD returns
     * EWOULDBLOCK there; we soften that to a bounded wait on blocking
     * sockets (strictly more useful, and probes still can't hang — NONE is
     * an immediate EINVAL). */
    if (flags & SB_MSG_OOB)
    {
        if (s->oobInline || len < 1)
            return sb_fail(base, SB_EINVAL);
        netstack_lock();
        for (;;)
        {
            if (s->oobState == SB_OOB_HAVE)
            {
                buf[0] = s->oobByte;
                if (!peek)
                    s->oobState = SB_OOB_READ;
                netstack_unlock();
                return 1;
            }
            if (s->oobState != SB_OOB_MARKED)
            {
                netstack_unlock();
                return sb_fail(base, SB_EINVAL);
            }
            if (s->err != 0)
            {
                LONG e = s->err;
                s->err = 0;
                netstack_unlock();
                return sb_fail(base, e);
            }
            if (s->rxeof || s->shut_rd || s->pcb.tcp == NULL)
            {
                netstack_unlock();
                return sb_fail(base, SB_EINVAL); /* the byte is never coming */
            }
            if (dontwait)
            {
                netstack_unlock();
                return sb_fail(base, SB_EWOULDBLOCK);
            }
            sb_rx_awaiting(base);
            LONG we = sb_wait_to(base, s->rcvTimeoMs, &tw);
            if (we != 0)
            {
                netstack_unlock();
                return sb_fail(base, we);
            }
        }
    }

    PERF_T0(&ns_perf, t_lock);
    netstack_lock();
    PERF_ADD(&ns_perf, NSP_RECV_LOCKWAIT, t_lock);

    /* A consuming read that STARTS at the urgent mark passes it: what
     * follows is post-mark data (SIOCATMARK read 1 between the calls). A
     * read that merely REACHES the mark stops there instead (below). */
    if (!peek && s->oobMarkDist == 0 &&
        (s->oobState == SB_OOB_HAVE || s->oobState == SB_OOB_READ))
        s->oobState = SB_OOB_NONE;

    for (;;)
    {
        while (s->rxq == NULL)
        {
            if (s->rxeof || s->shut_rd)
            {
                netstack_unlock();
                return copied;
            }
            if (s->err != 0)
            {
                LONG e = s->err;
                netstack_unlock();
                if (copied > 0)
                    return copied;
                s->err = 0;
                return sb_fail(base, e);
            }
            if (s->pcb.tcp == NULL)
            {
                netstack_unlock();
                return copied; /* orderly gone */
            }
            if (!s->connected && !s->connecting)
            {
                netstack_unlock();
                if (copied > 0)
                    return copied;
                return sb_fail(base, SB_ENOTCONN);
            }
            if (copied > 0 && !waitall)
            {
                netstack_unlock();
                return copied;
            }
            if (dontwait)
            {
                netstack_unlock();
                if (copied > 0)
                    return copied;
                return sb_fail(base, SB_EWOULDBLOCK);
            }
            sb_rx_awaiting(base);
            PERF_T0(&ns_perf, t_sleep);
            LONG we = sb_wait_to(base, s->rcvTimeoMs, &tw);
            PERF_ADD(&ns_perf, NSP_RECV_SLEEP, t_sleep);
            if (we != 0)
            {
                netstack_unlock();
                if (copied > 0)
                    return copied;
                return sb_fail(base, we);
            }
        }

        /* Reads never cross the urgent mark (BSD): clamp this pass to the
         * mark distance and stop there. A peek sitting exactly AT the mark
         * is the one exception — it sees post-mark data without passing
         * the mark (non-consuming). */
        LONG lim = len;
        BOOL hitmark = FALSE;
        if ((s->oobState == SB_OOB_HAVE || s->oobState == SB_OOB_READ) &&
            (s->oobMarkDist > 0 || !peek) &&
            s->oobMarkDist <= (ULONG)(len - copied))
        {
            lim = copied + (LONG)s->oobMarkDist;
            hitmark = TRUE;
        }

        if (peek)
        {
            /* non-destructive; pbuf_copy_partial walks per-pbuf len fields
             * but takes a u16 count — cap the peek */
            ULONG want = (ULONG)(lim - copied);
            if (want > s->rxBytes)
                want = s->rxBytes;
            if (want > 0xFFFF)
                want = 0xFFFF;
            pbuf_copy_partial(s->rxq, buf + copied, (u16_t)want, 0);
            copied += (LONG)want;
            break;
        }

        /* Consume head pbufs. The memcpy dominates (up to 64 KB per call)
         * and under ns_Core it stalls RX injection — so detach a run of
         * whole pbufs under the lock, copy with the lock RELEASED, then
         * free and acknowledge the window in one short re-acquired section
         * (ndo_RxRelease and tcp_recved must run under the lock). Only
         * per-pbuf len fields are trusted for accounting: the chain-wide
         * tot_len is u16, which the backlog under a 256 KB+ window
         * overflows. */
        ULONG acked = 0;
        while (copied < lim && s->rxq != NULL)
        {
            struct pbuf *run = s->rxq;
            struct pbuf *last = NULL;
            ULONG take = 0;
            for (struct pbuf *p = run;
                 p != NULL && take + p->len <= (ULONG)(lim - copied) && take + p->len <= 0xFFFF;
                 p = p->next)
            {
                take += p->len;
                last = p;
            }

            if (last == NULL)
            {
                /* the head pbuf alone exceeds the remaining request:
                 * partial consume in place, at most one buffer's worth */
                struct pbuf *h = run;
                ULONG n = (ULONG)(lim - copied);
                pbuf_copy_partial(h, buf + copied, (u16_t)n, 0);
                copied += (LONG)n;
                s->rxBytes -= n;
                if (s->oobState == SB_OOB_HAVE || s->oobState == SB_OOB_READ)
                    s->oobMarkDist -= n;
                pbuf_remove_header(h, n);
                acked += n;
                continue; /* copied == lim now; the loop exits */
            }

            /* unlink the run — exclusively ours once detached */
            s->rxq = last->next;
            if (s->rxq == NULL)
                s->rxqTail = NULL;
            last->next = NULL;
            s->rxBytes -= take;
            /* mark bookkeeping under THIS lock hold: the copy below runs
             * unlocked, and a new mark latched meanwhile measures its
             * distance from the already-shrunk queue — it must not be
             * decremented for this run's bytes as well */
            if (s->oobState == SB_OOB_HAVE || s->oobState == SB_OOB_READ)
                s->oobMarkDist -= take;

            netstack_unlock();
            PERF_T0(&ns_perf, t_copy);
            ULONG off = 0;
            for (struct pbuf *p = run; p != NULL; p = p->next)
            {
                pbuf_copy_partial(p, buf + copied + off, p->len, 0);
                off += p->len;
            }
            PERF_ADD(&ns_perf, NSP_RECV_COPY, t_copy);
            PERF_T0(&ns_perf, t_relock);
            netstack_lock();
            PERF_ADD(&ns_perf, NSP_RECV_LOCKWAIT, t_relock);
            copied += (LONG)take;

            struct pbuf *p = run;
            while (p != NULL)
            {
                struct pbuf *nx = p->next;
                p->next = NULL;
                pbuf_free(p);
                p = nx;
            }
            acked += take;
        }

        /* One window update for the whole drain pass instead of one per run:
         * shortens the app-task lock hold (which starves RX injection) and
         * coalesces the ACK/tcp_output burst. Flushed here — before the loop
         * either blocks in sb_wait_to or breaks to return — so the receive
         * window never stays closed across a wait. tcp_recved takes a u16, so
         * a >64 KB drain is emitted in <=0xFFFF chunks. */
        if (acked > 0)
        {
            PERF_T0(&ns_perf, t_ack);
            sb_rx_window(s, acked); /* first: tcp_recved announces the result */
            while (acked > 0 && s->pcb.tcp != NULL)
            {
                u16_t n = (acked > 0xFFFF) ? 0xFFFF : (u16_t)acked;
                tcp_recved(s->pcb.tcp, n);
                acked -= n;
            }
            PERF_ADD(&ns_perf, NSP_RECV_ACKFLUSH, t_ack);
        }

        if (hitmark && copied >= lim)
            break; /* stopped at the urgent mark: hard break, even for MSG_WAITALL */
        if (copied >= len || !waitall)
            break;
    }
    netstack_unlock();
    return copied;
}

/* Block until a datagram is queued on @s. On success returns the head SbDgram
 * with the core lock HELD — the caller consumes it and calls netstack_unlock().
 * On failure returns NULL with the lock released and *err set. */
static struct SbDgram *sb_dgram_wait(struct SocketBase *base, struct SbSocket *s,
                                     LONG flags, LONG *err)
{
    KprintfT("[bsdsocket] %s: flags 0x%lx\n", __func__, (ULONG)flags);
    BOOL dontwait = s->nonblock || (flags & SB_MSG_DONTWAIT);
    struct SbTimedWait tw = { 0, FALSE };

    netstack_lock();
    while (s->ndgrams == 0)
    {
        if (s->err != 0)
        {
            *err = s->err;
            s->err = 0;
            netstack_unlock();
            return NULL;
        }
        if (dontwait)
        {
            netstack_unlock();
            *err = SB_EWOULDBLOCK;
            return NULL;
        }
        sb_rx_awaiting(base);
        LONG we = sb_wait_to(base, s->rcvTimeoMs, &tw);
        if (we != 0)
        {
            netstack_unlock();
            *err = we;
            return NULL;
        }
    }
    return (struct SbDgram *)s->dgrams.mlh_Head;
}

/* pop a consumed datagram off @s's queue and free it. Core lock held. */
static void sb_dgram_drop(struct SocketBase *root, struct SbSocket *s,
                          struct SbDgram *d)
{
    RemoveMinNode(&d->node);
    s->ndgrams--;
    pbuf_free(d->p);
    FreePooled(root->sockPool, d, sizeof(struct SbDgram));
}

static LONG sb_dgram_recv(struct SocketBase *base, struct SbSocket *s,
                          UBYTE *buf, LONG len, LONG flags,
                          APTR from, LONG *fromlen)
{
    KprintfT("[bsdsocket] %s: len %ld flags 0x%lx\n", __func__, len, (ULONG)flags);
    BOOL peek = (flags & SB_MSG_PEEK) != 0;
    struct SocketBase *root = SB_ROOT(base);
    LONG err = 0;

    struct SbDgram *d = sb_dgram_wait(base, s, flags, &err);
    if (d == NULL)
        return sb_fail(base, err);

    ULONG n = d->p->tot_len;
    if (n > (ULONG)len)
        n = (ULONG)len; /* excess is discarded, BSD-style */
    pbuf_copy_partial(d->p, buf, (u16_t)n, 0);

    ULONG addr = d->addr;
    UWORD port = d->port;

    if (!peek)
        sb_dgram_drop(root, s, d);
    netstack_unlock();

    sb_addr_out(from, fromlen, addr, port);
    return (LONG)n;
}

/* recvmsg for datagram sockets: scatter the head datagram straight from its
 * pbuf chain across the caller's iovs — no bounce buffer, no size cap. Excess
 * beyond the total iov space is dropped and flagged with MSG_TRUNC. */
static LONG sb_dgram_recvmsg(struct SocketBase *base, struct SbSocket *s,
                             struct sb_msghdr *mh, LONG flags)
{
    KprintfT("[bsdsocket] %s: flags 0x%lx\n", __func__, (ULONG)flags);
    BOOL peek = (flags & SB_MSG_PEEK) != 0;
    struct SocketBase *root = SB_ROOT(base);
    LONG err = 0;

    struct SbDgram *d = sb_dgram_wait(base, s, flags, &err);
    if (d == NULL)
        return sb_fail(base, err);

    ULONG total = d->p->tot_len; /* datagram length is u16-bounded */
    ULONG addr = d->addr;
    UWORD port = d->port;

    ULONG off = 0;
    for (ULONG i = 0; i < mh->msg_iovlen && off < total; i++)
    {
        struct sb_iovec *iv = &mh->msg_iov[i];
        if (iv->iov_len == 0)
            continue;
        ULONG want = total - off;
        ULONG chunk = iv->iov_len < want ? iv->iov_len : want;
        pbuf_copy_partial(d->p, iv->iov_base, (u16_t)chunk, (u16_t)off);
        off += chunk;
    }
    if (off < total)
        mh->msg_flags |= SB_MSG_TRUNC;

    if (!peek)
        sb_dgram_drop(root, s, d);
    netstack_unlock();

    /* sender address, value-result: honour the caller's namelen */
    if (mh->msg_name != NULL)
    {
        LONG namelen = (LONG)mh->msg_namelen;
        sb_addr_out(mh->msg_name, &namelen, addr, port);
        mh->msg_namelen = (ULONG)namelen;
    }
    else
    {
        mh->msg_namelen = 0;
    }
    return (LONG)off;
}

LONG bsd_recvfrom(LONG sock asm("d0"), APTR buf asm("a0"), LONG len asm("d1"),
                  LONG flags asm("d2"), APTR addr asm("a1"), APTR addrlen asm("a2"),
                  struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: fd %ld len %ld flags 0x%lx\n", __func__, sock, len, (ULONG)flags);
    struct SbSocket *s = sb_fd_get(base, sock);
    if (s == NULL)
        return sb_fail(base, SB_EBADF);
    if (buf == NULL || len < 0)
        return sb_fail(base, SB_EINVAL);

    if (s->type == SBT_TCP)
    {
        LONG r = sb_tcp_recv(base, s, buf, len, flags);
        if (r >= 0 && addr != NULL && addrlen != NULL)
        {
            netstack_lock();
            ULONG a;
            UWORD p;
            sb_peer_ip(s, &a, &p);
            netstack_unlock();
            sb_addr_out(addr, addrlen, a, p);
        }
        return r;
    }
    /* urgent data is a TCP concept; BSD refuses it on datagram sockets */
    if (flags & SB_MSG_OOB)
        return sb_fail(base, SB_EOPNOTSUPP);
    return sb_dgram_recv(base, s, buf, len, flags, addr, addrlen);
}

LONG bsd_recv(LONG sock asm("d0"), APTR buf asm("a0"), LONG len asm("d1"),
              LONG flags asm("d2"), struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: fd %ld len %ld flags 0x%lx\n", __func__, sock, len, (ULONG)flags);
    return bsd_recvfrom(sock, buf, len, flags, NULL, NULL, base);
}

LONG bsd_recvmsg(LONG sock asm("d0"), APTR msg asm("a0"), LONG flags asm("d1"),
                 struct SocketBase *base asm("a6"))
{
    KprintfT("[bsdsocket] %s: sock=%ld flags=%ld\n", __func__, sock, flags);
    struct sb_msghdr *mh = msg;
    struct SbSocket *s = sb_fd_get(base, sock);

    if (s == NULL)
    {
        sb_set_errno(base, SB_EBADF);
        return -1;
    }
    if (mh == NULL || (mh->msg_iovlen != 0 && mh->msg_iov == NULL))
    {
        sb_set_errno(base, SB_EINVAL);
        return -1;
    }

    /* no ancillary data is ever produced */
    mh->msg_flags = 0;
    mh->msg_controllen = 0;

    if (s->type == SBT_TCP)
    {
        LONG total = 0;
        for (ULONG i = 0; i < mh->msg_iovlen; i++)
        {
            struct sb_iovec *iv = &mh->msg_iov[i];
            if (iv->iov_len == 0)
                continue;
            LONG n = bsd_recv(sock, iv->iov_base, (LONG)iv->iov_len,
                              flags | (total > 0 ? SB_MSG_DONTWAIT : 0), base);
            if (n < 0)
                return total > 0 ? total : -1;
            total += n;
            if (n == 0 || (ULONG)n < iv->iov_len)
                break;
        }
        mh->msg_namelen = 0; /* stream sockets report no sender address */
        return total;
    }

    /* datagram: scatter the whole datagram across the iovs straight from its
     * pbuf chain, flagging (MSG_TRUNC) and dropping any excess */
    return sb_dgram_recvmsg(base, s, mh, flags);
}
