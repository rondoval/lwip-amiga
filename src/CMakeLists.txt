# SPDX-License-Identifier: BSD-3-Clause
# bsdsocket.library — Amiga-side build (via the emu68-driver-stack superproject).
project(bsdsocket.library VERSION 4.0 LANGUAGES C)

# bsdsocket.library's runtime version. The ABI major stays 4 (the AmiTCP/Roadshow
# contract apps test via OpenLibrary("bsdsocket.library", 4)); the revision is derived
# from the component release version (top-level project(lwip-amiga VERSION x.y)) so it
# increments monotonically with each release and survives a major bump:
# 0.1 -> 4.1, 0.2 -> 4.2, 1.0 -> 4.100, 5.3 -> 4.503. Assumes minor < 100 (lib_Revision
# is a UWORD, so major up to ~655 fits).
set(BSDSOCKET_ABI_MAJOR ${PROJECT_VERSION_MAJOR})
if(NOT DEFINED lwip-amiga_VERSION_MAJOR)
    set(lwip-amiga_VERSION_MAJOR 0)
    set(lwip-amiga_VERSION_MINOR 0)
endif()
math(EXPR BSDSOCKET_REVISION "${lwip-amiga_VERSION_MAJOR} * 100 + ${lwip-amiga_VERSION_MINOR}")

# Version string (fleet convention)
string(TIMESTAMP CURRENT_DATE "(%d.%m.%Y)")
if(EMU68_BUILD_STAMP)   # local-build marker from the stack's build.sh; empty in releases
    string(APPEND CURRENT_DATE " ${EMU68_BUILD_STAMP}")
endif()
set(VERSTRING "$VER: ${PROJECT_NAME} ${BSDSOCKET_ABI_MAJOR}.${BSDSOCKET_REVISION} ${CURRENT_DATE}")

# SBTC_RELEASESTRPTR: identifies the STACK (component release), not the library
# ABI — what Roadshow reports as "Roadshow 4.364". Apps and conformance suites
# display it and match known behavior by prefix, so keep "lwip-amiga" stable.
set(RELEASE_STRING "lwip-amiga ${lwip-amiga_VERSION_MAJOR}.${lwip-amiga_VERSION_MINOR}")

# Shared warning flags. -m68040 / -fomit-frame-pointer are set stack-wide by the
# toolchain (cmake/toolchain.cmake) and are not repeated per target.
set(LWIP_WARN -Wall -Wextra)

find_package(Emu68Common 3.0 CONFIG REQUIRED) # 3.0: the major version; 2.3: prefs_open(), strfit()

# Sink + tier compile definitions (DEBUG_SINK/DEBUG_SERIAL/PROFILE/DEBUG/TRACE) apply only to
# targets created after this call — it must precede every target in this dir.
emu68_debug_definitions()

# Every program built here is linked with -s: its symbol hunks are 2-3 KB and
# nothing reads them at runtime. Like the call above, this reaches only targets
# created after it, so it precedes them all.
add_link_options(-s)

# --- netstack: lwIP core + Amiga port layer ---------------------------------
# The stack proper as a static library: lwIP compiled with the
# real port configuration (port/amiga/include/lwipopts.h) plus the port
# sources (core lock/time/heap, netdev netif glue).
set(LWIP_DIR ${CMAKE_SOURCE_DIR}/lwip)
include(${LWIP_DIR}/src/Filelists.cmake)

add_library(netstack STATIC
    ${lwipcore_SRCS}
    ${lwipcore4_SRCS}
    ${lwipmdns_SRCS}
    ${LWIP_DIR}/src/netif/ethernet.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netstack.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netstack_mem.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netstack_diag.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netif_base.c
    ${CMAKE_SOURCE_DIR}/port/amiga/rx_gro.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netdev_if.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netdev_rx.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netdev_rxcopy.c
    ${CMAKE_SOURCE_DIR}/port/amiga/netdev_tx.c
    ${CMAKE_SOURCE_DIR}/port/amiga/sana2_if.c
    ${CMAKE_SOURCE_DIR}/port/amiga/sana2_tx.c
    ${CMAKE_SOURCE_DIR}/port/amiga/sana2_pump.c
)

target_compile_options(netstack PRIVATE -O3 ${LWIP_WARN})

# lwIP is our fork (rondoval/lwip, branch amiga-dev), which carries only
# upstreamable patches (docs/TODO.md, "lwIP fork — carried patches"); a false
# warning is silenced here rather than patched there.  At -O3 GCC unrolls the option
# loops in dhcp_discover/select/renew/reboot but cannot bound options_out_len
# (dhcp_create_msg hands it back through a pointer out-param), so it flags the
# last unrolled write as landing exactly at the end of dhcp_msg.options.  The
# reported offset always equals DHCP_OPTIONS_LEN, whatever that is set to --
# it tracks the array end, not a specific overflow.  The one genuinely
# reachable overrun here (dhcp_discover appends the hostname before the
# parameter request list, and the hostname clamp does not reserve room for it)
# is fixed by sizing DHCP_OPTIONS_LEN in port/amiga/include/lwipopts.h.
set_source_files_properties(${LWIP_DIR}/src/core/ipv4/dhcp.c PROPERTIES
    COMPILE_OPTIONS "-Wno-stringop-overflow")

target_include_directories(netstack
    PUBLIC
        ${CMAKE_SOURCE_DIR}/port/amiga/include
        ${CMAKE_SOURCE_DIR}/include
        ${LWIP_DIR}/src/include
)

target_link_libraries(netstack
    PRIVATE
        Emu68Common::common
)

# --- bsdsocket.library ------------------------------------------------------
add_executable(bsdsocket_library
    bsdsocket/main.c
    bsdsocket/vectors.c
    bsdsocket/sb_config.c
    bsdsocket/sb_stack.c
    bsdsocket/sb_netdev.c
    bsdsocket/sb_sana.c
    bsdsocket/sb_netctl.c
    bsdsocket/sb_mdns.c
    bsdsocket/sb_socket.c
    bsdsocket/sb_api.c
    bsdsocket/sb_io.c
    bsdsocket/sb_sockopt.c
    bsdsocket/sb_select.c
    bsdsocket/sb_errno.c
    bsdsocket/sb_log.c
    bsdsocket/sb_taglist.c
    bsdsocket/sb_inet.c
    bsdsocket/sb_resolver.c
    bsdsocket/sb_netdb.c
    bsdsocket/sb_sockpass.c
    bsdsocket/sb_dnsconfig.c
    bsdsocket/sb_ifquery.c
    bsdsocket/sb_ifioctl.c
    bsdsocket/sb_gai.c
    bsdsocket/sb_rdns.c
    bsdsocket/sb_netstat.c
    bsdsocket/sb_arp.c
    bsdsocket/sb_route.c
)

target_compile_definitions(bsdsocket_library
    PRIVATE
        LIBRARY_IDSTRING="${VERSTRING}"
        LIBRARY_VERSION=${BSDSOCKET_ABI_MAJOR}
        LIBRARY_REVISION=${BSDSOCKET_REVISION}
        LIBRARY_NAME="${PROJECT_NAME}"
        RELEASE_STRING="${RELEASE_STRING}"
)

target_compile_options(bsdsocket_library
    PRIVATE
        -O3
        ${LWIP_WARN}
        -Wshadow
        -Wmissing-prototypes
        -Wstrict-prototypes
)

target_link_options(bsdsocket_library
    PRIVATE
        -nostdlib
        -nostartfiles
)

target_link_libraries(bsdsocket_library
    PRIVATE
        netstack
        Emu68Common::common
        -lgcc
)

emu68_enable_lto(netstack)
emu68_enable_lto(bsdsocket_library)
# Layout contract (entry at offset 0, RT_ENDSKIP, no writable sections) belongs to the
# linker, not to source order -- see Emu68CommonModuleLayout.cmake.
# WRITABLE: bsdsocket.library is LoadSeg'd and never placed in ROM, and lwIP's pools
# and pcb tables are genuine writable state -- unlike every .device/.library above it,
# which keeps all of its state in its allocated base.
emu68_module_layout(bsdsocket_library WRITABLE)

set_target_properties(bsdsocket_library PROPERTIES
    OUTPUT_NAME bsdsocket
    SUFFIX ".library"
)

# The netdev ABI header is installed and exported as the Netdev cmake package —
# that is how genet.device consumes the contract. It also ships in the SDK
# (Developer/include/devices/ — see the root CMakeLists packaging step), hence
# the devices/ path: it is a device ABI.
install(FILES ${CMAKE_SOURCE_DIR}/include/devices/netdev.h DESTINATION include/devices)

# SIOC*ARP request codes for IoctlSocket — the NDK netinclude has struct arpreq
# but no codes. Ships in the SDK (Developer/include/net/) for third parties.
install(FILES ${CMAKE_SOURCE_DIR}/include/net/if_arp_ioctl.h DESTINATION include/net)

add_library(netdev_headers INTERFACE)
target_include_directories(netdev_headers
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

install(
    TARGETS netdev_headers
    EXPORT NetdevTargets
)

install(
    EXPORT NetdevTargets
    NAMESPACE Netdev::
    FILE NetdevTargets.cmake
    DESTINATION lib/cmake/Netdev
)

include(CMakePackageConfigHelpers)

configure_package_config_file(
    ${CMAKE_SOURCE_DIR}/cmake/NetdevConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/NetdevConfig.cmake
    INSTALL_DESTINATION lib/cmake/Netdev
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/NetdevConfigVersion.cmake
    VERSION 1.0
    COMPATIBILITY SameMajorVersion
)

install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/NetdevConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/NetdevConfigVersion.cmake
    DESTINATION lib/cmake/Netdev
)

# --- netdev-stats: loss-point counters on release builds --------------------
# Second opener beside the running stack (GET_STATS/GET_LINK/SET_COALESCE
# need no ATTACH) — the perf-tuning eyes when the DEBUG mib/txh prints are
# compiled out. Pure exec/dos + the ABI header; no netstack, no debug glue.
add_executable(netdev-stats
    netdev-stats/netdev-stats.c
)

target_compile_options(netdev-stats PRIVATE -Os ${LWIP_WARN})

target_link_libraries(netdev-stats
    PRIVATE
        netdev_headers
)

install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/netdev-stats
    DESTINATION C
)

# --- sockbench: LAN TCP throughput benchmark --------------------------------
# App-side throughput bench over the socket layer: DNS + nonblocking TCP
# send/recv via the NDK BSD socket API (bsdsocket.library). Drives
# scripts/tcp-bench-peer.py on a LAN peer.
add_executable(sockbench
    sockbench/sockbench.c
)

target_compile_options(sockbench PRIVATE -O3 ${LWIP_WARN})

# sockbench is a developer benchmark — built for local HW testing but deliberately
# not installed, so it stays out of the shipped package.

# --- sigwake: test of the library's wake signals ----------------------------
# Programs that sleep on SBTC_SIGIOMASK or SBTC_SIGEVENTMASK, share a socket or
# take the signal as a task exception, over loopback. A developer test: built
# for local HW testing, not installed.
add_executable(sigwake
    sigwake/sigwake.c
)

target_compile_options(sigwake PRIVATE -Os ${LWIP_WARN})

# --- rxstall: test of programs that stop reading ----------------------------
# Leaves connections unread and checks that the rest of the network goes on.
# Needs scripts/tcp-bench-peer.py on a PC. A developer test: built for local HW
# testing, not installed.
add_executable(rxstall
    rxstall/rxstall.c
)

target_compile_options(rxstall PRIVATE -O2 ${LWIP_WARN})

# --- netinfo: read-only ifconfig-like interface status ----------------------
# A bsdsocket.library client that prints interface address/mask/MTU/MAC/link/
# DNS via the Roadshow interface-query API (ObtainInterfaceList /
# QueryInterfaceTagList). Shipped alongside the library.
add_executable(netinfo
    netinfo/netinfo.c
)

target_compile_options(netinfo PRIVATE -Os ${LWIP_WARN})

install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/netinfo
    DESTINATION C
)

# --- mdns: multicast DNS client + service control ---------------------------
# Resolves and watches .local names over the wire, and drives the responder's
# service list through the stack's control port (include/mdns_ctl.h, shared
# with sb_mdns.c). Shipped alongside the library.
add_executable(mdns
    mdns/mdns.c
)

target_compile_options(mdns PRIVATE -Os ${LWIP_WARN})

target_include_directories(mdns PRIVATE ${CMAKE_SOURCE_DIR}/include)

install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/mdns
    DESTINATION C
)

# --- Roadshow-style network commands ----------------------------------------
# AddNetInterface / RemoveNetInterface / NetShutdown: runtime interface
# management and stack shutdown over the stack's control port
# (include/netstack_ctl.h, shared with sb_netctl.c). Roadshow-compatible CLI
# templates; the interface config-file format (DEVS:NetInterfaces/, parsed in
# addnetinterface.c) reads Roadshow interface files and extends them. Installed
# under their canonical mixed-case names.
add_executable(addnetinterface
    netctl/addnetinterface.c
    netctl/netctl_client.c
)
target_compile_options(addnetinterface PRIVATE -Os ${LWIP_WARN})
target_include_directories(addnetinterface PRIVATE ${CMAKE_SOURCE_DIR}/include)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/addnetinterface
    DESTINATION C
    RENAME AddNetInterface
)

add_executable(removenetinterface
    netctl/removenetinterface.c
    netctl/netctl_client.c
)
target_compile_options(removenetinterface PRIVATE -Os ${LWIP_WARN})
target_include_directories(removenetinterface PRIVATE ${CMAKE_SOURCE_DIR}/include)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/removenetinterface
    DESTINATION C
    RENAME RemoveNetInterface
)

add_executable(netshutdown
    netctl/netshutdown.c
    netctl/netctl_client.c
)
target_compile_options(netshutdown PRIVATE -Os ${LWIP_WARN})
target_include_directories(netshutdown PRIVATE ${CMAKE_SOURCE_DIR}/include)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/netshutdown
    DESTINATION C
    RENAME NetShutdown
)

# --- Arp: ARP table display and control --------------------------------------
# 4.3BSD arp(8) ported onto the library's SIOC*ARP IoctlSocket requests
# (include/net/if_arp_ioctl.h, shared with sb_arp.c). Roadshow-compatible
# template minus the PUBLISH/PROXY switches (unsupported by the stack).
add_executable(arp
    arp/arp.c
)
target_compile_options(arp PRIVATE -Os ${LWIP_WARN})
target_include_directories(arp PRIVATE ${CMAKE_SOURCE_DIR}/include)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/arp
    DESTINATION C
)

# --- ping / traceroute: 4.4BSD network diagnostics ---------------------------
# Mike Muuss's ping and Van Jacobson's traceroute (4.4BSD-Lite2, via Olaf
# Barthel's Roadshow port from the AmigaOS 3.2 NDK; Amiga-side changes are
# public domain). Roadshow-compatible templates and output. traceroute sends
# through the raw-socket IP_HDRINCL path (sb_sockopt.c). The $VER cookie
# carries the component release version, stamped here like the library's.
set(TOOL_VERSION "${lwip-amiga_VERSION_MAJOR}.${lwip-amiga_VERSION_MINOR}")

add_executable(ping
    ping/ping.c
)
target_compile_options(ping PRIVATE -Os ${LWIP_WARN})
target_compile_definitions(ping PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/ping
    DESTINATION C
)

add_executable(traceroute
    traceroute/traceroute.c
)
target_compile_options(traceroute PRIVATE -Os ${LWIP_WARN})
target_compile_definitions(traceroute PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/traceroute
    DESTINATION C
)

# --- GetNetStatus: scriptable network readiness check -------------------------
# Roadshow-compatible CHECK conditions over one SBTC_SYSTEM_STATUS query;
# unsatisfied selected conditions exit RETURN_WARN for "IF WARN" boot scripts.
add_executable(getnetstatus
    getnetstatus/getnetstatus.c
)
target_compile_options(getnetstatus PRIVATE -Os ${LWIP_WARN})
target_compile_definitions(getnetstatus PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/getnetstatus
    DESTINATION C
    RENAME GetNetStatus
)

# --- ShowNetStatus: route/ifconfig/netstat-style diagnostics ------------------
# Roadshow-compatible sections over the query LVOs (interface list/detail,
# DNS, GetRouteInfo routes, SIOCGARPT ARP cache, GetNetworkStatistics protocol
# stats and socket tables). Needs include/ for net/if_arp_ioctl.h.
add_executable(shownetstatus
    shownetstatus/shownetstatus.c
)
target_compile_options(shownetstatus PRIVATE -Os ${LWIP_WARN})
target_include_directories(shownetstatus PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(shownetstatus PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/shownetstatus
    DESTINATION C
    RENAME ShowNetStatus
)

# --- NetLogViewer: log capture commodity --------------------------------------
add_executable(netlogviewer
    netlogviewer/netlogviewer.c
    netlogviewer/nlv_args.c
    netlogviewer/nlv_window.c
)
target_compile_options(netlogviewer PRIVATE -Os ${LWIP_WARN})
target_compile_definitions(netlogviewer PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
target_link_libraries(netlogviewer PRIVATE amiga)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/netlogviewer
    DESTINATION C
    RENAME NetLogViewer
)
# Workbench icon (committed static asset; see dist/icons/README.md): carries
# the CX_POPKEY/CX_PRIORITY/CX_POPUP tooltypes and DONOTWAIT.
install(
    FILES ${CMAKE_SOURCE_DIR}/dist/NetLogViewer.info
    DESTINATION C
)

# --- NetSpeed: throughput monitor window ---------------------------------------
add_executable(netspeed
    netspeed/netspeed.c
    netspeed/nsp_graph.c
    netspeed/nsp_menu.c
    netspeed/nsp_prefs.c
    netspeed/nsp_sample.c
    netspeed/nsp_window.c
)
target_compile_options(netspeed PRIVATE -Os ${LWIP_WARN})
target_compile_definitions(netspeed PRIVATE
    TOOL_VERSION="${TOOL_VERSION}"
    TOOL_DATE="${CURRENT_DATE}"
)
# Emu68Common::common for prefs_split() (the ENV: file reader), as emu68check
# does for a hosted tool. It is linked before libnix and NetSpeed calls memcpy
# itself, so the tool's (and libnix's) memcpy is emu68-common's movem asm
# (68020+, any alignment, no Exec call). The toolchain links with
# --allow-multiple-definition, so should libnix's copy ever be pulled in too,
# the first — this one — silently wins.
target_link_libraries(netspeed PRIVATE amiga Emu68Common::common)
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/netspeed
    DESTINATION C
    RENAME NetSpeed
)
# Workbench icon (committed static asset; see dist/icons/README.md), also the
# window's AppIcon while iconified. No tooltypes: NetSpeed takes no arguments.
install(
    FILES ${CMAKE_SOURCE_DIR}/dist/NetSpeed.info
    DESTINATION C
)

# Sample interface config. Staged under Storage/NetInterfaces (the inactive
# drawer, AmigaOS-style) so a dev-loop upload can never feed the
# DEVS:NetInterfaces boot wildcard a stray file; the Installer copies it to
# DEVS:NetInterfaces/genet only when absent.
install(
    FILES ${CMAKE_SOURCE_DIR}/prefs/NetInterfaces/genet
    DESTINATION Storage/NetInterfaces
)

# The shippable library.
install(
    PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/bsdsocket.library
    DESTINATION LIBS
)

# Config template. Staged under the .default name so the dev-loop upload and
# a manual unpack can never clobber a user's live ENVARC:netstack.prefs; the
# Installer materializes the real name only when absent.
install(
    FILES ${CMAKE_SOURCE_DIR}/prefs/netstack.prefs
    DESTINATION ENVARC
    RENAME netstack.prefs.default
)
