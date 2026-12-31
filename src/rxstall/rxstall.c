/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * rxstall — do programs that stop reading take the network from the others?
 *
 * Received data that a program does not read stays in the stack. Enough of it
 * must not keep the machine from receiving anything else, and must not fill
 * its memory. This program is the one that stops reading: it opens connections
 * to scripts/tcp-bench-peer.py on a PC, which sends as fast as it may, reads a
 * little from each and stops. Then it checks that
 *
 *   - other connections still work: small exchanges, and a download
 *   - each stalled connection goes on where it stopped, with every byte right
 *   - closing them gives the memory back
 *
 *   rxstall <host address> <connections> <KB to read first> [seconds to wait]
 *
 * With the last argument it waits before it reads on, and accepts that the
 * connections have ended by then: time to remove the interface and add it
 * again, for a test that the unread data survives that.
 *
 * Prints one "ok" or "FAIL" line per test. Returns 0 if all passed, 5 if one
 * failed, 20 if the tests could not run.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <libraries/bsdsocket.h>

#include <sys/socket.h>
#include <sys/filio.h> /* FIONREAD */
#include <sys/time.h>
#include <netinet/in.h>

#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/socket.h>

struct Library *SocketBase;

/* tcp-bench-peer.py */
#define SOURCE_PORT 5002          /* sends without end once it gets a byte */
#define EXCHANGE_PORT 5003        /* answers a request with as many bytes as it asks for */
#define PATTERN_WORDS 65521UL     /* the source counts 32-bit words, starting over here */

#define MAX_CONNECTIONS 200
#define SPARE_DESCRIPTORS 8
#define TIMEOUT_SECS 5            /* a receive that takes longer has failed */

#define SETTLE_TICKS (3 * TICKS_PER_SECOND)   /* for the peer to fill the windows */
#define EXCHANGES 50
#define DOWNLOAD_TICKS (5 * TICKS_PER_SECOND)
#define DOWNLOAD_MIN (1024UL * 1024)          /* bytes that prove a working download */
#define RESUME_BYTES (2UL * 1024 * 1024)      /* read from each stalled connection */
#define MEMORY_SLACK (1024UL * 1024)          /* what other programs may take meanwhile */

struct connection
{
    LONG sock;
    ULONG offset; /* bytes read so far */
};

static struct connection stalled[MAX_CONNECTIONS];
static ULONG buffer[16384]; /* 64 KB */
static struct sockaddr_in peer;
static ULONG failures;

static void report(BOOL ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

static ULONG ticks_now(void)
{
    struct DateStamp d;
    DateStamp(&d);
    return (ULONG)(d.ds_Days * 24 * 60 + d.ds_Minute) * 60 * TICKS_PER_SECOND + (ULONG)d.ds_Tick;
}

/* A connection to @port of the peer, or -1. */
static LONG open_connection(UWORD port)
{
    struct timeval timeout = {.tv_sec = TIMEOUT_SECS};
    LONG sock = socket(AF_INET, SOCK_STREAM, 0);

    if (sock < 0)
        return -1;
    peer.sin_port = htons(port);
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        connect(sock, (struct sockaddr *)&peer, sizeof(peer)) != 0)
    {
        CloseSocket(sock);
        return -1;
    }
    return sock;
}

static BOOL open_source(struct connection *c)
{
    c->offset = 0;
    c->sock = open_connection(SOURCE_PORT);
    if (c->sock < 0)
        return FALSE;
    return send(c->sock, "G", 1, 0) == 1;
}

/* Is what recv() put into the buffer the peer's pattern at the connection's
 * offset? */
static BOOL pattern_ok(const struct connection *c, ULONG len)
{
    const UBYTE *data = (const UBYTE *)buffer;

    for (ULONG i = 0; i < len; i++)
    {
        ULONG pos = c->offset + i;
        ULONG word = (pos / 4) % PATTERN_WORDS;
        if (data[i] != (UBYTE)(word >> (24 - 8 * (pos % 4))))
            return FALSE;
    }
    return TRUE;
}

/* Read @bytes from @c and check them. FALSE on a wrong byte or an error. */
static BOOL read_checked(struct connection *c, ULONG bytes)
{
    while (bytes > 0)
    {
        LONG n = recv(c->sock, buffer, (LONG)(bytes < sizeof(buffer) ? bytes : sizeof(buffer)), 0);
        if (n <= 0 || !pattern_ok(c, (ULONG)n))
            return FALSE;
        c->offset += (ULONG)n;
        bytes -= (ULONG)n;
    }
    return TRUE;
}

/* One-byte exchanges on a new connection; prints the slowest. */
static BOOL exchanges_work(void)
{
    static const ULONG request[2] = {1, sizeof(request)}; /* answer and request length */
    LONG sock = open_connection(EXCHANGE_PORT);
    ULONG slowest = 0, done;

    if (sock < 0)
        return FALSE;
    for (done = 0; done < EXCHANGES; done++)
    {
        ULONG start = ticks_now();
        if (send(sock, (APTR)request, sizeof(request), 0) != (LONG)sizeof(request) ||
            recv(sock, buffer, 1, 0) != 1)
            break;
        ULONG took = ticks_now() - start;
        if (took > slowest)
            slowest = took;
    }
    CloseSocket(sock);
    printf("     %lu of %lu exchanges, the slowest took %lu ms\n", done, (ULONG)EXCHANGES,
           slowest * 1000 / TICKS_PER_SECOND);
    return done == EXCHANGES;
}

/* Read from a new connection for a while; prints the rate. */
static BOOL download_works(void)
{
    struct connection c;
    BOOL ok = open_source(&c);
    ULONG start = ticks_now(), took = 0;

    while (ok && took < DOWNLOAD_TICKS)
    {
        LONG n = recv(c.sock, buffer, sizeof(buffer), 0);
        ok = n > 0;
        if (ok)
            c.offset += (ULONG)n;
        took = ticks_now() - start;
    }
    if (c.sock >= 0)
        CloseSocket(c.sock);
    if (took != 0)
        printf("     download: %lu Mbit/s\n",
               c.offset / 1000 * 8 / 1000 * TICKS_PER_SECOND / took);
    return ok && c.offset >= DOWNLOAD_MIN;
}

static void print_unread(LONG count, ULONG memory_before)
{
    ULONG least = ~0UL, most = 0, sum = 0;
    ULONG memory_now = AvailMem(MEMF_FAST);

    for (LONG i = 0; i < count; i++)
    {
        LONG unread = 0;
        IoctlSocket(stalled[i].sock, FIONREAD, (APTR)&unread);
        sum += (ULONG)unread;
        if ((ULONG)unread < least)
            least = (ULONG)unread;
        if ((ULONG)unread > most)
            most = (ULONG)unread;
    }
    printf("     unread: %lu to %lu KB per connection, %lu KB in all; "
           "%ld KB of Fast RAM taken\n",
           least / 1024, most / 1024, sum / 1024, ((LONG)(memory_before - memory_now)) / 1024);
}

static BOOL open_stalled(LONG count, ULONG read_first)
{
    for (LONG i = 0; i < count; i++)
        stalled[i].sock = -1;
    for (LONG i = 0; i < count; i++)
        if (!open_source(&stalled[i]))
        {
            printf("only %ld of %ld connections opened\n", i, count);
            return FALSE;
        }
    BOOL ok = TRUE;
    for (LONG i = 0; i < count && ok; i++)
        ok = read_checked(&stalled[i], read_first);
    report(ok, "read the first part of every connection");
    return TRUE;
}

static void close_stalled(LONG count)
{
    for (LONG i = 0; i < count; i++)
        if (stalled[i].sock >= 0)
            CloseSocket(stalled[i].sock);
}

/* Read what is left of connections that may have ended meanwhile. */
static void read_leftovers(LONG count)
{
    ULONG sum = 0;

    for (LONG i = 0; i < count; i++)
    {
        LONG unread = 0, n;
        IoctlSocket(stalled[i].sock, FIONREAD, (APTR)&unread);
        while (unread > 0 && (n = recv(stalled[i].sock, buffer, sizeof(buffer), 0)) > 0)
        {
            sum += (ULONG)n;
            unread -= n;
        }
    }
    printf("     read %lu KB that were left\n", sum / 1024);
}

static void run(LONG count, ULONG read_first, LONG wait_secs)
{
    ULONG memory_before = AvailMem(MEMF_FAST);

    if (!open_stalled(count, read_first))
    {
        failures++;
        close_stalled(count);
        return;
    }

    Delay(SETTLE_TICKS);
    print_unread(count, memory_before);
    report(exchanges_work(), "exchanges while they are stalled");
    report(download_works(), "a download while they are stalled");

    if (wait_secs > 0)
    {
        printf("     waiting %ld s\n", wait_secs);
        fflush(stdout);
        Delay(wait_secs * TICKS_PER_SECOND);
        read_leftovers(count);
    }
    else
    {
        BOOL ok = TRUE;
        for (LONG i = 0; i < count && ok; i++)
            ok = read_checked(&stalled[i], RESUME_BYTES);
        report(ok, "every stalled connection goes on, with the right data");
    }

    close_stalled(count);
    Delay(SETTLE_TICKS);

    ULONG memory_after = AvailMem(MEMF_FAST);
    printf("     Fast RAM: %ld KB less than at the start\n",
           ((LONG)(memory_before - memory_after)) / 1024);
    report(memory_after + MEMORY_SLACK >= memory_before, "the memory came back");
    report(exchanges_work(), "exchanges after closing them");
}

int main(int argc, char **argv)
{
    LONG count = argc > 2 ? atol(argv[2]) : 0;
    ULONG read_first = argc > 3 ? strtoul(argv[3], NULL, 10) * 1024 : 0;
    LONG wait_secs = argc > 4 ? atol(argv[4]) : 0;

    if (argc < 4 || count < 1 || count > MAX_CONNECTIONS)
    {
        printf("usage: rxstall <host address> <connections, 1 to %d> <KB to read first> "
               "[seconds to wait]\n",
               MAX_CONNECTIONS);
        return RETURN_FAIL;
    }

    SocketBase = OpenLibrary((CONST_STRPTR) "bsdsocket.library", 4);
    if (SocketBase == NULL)
    {
        printf("no bsdsocket.library\n");
        return RETURN_FAIL;
    }

    struct TagItem tags[] = {{SBTM_SETVAL(SBTC_DTABLESIZE), (ULONG)(count + SPARE_DESCRIPTORS)},
                             {TAG_DONE, 0}};
    memset(&peer, 0, sizeof(peer));
    peer.sin_len = sizeof(peer);
    peer.sin_family = AF_INET;
    peer.sin_addr.s_addr = inet_addr(argv[1]);

    if (SocketBaseTagList(tags) != 0)
    {
        printf("cannot open %ld sockets\n", count);
        failures++;
    }
    else
    {
        printf("%ld connections, %lu KB read from each\n", count, read_first / 1024);
        run(count, read_first, wait_secs);
    }

    CloseLibrary(SocketBase);
    return failures != 0 ? RETURN_WARN : RETURN_OK;
}
