# Release notes — lwip-amiga 1.10

Changes since v1.9. Ships `bsdsocket.library` 4.110.

Nothing to change in your configuration.

---

## Bug fixes / Improvements

- **Uploads no longer stop for a second or more when a few packets are lost.**
  A single fast upload could stand still for one to three seconds each time it
  reached the speed of the line, on a local network too. Contributed by flype44.
- **Uploads to distant servers recover much faster from lost packets.** With a
  delay of 50 to 100 ms, an upload crept along for many seconds after the first
  loss.
- **Receiving takes less CPU time.** On a CM4 the CPU was 27 % busy instead of
  36 % with a UDP stream of 230 Mbit/s, and 42 % instead of 44 % with a TCP
  download of 855 Mbit/s. After an idea by flype44.
- **A program that stops reading no longer takes the network from the others.**
  Eight paused downloads were enough to stop all other traffic, and they could
  not go on themselves either. Their data now moves to ordinary memory, at most
  1/16 of the free Fast RAM. After a change by flype44.
- **A download takes memory only as its program reads.** Each connection starts
  with room for 64 KB of unread data, which grows to 1 MB while the program
  keeps up. It was 1 MB from the start.
- **Programs no longer crash at random right after opening the library.** A
  program's first socket calls could run left-over code of a program that had
  ended. Found by Sdursun.
- **Downloads from devices without TCP window scaling no longer pause every
  64 KB.** These are mostly old or very small systems. The stack did not tell
  them when the program had read its data.

---

## For developers

- Building needs emu68-common 3.0.
- The lwIP fork has a new option, `LWIP_TCP_RCV_WND_GROW`, on in this build: a
  connection's receive window starts at `TCP_WND_INITIAL`, and the port raises
  it with `tcp_rcv_wnd_grow()`.
- A profile build takes its clock from the device tree. Without one, the stack does not start
  in such a build.

---

# Release notes — lwip-amiga 1.9

Changes since v1.8. Ships `bsdsocket.library` 4.109.

Nothing to change in your configuration.

---

## Bug fixes / Improvements

- **`TYPE=AUTO` uses the fast netdev interface of a driver that offers both.**
  A driver that speaks netdev and SANA-II (genet.device 5.0) was run over
  SANA-II, because it also calls itself a SANA-II device.
- **The commands in `C:` are about 33 KB smaller in all:** they no longer
  carry symbol tables that nothing reads. Contributed by TuKo1982.
- **A client can reconnect at once from a port it has just used.** When the
  Amiga had closed a connection first, a new connection from the same client
  port stalled for up to 2 minutes or timed out: about one call in 300 from a
  Linux client to a small command server. Contributed by TuKo1982.

---

## For developers

- The lwIP fork has a new option, `LWIP_TCP_TW_REOPEN`, on in this build: a
  plain SYN above the end of a connection in TIME-WAIT reopens it, as BSD and
  Linux do, and the new connection starts above the old one's sequence numbers.
- The `TYPE=AUTO` probe decides by `NETDEV_CMD_ATTACH` in the
  `NSCMD_DEVICEQUERY` command list, whatever device type the driver reports.
- `netdev.h` defines the claim a driver that offers both interfaces keeps:
  when a SANA-II opener holds a unit against `NETDEV_CMD_ATTACH`, and that its
  SANA-II side refuses with `S2ERR_OUTOFSERVICE` while a netdev stack holds the
  unit. It also defines the open request: a plain `IOStdReq`, or an
  `IOSana2Req` whose `ios2_BufferManagement` holds SANA-II tags or NULL and
  stays as the driver leaves it until `CloseDevice()`.

---

# Release notes — lwip-amiga 1.8

Changes since v1.6. Ships `bsdsocket.library` 4.108. Version 1.7 was never
published, so its changes are listed here.

A compatibility release. Nothing to change in your configuration.

---

## Bug fixes / Improvements

- **Older network programs can read the interface address again.**
  Programs written for AmiTCP ask for the interface list and addresses
  with the classic `SIOCGIFCONF` / `SIOCGIFFLAGS` / `SIOCGIFADDR` requests.
  These got an error, so for example `GetIPAddress` printed "N/A", and
  scripts that test the network with it thought it was down. The stack now
  answers them, with the same names and addresses `netinfo` shows.
- **The network can be shut down while older daemons are running.** A
  program written for AmiTCP that waits for Ctrl-C in `WaitSelect()` (it
  puts Ctrl-C in its own signal mask) was told "interrupted" with the
  Ctrl-C still pending, instead of receiving it as one of its signals.
  Built with libnix, such a program was then ended by its own C library
  before it could close the network library, and `NetShutdown` waited
  for it forever. It now gets the Ctrl-C back as a signal, as on AmiTCP,
  and quits cleanly.
- **Programs no longer miss signals in `WaitSelect()`.** A signal was only
  reported if it arrived during the wait: with a socket already ready, or
  on a zero-timeout poll, it went unnoticed. One that arrived together
  with Ctrl-C was lost.
- **A name too long for `ENV:netstack.prefs` is no longer cut short.** A
  `HOSTNAME`, `DOMAIN`, `MDNS_SERVICE` or `NETWORK` name that does not fit is
  refused with a warning in the log, since its first part would be a different
  name. The default stays, or the entry is left out.
- **`MDNS` also takes `true` and `false`,** like the switches in
  `ENV:genet.prefs`.
- **An `MDNS_SERVICE` port must be a number and nothing else:** `80x` is refused
  with the usual warning.
- **NetSpeed ignores a saved `INTERFACE` too long to hold,** rather than looking
  for a shortened name.

---

## For developers


- `IoctlSocket()` answers the read-only interface requests `SIOCGIFCONF`,
  `SIOCGIFFLAGS`, `SIOCGIFADDR`, `SIOCGIFDSTADDR`, `SIOCGIFBRDADDR`,
  `SIOCGIFNETMASK`, `SIOCGIFMETRIC` and the 4.3BSD `OSIOCGIF*` forms
  (`osockaddr`), with the netinclude numbering and structs. Interface
  names are the `ObtainInterfaceList` ones, so a name from `SIOCGIFCONF`
  can be passed back. Unknown names give `ENXIO`, `SIOCGIFBRDADDR` on a
  non-broadcast interface `EINVAL`; the `SIOCSIF*` set requests stay
  `EINVAL` (interfaces are configured with `AddNetInterface`). An interface
  with no address yet answers the address requests with `EADDRNOTAVAIL`,
  and `SIOCGIFCONF` lists it with a zeroed sockaddr.
- `WaitSelect()`: a break bit that is also in the caller's `*signals` mask
  is reported as a user signal, consumed, as AmiTCP does. A break outside
  the user mask still returns -1/`EINTR` with the break re-posted, per the
  autodoc, and now leaves any user signal taken with it pending.
- `WaitSelect()` reports and clears pending user-mask bits on every return
  of 0 or more, as the autodoc specifies, not only after waiting.

---

## Documentation

- USB network adapters work under Neptune as well as Poseidon, and the README,
  the architecture document and the comments now say so.

---

## Build & tooling

- `find_package()` asks for emu68-common 2.0 or newer, the version the stack
  builds against: an older one fails at configure instead of mid-build.

---

# Release notes — lwip-amiga 1.6

Changes since v1.5.

A tuning release with one new tool. Nothing to change in your configuration.

---

## New features

### NetSpeed — watch what the network is doing

A window showing throughput in both directions (current, average and peak),
the link speed and a scrolling graph of the last few minutes, for any
interface, `netdev` or SANA-II. Everything is set from the **Settings** menu;
**Settings » Save** keeps it in `ENV:NetSpeed.prefs`. The window iconifies to
an AppIcon, and `NetShutdown` closes it. Start it from Workbench, or with
`Run >NIL: C:NetSpeed`.

### The stack tells the driver when something is waiting

No single receive interrupt moderation setting suits both downloads (long
timeout, big batches) and request-and-answer traffic (short timeout, prompt
replies). The stack now tells the driver whether anything is waiting on the
next frame, and the driver moderates accordingly: replies come faster and
downloads keep their speed. Needs **genet.device 4.3** or newer; older drivers
keep their fixed moderation. Nothing to configure.

---

## Bug fixes / Improvements

- **Request-and-answer traffic is quicker.** Received data is acknowledged as
  soon as a full batch arrives instead of later than the sender expects, and a
  lone acknowledgement no longer waits long enough for the peer to resend and
  slow itself down. Measured against Samba; `smb2fs` users should notice.
- **Faster SANA-II transfers.** The per-frame copies are quicker, and received
  frames are laid out so the stack can read them without shuffling. With
  genet.device 3.16, which arranges its outgoing frames the same way, a
  full-size send copy drops from 3.9 µs to 0.9 µs.
- **Large UDP datagrams are no longer sent incomplete.** A datagram too big for
  one frame travels as several, and any the driver could not take were dropped
  while the program was told the send had succeeded — so the datagram arrived
  broken or not at all, and benchmarks reported more than the wire can carry.
  One is now sent only when the interface can take all of it; a program with
  more to send waits its turn instead. With genet.device 3.16, which now queues
  sends rather than failing them when busy, 64 KB datagrams go out at wire
  speed over SANA-II; netdev drivers need no update.
- **Accepting a connection on a handed-over listening socket no longer
  crashes.** A connection arriving while the socket was being passed between
  programs is refused with a reset, as a full accept queue already was; the
  peer can retry once the new owner has it.

---

## For developers

- UDP and raw send now applies backpressure instead of losing fragments: a
  blocking `send()` waits for room on the interface (`SO_SNDTIMEO` applies), a
  nonblocking one gets `EWOULDBLOCK`, and `WaitSelect()` reports the socket
  writable only once a maximum-size datagram would fit — the Linux behaviour.
- `send()`/`sendto()` with no destination on an unconnected UDP socket returns
  `EDESTADDRREQ`, as `sendmsg()` already did and as BSD specifies; it used to
  surface lwIP's error as `EINVAL`.
- **`sockbench rr` / `rrsel`** measure request/response latency (exchanges per
  second and latency spread). `rrsel` replays libsmb2's call sequence.
- **`sockbench udprx`** now paces the peer: it takes a rate (default
  100 Mb/s, `0` for the old unpaced flood) and reports what arrived against
  it. The unpaced number measured behaviour under a flood, which no real
  sender produces. Update `scripts/tcp-bench-peer.py` on the PC to match.
- **`test/ackagg`**: host-side regression test for the acknowledgement policy.
- `netdev` ABI: new `NETDEV_CMD_SET_RX_PROFILE` command and `NDCF_RX_PROFILE`
  capability bit. `NETDEV_ABI_VERSION` stays 1; the command is only sent to
  drivers that advertise the bit.
- `memcpy` is emu68-common's interrupt-callable `movem.l` routine for the whole
  library, lwIP's `MEMCPY` included.
- Log, diag and `vsyslog` lines are formatted by emu68-common's formatter (same
  C rules as before: 32-bit `%d`/`%u`/`%x`, `%p`); the stack's own copy is gone.

---

# Release notes — lwip-amiga 1.5

Changes since v1.3.

---

## Breaking changes

### Network interfaces are now started explicitly

Opening `bsdsocket.library` now brings the stack up with only the loopback
interface. Real interfaces are added by the new `AddNetInterface` command,
normally from `S:Network-Startup` at boot — the installer sets this up for
you. If you update by copying files instead of running the installer, add
this line to `S:Network-Startup` (or run it once after boot):

    AddNetInterface DEVS:NetInterfaces/~(#?.info) QUIET

Interface settings moved with it: each interface is now described by its own
file in `DEVS:NetInterfaces/` (see the README for the format), and
`ENV:netstack.prefs` keeps only the stack-wide settings such as hostname,
DNS servers and mDNS.

---

## New features

### SANA-II driver support

The stack now drives classic SANA-II network drivers — Poseidon USB Ethernet
adapters, network cards, and other Ethernet-type SANA-II drivers — beside its
native `netdev` interface (non-Ethernet SANA-II, such as Token Ring, ArcNet or
serial-line drivers, isn't supported). `AddNetInterface` detects the driver
type automatically (the new optional `TYPE` interface-file option forces
`NETDEV` or `SANA2` when needed), and everything works the same either way:
DHCP, mDNS, multicast, VLAN, the interface query functions.

SANA-II is a copy-based driver interface without checksum offload, so
throughput is a fraction of the netdev path — measured at ~290 Mb/s in and
~300 Mb/s out on a gigabit LAN against the SANA-II build of `genet.device`.

This makes the driver you use an open choice rather than a fixed one, so
`genet.device` 4.x is no longer the only network driver the stack can work
with. It stays **one interface at a time**, though — see *Known limitations*.

### Interface management commands

Roadshow-style control over the running stack: `AddNetInterface` brings up
interfaces from `DEVS:NetInterfaces/` files and waits until they are usable
(link up, DHCP lease bound); `RemoveNetInterface` takes one down again; and
`NetShutdown` stops the whole stack, waiting for network programs to quit
and then unloading the library from memory. Interface files can also be
started from Workbench by double-clicking them.

### `ping` and `traceroute` commands

The classic network diagnostics, with Roadshow-compatible templates and
output. `ping` reports round-trip times, packet loss and duplicates;
`traceroute` shows the gateways a packet crosses on its way to a host.
`ping RECORDROUTE` is not supported by this stack and says so; `DEBUG` and
`DONTROUTE` are accepted but have no effect.

For raw-socket programs, `setsockopt(IP_HDRINCL)` now works: the library
completes the IP header the same way a BSD kernel would (checksum and
length always; source address and packet id when left zero).

### `arp` command

Displays, sets and deletes entries in the stack's ARP table, with a
Roadshow-compatible template: `arp ALL` lists the table, `arp SET <host>
<mac>` pins an entry, `arp DELETE <host>` removes one, and `FILE` loads a
batch of entries from a file. Published/proxy ARP entries are not supported
by this stack. Programs can drive the same machinery through the classic
`SIOCSARP`/`SIOCGARP`/`SIOCDARP` `IoctlSocket()` requests, which are now
implemented.

### TCP out-of-band data (MSG_OOB)

TCP urgent data now works end to end: `MSG_OOB` on send and receive,
`SO_OOBINLINE`, `SIOCATMARK`, exception reporting in `WaitSelect()` and the
`SetSocketSignals()` urgent-data signal all behave as on 4.4BSD. Programs
that use urgent data — telnet clients sending interrupts, mainly — now work
as intended. This takes the bsdsocktest conformance score from 138/142 to
**141/142**.

### FIOASYNC

`IoctlSocket(FIOASYNC)` is now a real per-socket toggle for SIGIO delivery.
It defaults on — on the Amiga, arming the signal mask with
`SetSocketSignals()` is itself the opt-in, and AmiTCP-era programs rely on
that; `FIOASYNC(0)` opts a socket back out.

### NetLogViewer

`NetLogViewer` is a Commodity (`CX_POPKEY/K,CX_PRIORITY/K/N,CX_POPUP/K`,
default hotkey `shift alt f8`, Exchange Show/Hide, the same names as icon
tooltypes from Workbench) that captures every message the stack and its
clients log and shows it in a window with time, origin and severity.
The list keeps the last 1000 lines and can be saved to a file.
`NetShutdown` makes the viewer exit, like every other network program.
It ships with a Workbench icon.

Start it before `AddNetInterface` to see the whole bring-up, for example
from `S:Network-Startup`:

    Run >NIL: C:NetLogViewer CX_POPUP NO

The stack keeps the last 16 lines of its own boot and replays them to a
viewer that starts late, so even the configuration warnings from the first
`OpenLibrary` reach the window.

### The stack keeps a log

`bsdsocket.library` now reports what it does in every build, not only in
debug builds: interface bring-up and removal, driver selection, link up and
down, DHCP leases and addresses, DNS in effect, mDNS announcements,
`netstack.prefs` mistakes, shutdown progress, and failures. Delivery is
public `SBTC_LOG_HOOK` tag, so any program can subscribe to the same stream,
and `syslog()` from applications reaches it too — with the program's name as
the origin and `%m` expanded to the current error text.
There is no log file or console sink (`SBTC_LOG_FILE_NAME` stays
unsupported); the viewer saves the list itself.

### Error texts

`SBTC_ERRNOSTRPTR` and `SBTC_HERRNOSTRPTR` now return the BSD text for an
`errno` or `h_errno` code. `SBTC_LOGFACILITY` defaults to `LOG_USER` as
documented.

---

## Bug fixes / Improvements

### UDP connect now commits the local address

Connecting a UDP socket now fixes the local address the same way BSD does,
so `getsockname()` afterwards reports the address the sends will actually
use instead of `0.0.0.0` — the classic way for a program to find out which
of its addresses routes to a given destination. Connecting toward a
destination with no route now fails with `ENETUNREACH` instead of appearing
to succeed.

---

## Known limitations

### One network interface at a time

Besides loopback the stack carries a single interface: a second
`AddNetInterface` is refused with *"an interface is already installed
(RemoveNetInterface first)"*. Swapping interfaces means `RemoveNetInterface`
followed by `AddNetInterface`.

This matters at boot, where the line in `S:Network-Startup` globs the whole
drawer. If `DEVS:NetInterfaces/` holds more than one file, the
highest-priority one is added and the rest are refused — and because that
line passes `QUIET`, the refusals are silent. Order the candidates with a
`PRI=<n>` tooltype on the interface files' icons (higher wins, ties
alphabetically), or keep one file in the drawer and the others in
`SYS:Storage/NetInterfaces/`.

---

# Release notes — lwip-amiga 1.3

Changes since v1.2.

---

## Breaking changes

None.

---

## Bug fixes / Improvements

### Fixed a buffer overrun when the hostname is long

The DHCP client builds its outgoing messages in a fixed-size option buffer
sized, by default, to the 68-byte protocol minimum. That is not enough once
the hostname option is included: when requesting a lease the hostname is
written *before* the parameter request list, but the hostname length check
only reserved room for its own option header and the end marker — not for
the request list that still had to follow. A hostname of roughly 53
characters or more therefore wrote a few bytes past the end of the message
buffer, corrupting whatever the network stack had allocated next.

The buffer is now sized for the longest hostname `netstack.prefs` accepts
(63 characters), with headroom. The DHCP packets actually put on the wire
are unchanged — the message is trimmed to its real content length before
sending.

Only reachable with a long `HOSTNAME` in `netstack.prefs`; the default
(`amiga`) is nowhere near the limit.

---

# Release notes — lwip-amiga 1.2

Changes since v1.1.

---

## Breaking changes

None.

---

## Bug fixes / Improvements

### The library no longer tears the network down when apps close it

Some programs open and close `bsdsocket.library` around every individual
call instead of holding it open, which routinely drops the library's open
count to zero. Previously that could let the library be expunged between
calls — dropping the DHCP lease, detaching the network driver, and unloading
code the driver's background task was still calling into. The library now
refuses to expunge while its network stack is running, the same way it
already refuses while callers still have it open.

### Fixed a false "online" reading from connectivity checks

A `select()`/`WaitSelect()` check for whether a socket is ready to write
could report a TCP socket as ready before it had actually connected — in
particular right after a `connect()` that failed immediately because there
was no route (no DHCP lease, cable unplugged). Software that uses this
pattern to check connectivity could report the Amiga as online while it had
no network at all. Writability now correctly waits for the connection to
complete, matching standard BSD socket behavior. `send()` on such a socket
also now fails cleanly with `ENOTCONN` instead of an unexpected low-level
error.

---

## Build & tooling

### GCC 16.1 build portability

`netstack` and `bsdsocket_library` now build cleanly under GCC 16.1. No
behavior change:

- `ndif_pseudo_sum`'s read of the packed `ip_hdr`'s `src` field is now
  wrapped in a scoped `-Waddress-of-packed-member` pragma. The address is
  always even here (14-/18-byte Ethernet header + a 12-byte fixed offset into
  the IP header, both even), which m68k reads natively — the warning doesn't
  reflect a real alignment risk on this target.

---

# Release notes — lwip-amiga 1.1

Changes since v1.0.

---

## Breaking changes

These only matter if you're writing a driver or another stack against the `netdev`
interface — they have no effect on end users.

### The `netdev` header moved

It now lives at `include/devices/netdev.h`, alongside the other Amiga device headers,
instead of `include/netdev.h`.

### A few driver-only statistics moved out of the standard counters

A handful of low-level counters (RX buffer shortages, rejected sends, and similar) moved
out of the standard statistics block and into the new `GET_COUNTERS` command described
below, where each driver can report whatever counters fit its hardware. The standard
block stays small and the same for every driver. `netdev-stats` already uses the new
command, so nothing changes for anyone using the tools.

### The netdev interface got a tidy-up alongside the speed work

Transmit completion is now signalled in batches (a new `ndo_TxKick`), and two buffer sizes
the stack and driver used to assume about each other are now negotiated at attach. 

---

## New features

### Faster TCP upload — now near line rate

TCP upload climbed from **681 to 906 Mb/s**, so uploads and downloads now both run close
to the wire. Three send-path optimisations did it:

- **Fewer trips for acknowledgements.** Incoming ACKs for data we sent are now merged the
  same way received data already was, so a burst of them is handled in one pass instead of
  one at a time.
- **One "go" signal per burst.** The driver is told to start transmitting once per batch
  of packets instead of once per packet, cutting a slow hardware write out of the hot path.
- **Reclaiming sent packets off the critical path.** Finished transmit buffers are freed
  without competing for the lock the application uses to send, removing a stall between
  the two.

The stack is now wire-bound in both directions on gigabit: further work on the network
path frees CPU for the application rather than adding Mb/s.

Measured with `sockbench` on a local wired gigabit network (release build, single stream,
against `genet.device` 4.0):

| Test | Speed |
|---|---|
| Download (TCP) | **945 Mb/s** |
| Upload (TCP) | **906 Mb/s** |
| Download (UDP, 64 KB chunks) | **957 Mb/s** |
| Upload (UDP, 64 KB chunks) | **957 Mb/s** |

Over a real internet connection (measured with AmiSpeedTest), the stack reached
**854 Mb/s down / 84 Mb/s up** — matching 841/82 Mb/s from a PC on the same line via
speedtest.net.

### Reachable by name: mDNS and DNS-SD

The stack answers for `<HOSTNAME>.local`, so any Mac, PC, or phone on the network can
reach the Amiga by name with no DNS server and no static address — `ping amiga.local`
just works. Services are advertised too (DNS-SD/Bonjour): list them in `netstack.prefs`
as `MDNS_SERVICE = _ftp._tcp 21`, or register them as they start with
`mdns ADD _ftp._tcp PORT 21`, which is usually what you want since Amiga daemons
launch after the stack. Set `MDNS = no` to turn it all off.

### More detailed driver statistics

`netdev-stats COUNTERS` now shows a much fuller picture of what the network hardware is
doing — for `genet.device`, that's every statistic the chip itself keeps, the same set
you'd see with `ethtool -S` on Linux, alongside the driver's own counters.

---

## Bug fixes / Improvements

### Fixed a duplicated drop count

A dropped-packet count reported to interface-monitoring tools (`IFQ_OutputDrops`) was
counting some drops twice. It now reports the correct number.

---

## Tools

`mdns` ships as a new tool: multicast DNS client and DNS-SD service control (see the
[README](README.md)). `netdev-stats` gains the `COUNTERS` view above; both tools take
ReadArgs-style command lines (`?` prints the template).

---

# Release notes — lwip-amiga 1.0

First public release. A fast, modern TCP/IP stack for classic AmigaOS 3.2, released
together with the first driver that supports it: `genet.device` 4.x, for the Raspberry
Pi 4/CM4's onboard Ethernet under PiStorm/Emu68.

**This is not a SANA-II stack** — lwip-amiga uses a new driver interface, not the one
Roadshow, AmiTCP, and every other Amiga network driver speaks. See the
[README](README.md) for what that means and who this release is for.

Ships `bsdsocket.library`, version 4.100 — the standard AmiTCP/Roadshow-compatible
socket API, installed to `LIBS:`.

---

## Highlights

### Performance

Measured with `sockbench` on a local wired gigabit network (
against pre-release `genet.device` 4.0):

| Test | Speed | % of line rate |
|---|---|---|
| Download (TCP) | **942 Mb/s** | 94% |
| Upload (TCP) | **681 Mb/s** | 68% |
| Download (UDP) | **944 Mb/s** | 94% |
| Upload (UDP, 64 KB chunks) | **961 Mb/s** | 96% |

Over a real internet connection (measured with AmiSpeedTest), the stack reached
**847 Mb/s down / 69 Mb/s up** — this network's full ISP line rate in both directions, so
the internet link, not the Amiga, was the limit.

These gains come from a handful of changes under the hood:

- **A zero-copy driver interface.** The new `netdev` interface hands data directly
  between the driver and the stack instead of copying it back and forth, and offloads
  checksum calculation to the network hardware where it can.
- **Batching incoming data.** Packets that arrive together on the same connection get
  merged into a single delivery to the application, instead of being handled one at a
  time — roughly 25x fewer trips through the stack.
- **A faster memory pool for packets.** Packet buffers are handed out and returned from
  a small set of fixed-size pools instead of a general-purpose allocator, and each
  buffer is sized to line up cleanly with the hardware's cache and DMA requirements.
- **Cached outgoing headers.** The network header for each destination is worked out
  once and reused, instead of being recalculated for every outgoing packet.
- **A small fix to lwIP itself**, speeding up repeated sends on the same
  connection.

Every change above was measured and verified on real hardware before being kept.

### Test results

Run against bsdsocktest, a conformance suite for `bsdsocket.library`, on real Raspberry
Pi 4/PiStorm hardware:

**138 of 142 tests pass outright. 4 are skipped. None fail.**

Three of the 4 skips cover advanced or rarely-used features:

- Out-of-band TCP data (`MSG_OOB`) — 2 tests
- Asynchronous socket notification (`FIOASYNC`)

The fourth is more a buffer-sizing quirk than a gap: the test forces a non-blocking
`send()` to return `EWOULDBLOCK` by writing 1 MB without draining it, but lwip-amiga's
TCP send buffer is deliberately sized to exactly 1 MiB for throughput on fast links, so
the test's fixed 1 MB probe runs out just short of the wall it's trying to hit. The
backpressure path itself (`tcp_sndbuf()` accounting) is real and correct; this test just
wasn't sized to reach it.

(A fifth test, `ReleaseCopyOfSocket`, is implemented and counted above as passing — the
raw suite log can show it skipped on a second run of the suite without a reboot, a
test-harness quirk rather than a library limitation.)

None of these affect typical networking software.

### A new driver interface: `netdev`

lwip-amiga does not use SANA-II, the driver interface every other Amiga network stack
speaks. Instead it defines a new interface, `netdev` (`include/netdev.h`), built from
the ground up for zero-copy transfers and hardware offload — the driver owns and hands
off its own buffers instead of copying data back and forth, and negotiates capabilities
like checksum offload and interrupt coalescing at startup. It's an open, freely reusable
interface — any driver or stack can implement it. Today, `genet.device` 4.x is the only
driver that does.

### VLAN support

lwip-amiga can tag and filter a single VLAN (`VLAN = vid[,pcp]` in `netstack.prefs`),
with hardware checksum offload still active on tagged traffic.

### The TCP/IP core

Built on [lwIP](https://savannah.nongnu.org/projects/lwip/) 2.2.1, a mature,
widely-used open-source TCP/IP stack, with an AmigaOS-specific layer on top. IPv4, TCP,
UDP, ICMP, DHCP, and DNS are all supported.

### `bsdsocket.library`

The standard Amiga networking API programs already use — 76 of 121 entry points
implemented, covering everyday socket use (connect, send, receive, select, DNS lookups
both forward and reverse, `getaddrinfo`, and more). See the [README](README.md) for
what's not yet implemented and why.

### Tools

`netinfo` and `netdev-stats` ship with this release — see the [README](README.md) for
what each does.

---

## Known limitations

- Recovery from several dropped packets in a row is slower than it could be (falls back
  to a full timeout instead of a fast selective resend) — not an issue on a normal wired
  LAN.
- TCP upload runs at about 68% of line rate; the driver's packet-submission path is the
  current bottleneck, not the stack.
- A handful of advanced/legacy `bsdsocket.library` calls aren't implemented: Roadshow's
  interface-configuration/routing/monitoring calls, `mbuf_*`/`bpf_*`, and (by design) the
  private `ipf_*` packet filter.
