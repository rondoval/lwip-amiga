/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Socket objects, lwIP raw-API callbacks, readiness and blocking.
 *
 * Everything here runs under the netstack core lock: API entry points take
 * it, and every callback (driver RX, stack-task timers, DNS) already holds
 * it. That single fact makes the state machines plain sequential code.
 */

#include "sb_base.h"

#include <minlist.h>
#include <stddef.h> /* offsetof */

#include <lwip/netif.h>
#include <lwip/raw.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>

#include <debug.h>

#include "netstack.h"
#include "netif_base.h"

LONG sb_map_err(signed char e)
{
    KprintfT("[bsdsocket] %s: e=%ld\n", __func__, (LONG)e);
    switch (e)
    {
    case ERR_OK:
        return 0;
    case ERR_MEM:
    case ERR_BUF:
        return SB_ENOBUFS;
    case ERR_TIMEOUT:
        return SB_ETIMEDOUT;
    case ERR_RTE:
        return SB_ENETUNREACH;
    case ERR_VAL:
    case ERR_ARG:
        return SB_EINVAL;
    case ERR_WOULDBLOCK:
        return SB_EWOULDBLOCK;
    case ERR_USE:
        return SB_EADDRINUSE;
    case ERR_ALREADY:
        return SB_EALREADY;
    case ERR_ISCONN:
        return SB_EISCONN;
    case ERR_CONN:
        return SB_ENOTCONN;
    case ERR_ABRT:
        return SB_ECONNABORTED;
    case ERR_RST:
        return SB_ECONNRESET;
    case ERR_CLSD:
        return SB_ESHUTDOWN;
    default:
        return SB_EINVAL;
    }
}

/* ------------------------------------------------------------- ownership --- */

struct SocketBase *sb_owner_first(struct SbSocket *s)
{
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
        if (s->owners[i].base != NULL)
            return s->owners[i].base;
    return NULL;
}

BOOL sb_owner_incref(struct SbSocket *s, struct SocketBase *b)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx b=0x%08lx\n", __func__, (ULONG)s, (ULONG)b);
    struct SbOwnerRef *slot = NULL;
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
    {
        if (s->owners[i].base == b)
        {
            s->owners[i].fdrefs++;
            return TRUE;
        }
        if (slot == NULL && s->owners[i].base == NULL)
            slot = &s->owners[i];
    }
    if (slot == NULL)
        return FALSE; /* SB_SOCK_OWNERS distinct owners already */
    slot->base = b;
    slot->fdrefs = 1;
    return TRUE;
}

void sb_owner_decref(struct SbSocket *s, struct SocketBase *b)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx b=0x%08lx\n", __func__, (ULONG)s, (ULONG)b);
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
    {
        if (s->owners[i].base == b)
        {
            if (--s->owners[i].fdrefs == 0)
                s->owners[i].base = NULL;
            return;
        }
    }
}

/* Wakes are collected, not sent. Signal() is the expensive part of a wake
 * (it runs under Disable(), and on a PiStorm that is two writes to INTENA
 * across the Amiga bus), and one lock hold of the driver's task delivers a
 * whole batch of segments or ACKs to the same socket. So a wake only ORs
 * its bits into the opener's wakeMask and links the opener here; the
 * outermost netstack_unlock of the hold calls sb_wake_flush through
 * netstack.ns_WakeFlush, which sends each opener one Signal().
 *
 * Nothing is lost by the delay: a waiter re-tests its condition under the
 * core lock, which it cannot take before the hold that posted the wake has
 * flushed. The list is empty whenever the lock is free, so an opener is
 * never on it when LibClose frees its base.
 *
 * The flush also leaves out a Signal() that would change nothing: when every
 * bit owed is still pending in the task (tc_SigRecvd), the task has not
 * consumed its last wake - it is ready and has not run, or it is running and
 * has not blocked since - and exec would set bits that are set and wake
 * nobody. A receiver that keeps up without sleeping, or one that cannot run
 * while a higher-priority driver task delivers frame after frame, then costs
 * one Signal() per time it actually sleeps instead of one per frame. Reading
 * the cell needs no Disable(): a bit is only ever cleared by its own task (in
 * Wait(), or by the SetSignal() of the wait pattern, which runs under the
 * lock we hold), and a task that clears it after we looked re-tests its
 * condition behind our lock hold, exactly as if the Signal() had been sent
 * and consumed. */
static struct SocketBase *sb_wakeHead;

static void sb_wake_flush(void)
{
    struct SocketBase *b = sb_wakeHead;
    sb_wakeHead = NULL;
    while (b != NULL)
    {
        struct SocketBase *next = b->wakeNext;
        ULONG mask = b->wakeMask;
        b->wakeNext = NULL;
        b->wakeMask = 0;
        if ((b->task->tc_SigRecvd & mask) != mask)
            Signal(b->task, mask);
        b = next;
    }
}

static void sb_wake_post(struct SocketBase *b, ULONG mask)
{
    if (mask == 0)
        return;
    if (b->wakeMask == 0)
    {
        b->wakeNext = sb_wakeHead;
        sb_wakeHead = b;
        netstack.ns_WakeFlush = sb_wake_flush;
    }
    b->wakeMask |= mask;
}

void sb_wake(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    /* Wake every owner: normally one, but a socket shared via
     * ReleaseCopyOfSocket has several and all of them must be woken.
     * sigIoMask = AmiTCP-style async SIGIO (SetSocketSignals /
     * SBTC_SIGIOMASK): apps park in Wait() on it instead of WaitSelect, so
     * every readiness change must deliver it or they hang. Spurious
     * delivery is fine, SIGIO consumers re-poll. sigEventMask is delivered
     * on the same rule. Sockets default into SIGIO delivery (asyncIo, see
     * sb_base.h); FIOASYNC(0) opts one out. The sigBit wake is
     * unconditional — blocking calls depend on it. */
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
    {
        struct SocketBase *b = s->owners[i].base;
        if (b != NULL && b->task != NULL)
            sb_wake_post(b, (1UL << b->sigBit) | (s->asyncIo ? b->sigIoMask : 0) |
                                b->sigEventMask);
    }
}

/* SIGURG fan-out (SBTC_SIGURGMASK / SetSocketSignals). Called only when a
 * new urgent mark is latched — unlike sigIoMask this must not fire on every
 * readiness change. */
void sb_wake_urg(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
    {
        struct SocketBase *b = s->owners[i].base;
        if (b != NULL && b->task != NULL)
            sb_wake_post(b, b->sigUrgMask);
    }
}

/* Record FD_* events for GetSocketEvents and signal the owner's event
 * mask (SBTC_SIGEVENTMASK). Core lock held — every caller is an lwIP
 * callback or an API path under the lock. Only subscribed bits accumulate,
 * so unsubscribed sockets cost one masked AND. */
void sb_event(struct SbSocket *s, ULONG ev)
{
    ev &= s->eventMask;
    if (ev == 0)
        return;
    s->eventsPending |= ev;
    for (ULONG i = 0; i < SB_SOCK_OWNERS; i++)
    {
        struct SocketBase *b = s->owners[i].base;
        if (b != NULL && b->task != NULL)
            sb_wake_post(b, b->sigEventMask);
    }
}

/* Drop the core lock and sleep until this base's socket signal or a break
 * signal arrives. Returns 0 or SB_EINTR. State can only move while we are
 * outside the lock, so callers re-test their condition afterwards. */
LONG sb_wait(struct SocketBase *base)
{
    KprintfT("[bsdsocket] %s: base=0x%08lx\n", __func__, (ULONG)base);
    SetSignal(0UL, 1UL << base->sigBit);
    netstack_unlock();
    ULONG sigs = Wait((1UL << base->sigBit) | base->breakMask);
    netstack_lock();

    if (sigs & base->breakMask)
    {
        /* the break stays posted, per the WaitSelect contract; apply the
         * same rule to every blocking call */
        Signal(base->task, sigs & base->breakMask);
        return SB_EINTR;
    }
    return 0;
}

/* sb_wait with a per-call deadline (SO_RCVTIMEO/SO_SNDTIMEO). The first
 * blocking iteration latches the deadline in @tw; each call arms the
 * opener's timer for the remainder and fully reclaims it (message AND port
 * signal — a stale signal would derail the next timed wait) before
 * returning. The deadline check is the authority, not the timer request:
 * a wake racing the expiry returns 0 and the next iteration reports
 * SB_EWOULDBLOCK. */
LONG sb_wait_to(struct SocketBase *base, ULONG ms, struct SbTimedWait *tw)
{
    KprintfT("[bsdsocket] %s: base=0x%08lx ms=%lu\n", __func__, (ULONG)base, ms);
    if (ms == 0 || base->timerReq == NULL)
        return sb_wait(base);

    ULONG now = netstack_now_ms();
    if (!tw->set)
    {
        tw->deadlineMs = now + ms;
        tw->set = TRUE;
    }
    if ((LONG)(tw->deadlineMs - now) <= 0)
        return SB_EWOULDBLOCK;
    ULONG left = tw->deadlineMs - now;

    struct timerequest *tr = base->timerReq;
    tr->tr_node.io_Command = TR_ADDREQUEST;
    tr->tr_time.tv_secs = left / 1000;
    tr->tr_time.tv_micro = (left % 1000) * 1000;
    SendIO(&tr->tr_node);

    ULONG timerBit = 1UL << base->timerPort->mp_SigBit;
    SetSignal(0UL, 1UL << base->sigBit);
    netstack_unlock();
    ULONG sigs = Wait((1UL << base->sigBit) | base->breakMask | timerBit);

    if (CheckIO(&tr->tr_node) == NULL)
        AbortIO(&tr->tr_node);
    WaitIO(&tr->tr_node);
    SetSignal(0UL, timerBit);
    netstack_lock();

    if (sigs & base->breakMask)
    {
        Signal(base->task, sigs & base->breakMask);
        return SB_EINTR;
    }
    return 0;
}

BOOL sb_sock_readable(const struct SbSocket *s)
{
    if (s->err != 0 || s->rxeof)
        return TRUE;
    if (s->type == SBT_TCP)
        return s->rxq != NULL || s->naccept != 0;
    return s->ndgrams != 0;
}

/* select/WaitSelect exceptfds: pending, unconsumed out-of-band data. READ no
 * longer flags (the byte was delivered); the excised byte is not in rxq, so
 * a lone urgent byte is exceptional without being readable — as in BSD. */
BOOL sb_sock_exceptable(const struct SbSocket *s)
{
    return s->type == SBT_TCP &&
           (s->oobState == SB_OOB_MARKED || s->oobState == SB_OOB_HAVE);
}

/* TCP peer address readout; core lock held. 0/0 when there is no pcb. */
void sb_peer_ip(struct SbSocket *s, ULONG *addr, UWORD *port)
{
    *addr = 0;
    *port = 0;
    if (s->type == SBT_TCP && s->pcb.tcp != NULL)
    {
        *addr = ip4_addr_get_u32(ip_2_ip4(&s->pcb.tcp->remote_ip));
        *port = s->pcb.tcp->remote_port;
    }
}

/* Datagram sockets waiting for transmit room on the interface: one list for
 * the whole library (every socket shares the one interface), woken all at
 * once when a maximum-size datagram fits again. Core lock held throughout. */
static struct MinList sb_txWaiters = {
    (struct MinNode *)&sb_txWaiters.mlh_Tail, NULL, (struct MinNode *)&sb_txWaiters.mlh_Head
};

/* Ask to be woken once a maximum-size datagram fits again. This does NOT
 * block: it enrols @s on the list above (idempotently) and returns, because
 * its callers must not sleep here — sb_sock_writable owes select() an answer
 * for every other fd in the set, and sb_dgram_room does its sleeping in
 * sb_wait_to. Enrolling under the caller's lock hold is what makes the wake
 * unmissable: netifbase_tx_freed runs under the same lock. */
void sb_tx_want_space(struct SbSocket *s)
{
    if (!s->txWaiting)
    {
        AddTailMinList(&sb_txWaiters, &s->txWaitNode);
        s->txWaiting = TRUE;
    }
    netifbase_tx_want_space();
}

/* The wake, registered as netstack.ns_TxSpaceCb: room for a maximum-size
 * datagram is back. Every waiter re-tests for itself, so waking all of them is
 * correct even when only one datagram's worth came free. */
void sb_tx_space_avail(void)
{
    struct MinNode *n;
    while ((n = RemHeadMinList(&sb_txWaiters)) != NULL)
    {
        struct SbSocket *s = (struct SbSocket *)((UBYTE *)n - offsetof(struct SbSocket, txWaitNode));
        s->txWaiting = FALSE;
        sb_event(s, SB_FD_WRITE);
        sb_wake(s);
    }
}

/* 4.4BSD sowriteable(), in its order. The !connected case is the one that
 * matters: for a connection-required protocol BSD needs SS_ISCONNECTED, so a
 * TCP socket whose connect() never got off the ground (no route: tcp_connect
 * returned ERR_RTE, nothing was ever sent) is NOT ready. Reporting it ready
 * makes a select-based reachability probe answer "connected" the instant the
 * link is down — the opposite of the truth. Ready-on-error and
 * ready-on-CANTSENDMORE stay: there a write really does fail immediately. */
BOOL sb_sock_writable(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    if (s->err != 0)
        return TRUE; /* so_error pending: write reports it at once */
    if (s->type != SBT_TCP)
    {
        /* a datagram is writable when the largest one would go out whole;
         * otherwise arrange the wake (this does not block) and report it
         * not-writable — select() owns the sleeping, once, for the whole set */
        if (netifbase_tx_writable())
            return TRUE;
        sb_tx_want_space(s);
        return FALSE;
    }
    if (s->connecting)
        return FALSE;
    if (s->pcb.tcp == NULL || s->shut_wr)
        return TRUE; /* CANTSENDMORE: write attempt fails immediately */
    if (!s->connected)
        return FALSE; /* never connected — no send can be attempted */
    return tcp_sndbuf(s->pcb.tcp) > 0;
}

/* ------------------------------------------------------- TCP callbacks --- */

static err_t sb_tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx p=0x%08lx err=%ld\n", __func__, (ULONG)arg, (ULONG)p, (LONG)err);
    struct SbSocket *s = arg;
    (void)err;

    if (s == NULL)
    {
        if (p != NULL)
            pbuf_free(p);
        return ERR_OK;
    }

    ULONG ev;
    BOOL newoob = FALSE;
    if (p == NULL)
    {
        s->rxeof = TRUE;
        ev = SB_FD_CLOSE;
    }
    else
    {
        ULONG wire = p->tot_len; /* seq-space length; dlen shrinks on excision */
        ULONG dlen = wire;

        /* Map a fork-latched urgent mark (LWIP_TCP_URG) onto the byte
         * queue. rcv_up is an absolute seqno; against rxNextSeq it becomes
         * an offset into this delivery. */
        if (tpcb != NULL && (tpcb->urgflags & TF_URG_RCV))
        {
            LONG d = (LONG)(tpcb->rcv_up - s->rxNextSeq);
            if (d < 0)
            {
                /* stale: a retransmit re-latched a mark below data already
                 * delivered */
                tpcb->urgflags &= (u8_t)~TF_URG_RCV;
            }
            else if ((ULONG)d < dlen)
            {
                tpcb->urgflags &= (u8_t)~TF_URG_RCV;
                /* readable bytes between the app's read point and the mark
                 * (a newer mark overwrites an unconsumed older one — BSD
                 * latest-wins) */
                s->oobMarkDist = s->rxBytes + (ULONG)d;
                if (!s->oobInline)
                {
                    /* excise the urgent byte: it is delivered through
                     * recv(MSG_OOB), never in-band */
                    ULONG off = (ULONG)d;
                    struct pbuf *h = p;
                    while (off >= h->len)
                    {
                        h->tot_len--; /* predecessors count the byte too */
                        off -= h->len;
                        h = h->next;
                    }
                    UBYTE *pl = h->payload;
                    s->oobByte = pl[off];
                    for (ULONG i = off; i + 1 < h->len; i++)
                        pl[i] = pl[i + 1];
                    h->len--;
                    h->tot_len--;
                    dlen--;
                    /* the byte never drains through the app: return its
                     * window credit now or every mark leaks one byte */
                    tcp_recved(tpcb, 1);
                }
                s->oobState = SB_OOB_HAVE;
                newoob = TRUE;
            }
            else if (s->oobState != SB_OOB_MARKED)
            {
                /* mark beyond this delivery: the byte is still in flight;
                 * TF_URG_RCV stays set for the delivery that contains it */
                s->oobState = SB_OOB_MARKED;
                newoob = TRUE;
            }
        }
        s->rxNextSeq += wire;

        if (dlen == 0)
        {
            /* the whole delivery was the urgent byte */
            pbuf_free(p);
            ev = 0;
        }
        else
        {
            /* tail-linked, own byte count: pbuf_cat would walk the whole
             * chain per segment AND its u16 tot_len bookkeeping overflows
             * at 64 KB */
            if (s->rxq == NULL)
                s->rxq = p;
            else
                s->rxqTail->next = p;
            struct pbuf *t = p;
            while (t->next != NULL)
                t = t->next;
            s->rxqTail = t;
            s->rxBytes += dlen;
            ev = SB_FD_READ;
        }
    }

    if (newoob)
    {
        ev |= SB_FD_OOB;
        sb_wake_urg(s);
    }
    sb_event(s, ev);
    sb_wake(s);
    return ERR_OK;
}

static err_t sb_tcp_sent_cb(void *arg, struct tcp_pcb *tpcb, u16_t len)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx len=%lu\n", __func__, (ULONG)arg, (ULONG)len);
    struct SbSocket *s = arg;
    (void)tpcb;
    (void)len;
    if (s != NULL)
    {
        sb_event(s, SB_FD_WRITE);
        sb_wake(s);
    }
    return ERR_OK;
}

static void sb_tcp_err_cb(void *arg, err_t err)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx err=%ld\n", __func__, (ULONG)arg, (LONG)err);
    struct SbSocket *s = arg;
    if (s == NULL)
        return;

    /* the pcb is already gone */
    s->pcb.any = NULL;
    s->err = (s->connecting && err == ERR_RST) ? SB_ECONNREFUSED : sb_map_err(err);
    s->connecting = FALSE;
    s->connected = FALSE;
    sb_event(s, SB_FD_ERROR | SB_FD_CLOSE);
    sb_wake(s);
}

/* Locally-delivered connections (loopback, or hairpin to one of our own
 * addresses) never touch a wire, so Nagle's small-segment hold buys nothing —
 * it only inserts the peer's delayed-ACK interval (~250 ms) between sub-MSS
 * sends, which reads as "data never arrived" to loopback-testing apps. Real
 * stacks don't show this because their loopback RTT makes the hold invisible. */
static void sb_tcp_nagle_local(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    const ip4_addr_t *remote = ip_2_ip4(&s->pcb.tcp->remote_ip);

    if (!ip4_addr_isloopback(remote))
    {
        struct netif *nif;
        NETIF_FOREACH(nif)
        {
            if (ip4_addr_eq(remote, netif_ip4_addr(nif)))
                break;
        }
        if (nif == NULL)
            return;
    }
    tcp_nagle_disable(s->pcb.tcp);
}

err_t sb_tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx err=%ld\n", __func__, (ULONG)arg, (LONG)err);
    struct SbSocket *s = arg;

    if (s != NULL)
    {
        if (err == ERR_OK)
        {
            s->connecting = FALSE;
            s->connected = TRUE;
            s->rxNextSeq = tpcb->rcv_nxt; /* urgent-mark stream origin */
            sb_tcp_nagle_local(s);
            sb_event(s, SB_FD_CONNECT);
        }
        else
        {
            s->err = sb_map_err(err);
            sb_event(s, SB_FD_ERROR);
        }
        sb_wake(s);
    }
    return ERR_OK;
}

void sb_tcp_wire(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    tcp_arg(s->pcb.tcp, s);
    tcp_recv(s->pcb.tcp, sb_tcp_recv_cb);
    tcp_sent(s->pcb.tcp, sb_tcp_sent_cb);
    tcp_err(s->pcb.tcp, sb_tcp_err_cb);
}

static err_t sb_tcp_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err)
{
    KprintfT("[bsdsocket] %s: lst=0x%08lx newpcb=0x%08lx err=%ld\n", __func__, (ULONG)arg, (ULONG)newpcb, (LONG)err);
    struct SbSocket *lst = arg;

    if (lst == NULL || err != ERR_OK || newpcb == NULL)
        return ERR_VAL;

    /* A listener between ReleaseSocket() and ObtainSocket() has no owner to
     * charge the new socket to: refuse the connection, as a full queue does. */
    struct SocketBase *owner = sb_owner_first(lst);
    struct SbSocket *s = NULL;
    if (owner != NULL && lst->naccept < SB_ACCEPT_QMAX)
        s = sb_sock_alloc(owner, SBT_TCP);
    if (s == NULL)
    {
        tcp_abort(newpcb);
        return ERR_ABRT;
    }

    s->pcb.tcp = newpcb;
    s->connected = TRUE;
    s->rxNextSeq = newpcb->rcv_nxt; /* urgent-mark stream origin */
    sb_tcp_wire(s);
    sb_tcp_nagle_local(s);

    AddTailMinList(&lst->acceptq, &s->node);
    lst->naccept++;
    sb_event(lst, SB_FD_ACCEPT);
    sb_wake(lst);
    return ERR_OK;
}

/* ------------------------------------------------- UDP / RAW callbacks --- */

static void sb_dgram_queue(struct SbSocket *s, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx len=%lu port=%lu\n", __func__, (ULONG)s, (ULONG)p->tot_len, (ULONG)port);
    struct SocketBase *root = s->rootBase;

    if (s->ndgrams >= SB_DGRAM_QMAX)
    {
        root->dgramRxDrops++; /* socket queue full (udpstat fullsock) */
        pbuf_free(p);
        return;
    }

    struct SbDgram *d = AllocPooled(root->sockPool, sizeof(struct SbDgram));
    if (d == NULL)
    {
        root->dgramRxDrops++;
        pbuf_free(p);
        return;
    }

    d->p = p;
    d->addr = ip4_addr_get_u32(ip_2_ip4(addr));
    d->port = port;
    AddTailMinList(&s->dgrams, &d->node);
    s->ndgrams++;
    sb_event(s, SB_FD_READ);
    sb_wake(s);
}

static void sb_udp_recv_cb(void *arg, struct udp_pcb *upcb, struct pbuf *p,
                           const ip_addr_t *addr, u16_t port)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx p=0x%08lx port=%lu\n", __func__, (ULONG)arg, (ULONG)p, (ULONG)port);
    struct SbSocket *s = arg;
    (void)upcb;

    if (s == NULL)
    {
        pbuf_free(p);
        return;
    }
    sb_dgram_queue(s, p, addr, port);
}

static u8_t sb_raw_recv_cb(void *arg, struct raw_pcb *rpcb, struct pbuf *p,
                           const ip_addr_t *addr)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx p=0x%08lx\n", __func__, (ULONG)arg, (ULONG)p);
    struct SbSocket *s = arg;
    (void)rpcb;

    if (s == NULL)
        return 0;

    /* BSD raw sockets receive a COPY (IP header included — lwIP hands the
     * pbuf to us that way) while the stack keeps processing the original:
     * eating the packet here would stop icmp_input from answering echo
     * requests aimed at our own addresses (loopback ping). */
    struct pbuf *q = pbuf_clone(PBUF_RAW, PBUF_RAM, p);
    if (q != NULL)
        sb_dgram_queue(s, q, addr, 0);
    return 0; /* not consumed; lwIP continues protocol processing */
}

/* ---------------------------------------------------------- lifecycle --- */

struct SbSocket *sb_sock_alloc(struct SocketBase *base, SbSockType type)
{
    KprintfT("[bsdsocket] %s: type=%ld\n", __func__, (LONG)type);
    struct SocketBase *root = SB_ROOT(base);

    struct SbSocket *s = AllocPooled(root->sockPool, sizeof(struct SbSocket));
    if (s == NULL)
        return NULL;

    for (ULONG i = 0; i < sizeof(*s); i++)
        ((UBYTE *)s)[i] = 0;

    s->owners[0].base = base;
    s->owners[0].fdrefs = 1;
    s->rootBase = root;
    s->refs = 1;
    s->type = (UBYTE)type;
    s->asyncIo = 1; /* SIGIO delivery defaults on; FIOASYNC(0) opts out */
    _NewMinList(&s->dgrams);
    _NewMinList(&s->acceptq);
    return s;
}

/* Drop one fd reference; tear the socket down on the last: detach callbacks,
 * close/abort the pcb, flush queues. Core lock held. */
void sb_sock_free(struct SocketBase *base, struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx refs=%lu\n", __func__, (ULONG)s, (ULONG)s->refs);
    struct SocketBase *root = s->rootBase;

    sb_owner_decref(s, base); /* this base gives up one fd on the socket */
    if (--s->refs != 0)
        return;

    if (s->txWaiting)
    {
        RemoveMinNode(&s->txWaitNode);
        s->txWaiting = FALSE;
    }

    sb_mcast_drop_all(s); /* leave any IP_ADD_MEMBERSHIP groups this socket held */

    switch (s->type)
    {
    case SBT_TCP:
        if (s->pcb.tcp != NULL)
        {
            struct tcp_pcb *pcb = s->pcb.tcp;
            s->pcb.tcp = NULL;
            tcp_arg(pcb, NULL);
            if (s->listening)
            {
                tcp_accept(pcb, NULL);
                tcp_close(pcb);
            }
            else
            {
                tcp_recv(pcb, NULL);
                tcp_sent(pcb, NULL);
                tcp_err(pcb, NULL);
                if ((s->lingerOn && s->lingerTime == 0) || s->forceRst)
                    tcp_abort(pcb); /* SO_LINGER(0) or expired linger: RST */
                else if (tcp_close(pcb) != ERR_OK)
                    tcp_abort(pcb);
            }
        }
        break;
    case SBT_UDP:
        if (s->pcb.udp != NULL)
        {
            udp_remove(s->pcb.udp);
            s->pcb.udp = NULL;
        }
        break;
    case SBT_RAW:
        if (s->pcb.raw != NULL)
        {
            raw_remove(s->pcb.raw);
            s->pcb.raw = NULL;
        }
        break;
    }

    if (s->rxq != NULL)
    {
        pbuf_free(s->rxq); /* frees the whole tail-linked chain */
        s->rxq = NULL;
    }
    s->rxqTail = NULL;
    s->rxBytes = 0;

    struct MinNode *n;
    while ((n = RemHeadMinList(&s->dgrams)) != NULL)
    {
        struct SbDgram *d = (struct SbDgram *)n;
        pbuf_free(d->p);
        FreePooled(root->sockPool, d, sizeof(struct SbDgram));
    }
    s->ndgrams = 0;

    while ((n = RemHeadMinList(&s->acceptq)) != NULL)
    {
        struct SbSocket *q = (struct SbSocket *)n;
        sb_sock_free(root, q);
    }
    s->naccept = 0;

    FreePooled(root->sockPool, s, sizeof(struct SbSocket));
}

LONG sb_fd_alloc(struct SocketBase *base, struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    for (ULONG i = 0; i < base->fdCount; i++)
    {
        if (base->fd[i] == NULL)
        {
            base->fd[i] = s;
            return (LONG)i;
        }
    }
    return -1;
}

struct SbSocket *sb_fd_get(struct SocketBase *base, LONG fd)
{
    if (fd < 0 || fd >= (LONG)base->fdCount || base->fd == NULL)
        return NULL;
    return base->fd[fd];
}

void sb_listen_wire(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    tcp_arg(s->pcb.tcp, s);
    tcp_accept(s->pcb.tcp, sb_tcp_accept_cb);
}

void sb_udp_wire(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    udp_recv(s->pcb.udp, sb_udp_recv_cb, s);
}

void sb_raw_wire(struct SbSocket *s)
{
    KprintfT("[bsdsocket] %s: s=0x%08lx\n", __func__, (ULONG)s);
    raw_recv(s->pcb.raw, sb_raw_recv_cb, s);
}
