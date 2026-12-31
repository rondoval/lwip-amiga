/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * lwIP configuration for AmigaOS — the real port.
 *
 * Execution model: NO_SYS=1 with EXTERNAL serialization. lwIP's own
 * threading/mailbox machinery is unused; instead every entry into the core
 * (bsdsocket calls from app tasks, RX injection from driver tasks, the
 * timer tick from the stack task) runs under the netstack core semaphore
 * (see netstack.h). That is the LWIP_TCPIP_CORE_LOCKING idea implemented
 * with an Exec SignalSemaphore and without the tcpip_thread — blocking
 * socket semantics live in bsdsocket.library on Exec signals, not in lwIP.
 * No lwIP call ever happens in interrupt context, so SYS_LIGHTWEIGHT_PROT
 * is off and no sys_arch primitives are needed beyond sys_now().
 *
 * Memory: the lwIP heap (PBUF_RAM — i.e. every TX payload) is routed to
 * the netstack allocator, which draws from the attached netdev driver's
 * DMA allocator; the stack never AllocMem()s packet memory itself. The
 * memp pools are static arrays in the library's data space.
 */

#ifndef LWIPAMIGA_PORT_LWIPOPTS_H
#define LWIPAMIGA_PORT_LWIPOPTS_H

/* --- execution model --- */
#define NO_SYS                          1
#define SYS_LIGHTWEIGHT_PROT            0
#define LWIP_TCPIP_CORE_LOCKING         0
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0
/* Asserts are debug-tier. Below it (TIER=profile, or PROFILE=lwip-amiga) the
 * assert-class overhead that inflates DEBUG profiles goes: LWIP_NOASSERT kills
 * every LWIP_ASSERT, and ASSERT_CORE_LOCKED stops costing a FindTask() per
 * lwIP entry point, so the numbers track release. Functional LWIP_ERROR guards
 * are unaffected. */
#ifdef DEBUG
#define LWIP_ASSERT_CORE_LOCKED()       netstack_assert_locked()
#else
#define LWIP_NOASSERT
#define LWIP_ASSERT_CORE_LOCKED()
#endif

/* --- protocols, v1 scope --- */
#define LWIP_ARP                        1
#define ETHARP_SUPPORT_STATIC_ENTRIES   1   /* Arp command: permanent entries */
#define ARP_TABLE_SIZE                  32  /* default 10; static entries pin slots */
#define LWIP_ICMP                       1
#define LWIP_RAW                        1   /* SOCK_RAW (ping) via bsdsocket */
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_IGMP                       1   /* multicast; required by the mDNS responder */
#define LWIP_DHCP                       1
#define LWIP_DNS                        1
#define LWIP_IPV6                       0   /* design stays v6-ready; off in v1 */

#define LWIP_NETIF_LOOPBACK             1   /* 127.0.0.1 for local apps */
#define LWIP_HAVE_LOOPIF                1
#define LWIP_NETIF_HOSTNAME             1   /* netstack.prefs HOSTNAME; DHCP option 12 */

/* Outgoing DHCP option buffer (struct dhcp_msg.options). lwIP's default is the
 * 68-byte DHCP_MIN_OPTIONS_LEN, which is NOT enough once option 12 (hostname)
 * is enabled above: dhcp_discover() appends the hostname BEFORE the parameter
 * request list, but dhcp_option_hostname()'s clamp only reserves 3 bytes (its
 * own option header + the trailer) -- not the 6 bytes the request list still
 * needs.  With a long hostname that runs off the end of the pbuf.  Worst case
 * for dhcp_discover(): 3 (message type) + 4 (max msg size) + 2 + 63 (hostname,
 * capped by SB_CFG_HOSTNAME_MAX in sb_config.h) + 2 + 4 (parameter request
 * list) + 1 (trailer) = 79, padded to 80.  96 leaves headroom.
 * Costs 28 bytes on a transient pbuf; dhcp_option_trailer() pbuf_realloc()s
 * down to the actual content, so the packet on the wire is unchanged. */
#define DHCP_OPTIONS_LEN                96
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_SUPPORT_CUSTOM_PBUF        1   /* RX buffers are driver-owned */

/* --- mDNS / DNS-SD responder: <hostname>.local plus the services listed in
 * netstack.prefs (MDNS_SERVICE) or registered at runtime through the stack
 * task's control port (sb_mdns.c). The responder needs a netif client-data
 * slot, and with the ext-status callback it re-probes and re-announces itself
 * across link and DHCP address changes with no glue on our side.
 * SO_REUSE_RXTOALL delivers multicast to every matching pcb, so the `mdns`
 * tool can listen on 5353 beside the responder. */
#define LWIP_MDNS_RESPONDER             1
#define LWIP_NUM_NETIF_CLIENT_DATA      1
#define LWIP_NETIF_EXT_STATUS_CALLBACK  1
#define MDNS_MAX_SERVICES               4

/* --- in-band 802.1Q VLAN ---
 * Software VLAN: the tag rides inside the frame; the driver moves opaque
 * bytes (no NIC HW VLAN offload). The VID is per-interface (netstack.prefs
 * VLAN=), read from netif->state by the hooks in netstack_lwiphooks.h.
 * LWIP_VLAN_PCP is deliberately OFF (its per-PCB tci path is dead once the
 * SET hook is defined, and there is no LWIP_SOCKET API to set per-PCB tci).
 * PBUF_LINK_HLEN must be pinned to 18 here: opt.h derives it BEFORE any .c
 * sees LWIP_HOOK_FILENAME, so it would otherwise stay 14 and every tagged
 * TX frame would fail pbuf_add_header(SIZEOF_VLAN_HDR). */
#define ETHARP_SUPPORT_VLAN             1
#define PBUF_LINK_HLEN                  (18 + ETH_PAD_SIZE)
#define LWIP_HOOK_FILENAME              "netstack_lwiphooks.h"

/* --- memory --- */
#define MEM_ALIGNMENT                   4
#define MEM_CUSTOM_ALLOCATOR            1
#define MEM_CUSTOM_MALLOC               netstack_malloc
#define MEM_CUSTOM_CALLOC               netstack_calloc
#define MEM_CUSTOM_FREE                 netstack_free

#define MEMP_NUM_PBUF                   1024 /* PBUF_REF/ROM headers (TX) */
#ifdef TRACE
/* lwIP's own pool policing: the memp pools (tcp_seg, pcbs, ...) are static
 * arrays outside the netstack heap. OVERFLOW_CHECK pads every element
 * (changing pool layout between build tiers); SANITY_CHECK walks the free
 * lists on each op. */
#define MEMP_OVERFLOW_CHECK             1
#define MEMP_SANITY_CHECK               1
/* Walk-and-compare check of the forked lwIP's cached pcb->unsent_tail —
 * O(n) per call, so TRACE only. */
#define TCP_UNSENT_TAIL_DBGCHECK        1
#endif
/* Sizing note: this is a general-purpose multitasking OS — a dozen network
 * apps may run at once, each with several sockets, and UDP datagrams run up to
 * the full 64 KB. The protocol pools below are static arrays in the library's
 * BSS (a few hundred KB at these counts, allocated once at load); packet
 * payloads are dynamic and DMA-backed. */
#define MEMP_NUM_TCP_PCB                1024 /* active TCP connections, all apps */
#define MEMP_NUM_TCP_PCB_LISTEN         64   /* listening/server sockets */
#define MEMP_NUM_UDP_PCB                256  /* UDP sockets + DHCP/DNS/mDNS */
#define MEMP_NUM_RAW_PCB                32   /* SOCK_RAW (ping/traceroute) */
#define MEMP_NUM_SYS_TIMEOUT            (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 64)
#define PBUF_POOL_SIZE                  256  /* loopback traffic only */

/* Concurrent DNS lookups in flight (one table slot each), for a box where many
 * apps resolve names at once. */
#define DNS_TABLE_SIZE                  16

/* --- IP reassembly (RX): each RX fragment is one driver-owned custom pbuf,
 * held from arrival until its datagram completes or ages out, so this caps the
 * fragments pinned across all in-progress reassemblies at once. One 64 KB
 * datagram is ceil(65535/1480) = 45 fragments; this depth reassembles ~22 of
 * them concurrently. It is bounded by the driver RX pool (RX_POOL_BUFS_MAX =
 * 4096, ~2940 at this TCP_WND): raise RX_POOL_BUFS in genet.prefs before pushing
 * this higher, or fragmented RX starves fresh RX. Over the cap lwIP evicts the
 * oldest reassembly, so it is self-bounding. */
#define IP_REASS_MAX_PBUFS              1024

/* --- IP fragmentation (TX): symmetric to reassembly. ip4_frag emits one
 * PBUF_REF per fragment from the MEMP_FRAG_PBUF pool, and the netdev driver
 * holds every frame's pbuf ref until async TX-done — so all fragments of every
 * datagram still on the wire are outstanding together, and many apps blasting
 * 64 KB UDP keep hundreds in flight. Exhausting the pool makes ip4_frag return
 * ERR_MEM (-> ENOBUFS on the send). One 64 KB datagram is ceil(65515/1480) = 45
 * fragments.
 *
 * The true per-NIC ceiling on outstanding fragments is downstream and smaller:
 * the genet TX ring is hardware-fixed at TX_DESCS = 256 descriptors (~85
 * fragment-frames at 3 BDs each), and the TX-done FIFO is ND_TXDONE_RING_N =
 * 512. This pool sits well above both so it is never the artificial limit —
 * backpressure then comes from the ring (i.e. the wire rate), which is correct.
 * Sizing past ~1024 is inert; 2048 is headroom. */
#define MEMP_NUM_FRAG_PBUF              2048

/* --- TCP, sized for the wire-speed goal: window scaling negotiates, and
 * fast recovery repairs one lost segment per round trip (NewReno, fork
 * patch). lwIP emits SACKs but does not use received ones, so a window with
 * many losses on a long path still ends in an RTO --- */
#define TCP_MSS                         1460
#define LWIP_WND_SCALE                  1
/* Window sized for high-BDP internet paths, not just LAN: throughput caps at
 * TCP_WND/RTT, so 256 KB ceilinged a clean 30 ms path at ~70 Mbit. 1 MB covers
 * ~1 Gbit up to ~8 ms RTT / ~270 Mbit at 30 ms. RCV_SCALE=5 (2 MB advertisable)
 * clears the 65535<<4 = 1048560 ceiling so a full 1 MB window is advertised.
 * Cost: the RX hold budget (4*ceil(TCP_WND/TCP_MSS)+64 wraps, netdev_if.c) and
 * the send-side seg pool scale with this — ~6 MB of genet RX buffers now.
 * Bigger is wasted until received-SACK recovery and the ns_Core lock ceiling
 * land (docs/TODO.md).
 * This is the most a connection gets; it starts smaller, see
 * LWIP_TCP_RCV_WND_GROW below. */
#define TCP_RCV_SCALE                   5
#define TCP_WND                         (1024 * 1024)
#define TCP_SND_BUF                     (1024 * 1024)
#define TCP_SND_QUEUELEN                ((4 * TCP_SND_BUF) / TCP_MSS)
#define TCP_SNDLOWAT                    (8 * TCP_MSS)
/* Global tcp_seg pool, shared by every connection. TCP_SND_QUEUELEN is the
 * per-pcb send-queue limit; the pool is sized to a few of those so several
 * connections can fill their windows at once instead of one starving the rest.
 * These are just seg descriptors — the queued payload is bounded by each
 * connection's TCP_SND_BUF, not by this count. */
#define MEMP_NUM_TCP_SEG                (4 * TCP_SND_QUEUELEN)
#define LWIP_TCP_SACK_OUT               1
/* ACK a GRO aggregate at once (fork addition). rx_gro hands tcp_input up to
 * RXGRO_MAX_FRAMES wire segments as ONE segment, and lwIP's every-second-
 * segment rule counts segments: a whole flight from the peer produced no ACK
 * at all until the application had drained it (the window update in
 * tcp_recved) — seen on the wire as 1.2-2.2 ms per ACK round against a
 * window-limited Samba. The other half of the fix is the delayed-ACK bound,
 * NETSTACK_TICK_MS in netstack.h. */
#define LWIP_TCP_ACK_AGGREGATES         1
/* With aggregates acknowledged from tcp_input, tcp_recved()'s explicit window
 * update has one job left: window management. lwIP's default threshold,
 * min(TCP_WND/4, 4*MSS) = 5840 bytes, fired it on every application read — a
 * second pure ACK per aggregate, and on this platform an ACK is not cheap: a
 * lone frame drains the TX ring, so each one also costs a TX-done interrupt
 * and a unit-task wakeup (measured: +1000 ACKs/s = -6 % bulk RX). A quarter of
 * the window keeps the peer's view within 25 % of the truth; smaller changes
 * ride on the next segment we send, which now leaves with every aggregate.
 * tcp_recved() lowers it to a quarter of the connection's own window. */
#define TCP_WND_UPDATE_THRESHOLD        (TCP_WND / 4)
/* Start every connection with a 64 KB receive window (fork addition) and
 * enlarge it, up to TCP_WND, when the program reads fast enough to need more:
 * sb_rx_window() in sb_io.c decides. The window is what a peer may send before
 * the program reads any of it, so a program that stops reading holds 64 KB of
 * received data instead of 1 MB. */
#define LWIP_TCP_RCV_WND_GROW           1
/* TCP urgent data (fork addition): sb_io.c's MSG_OOB paths arm the TX mark
 * and consume the RX mark; all policy (excision, SO_OOBINLINE, SIOCATMARK)
 * lives in the bsdsocket layer. */
#define LWIP_TCP_URG                    1
/* Reopen a connection from TIME-WAIT on a new SYN (fork addition), as BSD and
 * Linux do. A server here that closes first leaves the connection in TIME-WAIT
 * for 2 * TCP_MSL, and a client that comes back from the same port within that
 * time (Linux reuses its ports within seconds) stalled until it expired. */
#define LWIP_TCP_TW_REOPEN              1
/* init.c's sanity check requires PBUF_POOL to cover TCP_WND, assuming RX
 * allocates from it. Our RX buffers are driver-owned custom pbufs — the
 * pool only serves loopback — so that premise doesn't hold here. */
#define LWIP_DISABLE_TCP_SANITY_CHECKS  1
#define TCP_LISTEN_BACKLOG              1
#define LWIP_TCP_KEEPALIVE              1
#define SO_REUSE                        1
#define SO_REUSE_RXTOALL                1   /* multicast/broadcast to every bound pcb */

/* --- checksums: everything on at compile time, disabled per netif when
 * the driver's capabilities cover it (netdev_if.c) --- */
#define LWIP_CHECKSUM_CTRL_PER_NETIF    1

/* --- statistics: back GetNetworkStatistics and the IFQ / SBTC byte counters.
 * LWIP_STATS_LARGE makes the protocol counters 32-bit (u16 would wrap under
 * load); MIB2_STATS adds the SNMP MIB-2 counters (per-protocol + per-netif,
 * e.g. ifinunknownprotos) that the BSD stat structs are mapped from. */
#define LWIP_STATS_LARGE                1
#define MIB2_STATS                      1

/* --- platform glue --- */
unsigned int netstack_lwip_rand(void);
void *netstack_malloc(unsigned int size);
void *netstack_calloc(unsigned int count, unsigned int size);
void netstack_free(void *ptr);
void netstack_assert_locked(void);
void netstack_platform_diag(const char *msg);

#define LWIP_RAND()                     ((u32_t)netstack_lwip_rand())
#define LWIP_PLATFORM_ASSERT(x)         netstack_platform_diag(x)

/* --- lwIP diag output ---
 * lwIP diag format strings use 32-bit %d/%u and %p: LWIP_PLATFORM_DIAG goes
 * through netstack_diag_printf, which formats with emu68-common's engine (C
 * argument promotion, so those render correctly) straight to the backend.
 *
 * The SYMBOL is defined in every build: lwIP needs LWIP_PLATFORM_DIAG to
 * resolve, and its default would pull printf into the link. The BODY is
 * debug-tier (netstack_diag.c), so all diag output is silent below it. */
#include "netstack_diag.h"
#define LWIP_PLATFORM_DIAG(x)           netstack_diag_printf x

#ifdef DEBUG
#define LWIP_DEBUG
#define DHCP_DEBUG                      LWIP_DBG_ON
/* UDP/IP debug print PER PACKET — each Kprintf char is a trap, so under
 * load the logging throttles the very traffic being debugged. Flip on only
 * for connectivity hunts, never for throughput work. */
#define UDP_DEBUG                       LWIP_DBG_OFF
#define IP_DEBUG                        LWIP_DBG_OFF
#endif

#endif /* LWIPAMIGA_PORT_LWIPOPTS_H */
