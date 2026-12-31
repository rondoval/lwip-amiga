/* SPDX-License-Identifier: BSD-3-Clause */
/* Deterministic tests for the fork's LWIP_TCP_RCV_WND_GROW: a connection
 * starts with a small receive window, the application enlarges it with
 * tcp_rcv_wnd_grow(), and it never shrinks.
 *
 * Every connection goes through a real handshake, with or without the window
 * scale option, so that the option parser decides as it does on the wire.
 * Oracle: every segment leaving netif->output is captured and its header
 * decoded; the window is judged by its right edge (acknowledgement number +
 * announced window), which is what a peer may send up to.
 *
 * Built twice (build.sh): WNDGROW=1 asserts the feature, WNDGROW=0 asserts
 * stock lwIP on the same inputs, which proves the scenarios can tell the two
 * apart.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/init.h"
#include "lwip/inet_chksum.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"

#include "tcp_helper.h"

/* ---- hooks required by the fuzz shim (reused check.h / arch/cc.h) ---- */

void fuzz_fail_hook(const char *expr, const char *file, int line)
{
  fprintf(stderr, "FAIL(helper): %s at %s:%d\n", expr, file, line);
  exit(1);
}

void fuzz_platform_assert(const char *msg, const char *file, int line)
{
  fprintf(stderr, "LWIP_ASSERT: %s at %s:%d\n", msg, file, line);
  exit(1);
}

void tcp_timer_needed(void) {} /* NO_SYS without timers: tests drive TCP directly */

static int checks_run;
#define CHECK(x) do { \
    if (!(x)) { fprintf(stderr, "FAIL: %s at %s:%d\n", #x, __FILE__, __LINE__); exit(1); } \
    checks_run++; \
  } while (0)

#define MSS              TCP_MSS
#define UNSCALED_MAX     0xFFFFu       /* the largest window without scaling */
#define SMALL_WND        TCP_WND_INITIAL
/* what is left of a window after the scale's rounding on the wire */
#define ON_WIRE(wnd)     ((wnd) & ~((1u << TCP_RCV_SCALE) - 1u))
#define PEER_WND_SCALE   7
#define PEER_ISS         1000000u
#define SYN_OPT_LEN      4             /* window scale option + one NOP */

#if LWIP_TCP_RCV_WND_GROW
#define START_WND        SMALL_WND
#define START_WND_PLAIN  SMALL_WND     /* a peer without window scaling */
#else
#define START_WND        TCP_WND
#define START_WND_PLAIN  UNSCALED_MAX
#endif

/* ---- the peer's view: decode every segment leaving netif->output ---- */

static struct {
  int segments;     /* since the last reset */
  u8_t flags;       /* of the last segment */
  u32_t seqno;
  u32_t ackno;
  u32_t wnd;        /* announced, scaling undone */
  int scaled;       /* the connection scales its window */
  int edge_valid;
  u32_t edge;       /* right edge of the window */
} peer;

static struct netif test_netif;
static struct test_tcp_txcounters txcounters;
static char zeros[UNSCALED_MAX];

static err_t capture_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *ipaddr)
{
  u8_t hdr[64];
  u16_t want = (u16_t)LWIP_MIN(p->tot_len, sizeof(hdr));
  u8_t *tcp;
  u32_t edge;
  LWIP_UNUSED_ARG(netif);
  LWIP_UNUSED_ARG(ipaddr);

  pbuf_copy_partial(p, hdr, want, 0);
  tcp = &hdr[(hdr[0] & 0x0f) * 4];
  peer.segments++;
  peer.flags = tcp[13];
  peer.seqno = ((u32_t)tcp[4] << 24) | ((u32_t)tcp[5] << 16) | ((u32_t)tcp[6] << 8) | tcp[7];
  peer.ackno = ((u32_t)tcp[8] << 24) | ((u32_t)tcp[9] << 16) | ((u32_t)tcp[10] << 8) | tcp[11];
  if (peer.flags & TCP_RST) {
    return ERR_OK; /* its window means nothing */
  }
  peer.wnd = ((u32_t)tcp[14] << 8) | tcp[15];
  if (peer.scaled && !(peer.flags & TCP_SYN)) {
    peer.wnd <<= TCP_RCV_SCALE;
  }
  /* RFC 9293 3.8.6: a receiver does not take back window it has given. The
     scale's rounding may cost less than one unit of it. */
  edge = peer.ackno + peer.wnd;
  if (peer.edge_valid) {
    CHECK(TCP_SEQ_GEQ(edge + (1u << TCP_RCV_SCALE) - 1, peer.edge));
  }
  if ((peer.flags & TCP_ACK) && (!peer.edge_valid || TCP_SEQ_GT(edge, peer.edge))) {
    peer.edge = edge; /* the furthest one given: the peer may use it all */
    peer.edge_valid = 1;
  }
  return ERR_OK;
}

/* ---- one connection ---- */

static struct {
  struct tcp_pcb *pcb;
  u32_t received;   /* handed to the application */
  u32_t unread;     /* of that, not yet given back with tcp_recved() */
  int eof;
} conn;

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
  LWIP_UNUSED_ARG(arg);
  LWIP_UNUSED_ARG(pcb);
  CHECK(err == ERR_OK);
  if (p == NULL) {
    conn.eof = 1;
    return ERR_OK;
  }
  conn.received += p->tot_len;
  conn.unread += p->tot_len;
  pbuf_free(p);
  return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
  LWIP_UNUSED_ARG(arg);
  CHECK(err == ERR_OK);
  conn.pcb = pcb;
  tcp_recv(pcb, on_recv);
  return ERR_OK;
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
  LWIP_UNUSED_ARG(arg);
  LWIP_UNUSED_ARG(pcb);
  CHECK(err == ERR_OK);
  return ERR_OK;
}

/* A segment from the peer. A SYN carries the window scale option if asked. */
static void from_peer(u16_t local_port, u32_t seqno, u8_t flags, u32_t len, int scale_option)
{
  ip_addr_t src = test_remote_ip, dst = test_local_ip;
  u8_t option[SYN_OPT_LEN] = { 3, 3, PEER_WND_SCALE, 1 };
  struct pbuf *p = tcp_create_segment(&src, &dst, TEST_REMOTE_PORT, local_port,
                                      scale_option ? (void *)option : (void *)zeros,
                                      scale_option ? SYN_OPT_LEN : len,
                                      seqno, peer.seqno + 1, flags);
  CHECK(p != NULL);
  if (scale_option) { /* the helper wrote the option as data: make it header */
    struct tcp_hdr *tcphdr;
    pbuf_remove_header(p, IP_HLEN);
    tcphdr = (struct tcp_hdr *)p->payload;
    TCPH_HDRLEN_SET(tcphdr, (TCP_HLEN + SYN_OPT_LEN) / 4);
    tcphdr->chksum = 0;
    tcphdr->chksum = ip_chksum_pseudo(p, IP_PROTO_TCP, p->tot_len, &src, &dst);
    pbuf_add_header(p, IP_HLEN);
  }
  test_tcp_input(p, &test_netif);
}

static void start(int scaling)
{
  memset(&conn, 0, sizeof(conn));
  memset(&peer, 0, sizeof(peer));
  peer.scaled = scaling;
}

static void established(void)
{
  CHECK(conn.pcb != NULL);
  CHECK(conn.pcb->state == ESTABLISHED);
  CHECK(conn.pcb->rcv_nxt == PEER_ISS + 1);
  CHECK(!!(conn.pcb->flags & TF_WND_SCALE) == peer.scaled);
  CHECK(conn.pcb->rcv_wnd == TCP_WND_MAX(conn.pcb));
}

/* The peer connects to us. */
static void open_passive(int scaling)
{
  struct tcp_pcb *listener = tcp_new();
  start(scaling);
  CHECK(tcp_bind(listener, &test_local_ip, TEST_LOCAL_PORT) == ERR_OK);
  listener = tcp_listen(listener);
  CHECK(listener != NULL);
  tcp_accept(listener, on_accept);

  from_peer(TEST_LOCAL_PORT, PEER_ISS, TCP_SYN, 0, scaling);
  CHECK(peer.flags == (TCP_SYN | TCP_ACK));
  from_peer(TEST_LOCAL_PORT, PEER_ISS + 1, TCP_ACK, 0, 0);
  established();
}

/* We connect to the peer. */
static void open_active(int scaling)
{
  start(scaling);
  conn.pcb = tcp_new();
  CHECK(conn.pcb != NULL);
  tcp_recv(conn.pcb, on_recv);
  CHECK(tcp_connect(conn.pcb, &test_remote_ip, TEST_REMOTE_PORT, on_connected) == ERR_OK);
  CHECK(peer.flags == TCP_SYN);
  from_peer(conn.pcb->local_port, PEER_ISS, TCP_SYN | TCP_ACK, 0, scaling);
  established();
}

static void send_bytes(u32_t len)
{
  from_peer(conn.pcb->local_port, conn.pcb->rcv_nxt, TCP_ACK, len, 0);
}

static void read_bytes(u32_t len)
{
  CHECK(len <= conn.unread);
  conn.unread -= len;
  while (len > 0) {
    u16_t n = (u16_t)LWIP_MIN(len, 0xFFFFu);
    tcp_recved(conn.pcb, n);
    len -= n;
  }
}

/* What tcp_close() relies on: the window lacks exactly the unread bytes. */
static void check_accounting(void)
{
  CHECK(conn.pcb->rcv_wnd + conn.unread == TCP_WND_MAX(conn.pcb));
}

/* The peer sends all it is allowed to and nobody reads. */
static u32_t fill_window(void)
{
  u32_t before = conn.received;
  for (;;) {
    u32_t room = peer.edge - conn.pcb->rcv_nxt;
    u32_t len = LWIP_MIN(room, MSS);
    if (len == 0) {
      break;
    }
    send_bytes(len);
    tcp_fasttmr(); /* releases a delayed acknowledgement */
  }
  return conn.received - before;
}

static void finish(void)
{
  tcp_remove_all();
}

/* ---- scenarios ---- */

/* The purpose of it all: how much one connection nobody reads can pin. */
static void test_stalled_connection(void)
{
  open_passive(1);
  CHECK(TCP_WND_MAX(conn.pcb) == START_WND);
  send_bytes(1);
  tcp_fasttmr();
  /* stock lwIP's first acknowledgement loses the scale's rounding */
  CHECK(ON_WIRE(START_WND - fill_window() - 1) == 0);
  check_accounting();
  finish();

  open_active(1);
  CHECK(TCP_WND_MAX(conn.pcb) == START_WND);
  CHECK(peer.wnd == START_WND);
  CHECK(fill_window() == START_WND);
  check_accounting();
  finish();
}

/* A peer without window scaling: the window is never more than its SYN said. */
static void test_peer_without_scaling(void)
{
  open_passive(0);
  CHECK(TCP_WND_MAX(conn.pcb) == START_WND_PLAIN);
#if LWIP_TCP_RCV_WND_GROW
  tcp_rcv_wnd_grow(conn.pcb);
  CHECK(TCP_WND_MAX(conn.pcb) == START_WND_PLAIN);
  check_accounting();
#endif
  CHECK(fill_window() == START_WND_PLAIN);
  peer.segments = 0;
  read_bytes(conn.unread);
#if LWIP_TCP_RCV_WND_GROW
  CHECK(peer.segments > 0);
  CHECK(peer.wnd == START_WND_PLAIN);
#else
  /* The port's TCP_WND_UPDATE_THRESHOLD is a quarter of TCP_WND, more than
     this whole window: the peer is never told that there is room again. */
  CHECK(peer.segments == 0);
#endif
  check_accounting();
  CHECK(tcp_close(conn.pcb) == ERR_OK);
  CHECK(peer.flags & TCP_FIN);
  finish();
}

/* Reading announces the window again after a quarter of it, not after a
   quarter of the full window, which a small one never reaches. */
static void test_update_threshold(void)
{
  const u32_t quarter = START_WND / 4;
  open_passive(1);
  fill_window();
  peer.segments = 0;

  read_bytes(quarter - 1);
  CHECK(peer.segments == 0);
  read_bytes(1);
  CHECK(peer.segments == 1);
  CHECK(peer.flags == TCP_ACK);
  CHECK(peer.wnd == ON_WIRE(quarter));
  check_accounting();
  finish();
}

/* Close with everything read sends a FIN, with unread data a RST. */
static void test_close(int unread, int grow)
{
  open_passive(1);
  send_bytes(2 * MSS);
#if LWIP_TCP_RCV_WND_GROW
  if (grow) {
    tcp_rcv_wnd_grow(conn.pcb);
  }
#else
  LWIP_UNUSED_ARG(grow);
#endif
  read_bytes(conn.unread - (unread ? 1 : 0));
  check_accounting();
  CHECK(tcp_close(conn.pcb) == ERR_OK);
  CHECK(!!(peer.flags & TCP_RST) == unread);
  CHECK(!!(peer.flags & TCP_FIN) == !unread);
  finish();
}

/* The peer's FIN takes one sequence number that nobody reads: lwIP gives it
   back itself, up to the connection's own maximum. */
static void test_peer_closes_first(int grow)
{
  open_passive(1);
  send_bytes(MSS);
#if LWIP_TCP_RCV_WND_GROW
  if (grow) {
    tcp_rcv_wnd_grow(conn.pcb);
  }
#else
  LWIP_UNUSED_ARG(grow);
#endif
  read_bytes(conn.unread);
  from_peer(TEST_LOCAL_PORT, conn.pcb->rcv_nxt, TCP_FIN | TCP_ACK, 0, 0);
  CHECK(conn.eof);
  CHECK(conn.pcb->state == CLOSE_WAIT);
  check_accounting();
  CHECK(tcp_close(conn.pcb) == ERR_OK);
  CHECK(peer.flags & TCP_FIN);
  CHECK(!(peer.flags & TCP_RST));
  finish();
}

#if LWIP_TCP_RCV_WND_GROW
/* Doubling, up to TCP_WND exactly, with unread data in the queue; each step
   is announced by the next read and the peer can use all of it. */
static void test_grow(void)
{
  u32_t expected = SMALL_WND;
  int steps = 0;
  open_passive(1);
  while (expected < TCP_WND) {
    u32_t before = expected;
    fill_window();
    CHECK(conn.pcb->rcv_wnd == 0);
    tcp_rcv_wnd_grow(conn.pcb);
    expected = LWIP_MIN(2 * expected, TCP_WND);
    CHECK(TCP_WND_MAX(conn.pcb) == expected);
    check_accounting();
    peer.segments = 0;
    read_bytes(1);
    if (expected - before >= MSS) { /* the last step adds too little to announce */
      CHECK(peer.segments == 1);
      CHECK(peer.wnd == ON_WIRE(expected - conn.unread));
    }
    read_bytes(conn.unread);
    steps++;
  }
  CHECK(steps == 5); /* 64 KB, 128, 256, 512, 1 MB less five units, 1 MB */
  tcp_rcv_wnd_grow(conn.pcb);
  CHECK(TCP_WND_MAX(conn.pcb) == TCP_WND);
  check_accounting();
  finish();
}

/* Random sending, reading and growing. capture_output() checks after every
   segment that the right edge never moves back. */
static void test_random_schedule(void)
{
  u32_t x = 1;
  int run, op;
  for (run = 0; run < 50; run++) {
    open_passive(1);
    for (op = 0; op < 2000; op++) {
      u32_t max = TCP_WND_MAX(conn.pcb);
      u32_t arg;
      x = x * 1103515245u + 12345u;
      arg = (x >> 8) & 0xFFFF;
      switch ((x >> 24) % 8) {
        case 0: case 1: case 2: case 3: {
          u32_t room = peer.edge - conn.pcb->rcv_nxt;
          u32_t len = LWIP_MIN(room, 1 + arg % (4 * MSS));
          if (len > 0) {
            send_bytes(len);
          }
          break;
        }
        case 4: case 5:
          read_bytes(LWIP_MIN(conn.unread, 2 * arg));
          break;
        case 6:
          tcp_fasttmr();
          break;
        default:
          if (arg % 100 == 0) {
            tcp_rcv_wnd_grow(conn.pcb);
          }
          break;
      }
      CHECK(TCP_WND_MAX(conn.pcb) >= max);
      CHECK(TCP_WND_MAX(conn.pcb) <= TCP_WND);
      check_accounting();
    }
    finish();
  }
}
#endif /* LWIP_TCP_RCV_WND_GROW */

int main(void)
{
  int grow;

  lwip_init();
  test_tcp_init_netif(&test_netif, &txcounters, &test_local_ip, &test_netmask);
  test_netif.output = capture_output;

  test_stalled_connection();
  test_peer_without_scaling();
  test_update_threshold();
  for (grow = 0; grow <= LWIP_TCP_RCV_WND_GROW; grow++) {
    test_close(0, grow);
    test_close(1, grow);
    test_peer_closes_first(grow);
  }
#if LWIP_TCP_RCV_WND_GROW
  test_grow();
  test_random_schedule();
#endif

  printf("rcvwnd_test (LWIP_TCP_RCV_WND_GROW=%d): all scenarios passed (%d checks)\n",
         LWIP_TCP_RCV_WND_GROW, checks_run);
  return 0;
}
