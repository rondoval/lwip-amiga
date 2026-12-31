# LWIP_TCP_RCV_WND_GROW regression tests

Deterministic host tests (gcc + ASAN/UBSAN) for the fork's growing receive
window: a connection starts with 64 KB (`TCP_WND_INITIAL`), the application
enlarges it with `tcp_rcv_wnd_grow()`, and it never shrinks. Reuses the fuzz
harness shim (`../fuzz/shim`) and lwIP's own unit-test helper (`tcp_helper.c`);
nothing is vendored.

```
./build.sh && ./rcvwnd_test && ./rcvwnd_test_off
```

`build.sh` compiles the scenarios twice: `rcvwnd_test` with the option on (the
port's setting) and `rcvwnd_test_off` with stock lwIP behaviour, which proves
that the scenarios can tell the two apart.

Every connection goes through a real handshake, so the window scale option is
negotiated as on the wire. The oracle is the wire too: each segment leaving
`netif->output` is decoded, and the right edge of its window may never move back
(RFC 9293, 3.8.6).

Covered:

- A connection nobody reads takes 64 KB from its peer and no more; stock lwIP
  takes 1 MB. Both for connections we open and for those we accept.
- A peer without window scaling stays at the window of our SYN, and growing does
  nothing.
- Reading announces the window again after a quarter of the connection's own
  window. With the port's threshold (a quarter of `TCP_WND`) stock lwIP never
  tells a peer without window scaling that there is room again.
- `tcp_close()` sends a FIN when everything was read and a RST when not, before
  and after growing, and after the peer closed first.
- Growing doubles the window up to exactly `TCP_WND`, with unread data queued,
  and the peer can use all of it.
- 50 random schedules of sending, reading and growing.

The policy, when to grow, is the socket layer's (`src/bsdsocket/sb_io.c`).
