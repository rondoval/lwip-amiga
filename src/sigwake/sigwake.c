/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * sigwake — does a program that sleeps on a signal hear of all its data?
 *
 * bsdsocket.library wakes a program with an Exec signal when a socket's state
 * changes. The signal can be one that the program chose: SBTC_SIGIOMASK, or
 * SBTC_SIGEVENTMASK with SO_EVENTMASK. The library may leave out a Signal()
 * that would change nothing, and this program tests that it leaves out no
 * other.
 *
 * It starts a second process, the receiver, with a UDP socket on 127.0.0.1,
 * sends datagrams to it and checks that the receiver learns of them. A missed
 * wake shows as a receiver that sleeps on although data is queued. No other
 * machine is needed.
 *
 *   sigio      the receiver sleeps on SBTC_SIGIOMASK
 *   event      it sleeps on SBTC_SIGEVENTMASK and asks GetSocketEvents()
 *   shared     both processes own the socket, and each must be signalled
 *   exception  the receiver takes its SIGIO signal as a task exception
 *              (SetExcept()). A signal that arrives while the exception
 *              handler runs stays pending when the handler returns, and Exec
 *              calls the handler again only at the next Signal(). So the
 *              library has to call Signal() for the next datagram, although
 *              the signal is pending.
 *
 * Prints one "ok" or "FAIL" line per test. Returns 0 if all passed, 5 if one
 * failed, 20 if the tests could not run.
 */

#include <stdio.h>
#include <string.h>

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/tasks.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <libraries/bsdsocket.h>

#include <sys/socket.h>
#include <sys/filio.h>  /* FIONBIO */
#include <netinet/in.h> /* struct sockaddr_in, INADDR_LOOPBACK */

#include <proto/dos.h>
#include <proto/exec.h>
/* Each process needs a library base of its own. The calls in <proto/socket.h>
 * use whatever "SocketBase" is in scope: here always a local variable, and
 * there is no global one. */
#include <proto/socket.h>

#ifndef INADDR_LOOPBACK
#define INADDR_LOOPBACK 0x7f000001UL
#endif

#define TEST_PORT 7790
#define DGRAM_LEN 32

#define ROUNDS 100         /* rounds of the sigio, event and shared tests */
#define BURST_MAX 4        /* datagrams sent back to back in one round, at most */
#define EXCEPT_FOLLOWUPS 4 /* datagrams sent after the one the handler was busy for */

#define TIMEOUT_TICKS (2 * TICKS_PER_SECOND)
#define SETTLE_TICKS 5 /* time for a lower-priority receiver to finish what it is doing */

#define RECEIVER_STACK 16384
#define QUIT_SIGNAL SIGBREAKF_CTRL_F

enum receiver_mode
{
    MODE_SIGIO,         /* sleep on the SIGIO signal */
    MODE_EVENT,         /* sleep on the event signal */
    MODE_EXCEPT_BUSY,   /* exception while the receiver computes */
    MODE_EXCEPT_ASLEEP  /* exception while the receiver sleeps in Wait() */
};

/* What the two processes share. The receiver writes the volatile fields up to
 * "handler_go", which are the main program's. */
struct receiver
{
    enum receiver_mode mode;
    BOOL share;               /* publish a copy of the socket as share_id */
    struct Task *parent;
    ULONG done_mask;          /* tells the parent that the receiver is gone */

    struct Task *volatile task;
    volatile BOOL ready;      /* the socket is bound and the signal armed */
    volatile BOOL failed;     /* the receiver could not start */
    volatile LONG share_id;
    volatile ULONG received;  /* datagrams read */
    volatile ULONG calls;     /* exception handler calls */
    volatile BOOL in_first;   /* the first handler call has started */
    volatile BOOL first_done; /* and is about to return */

    volatile BOOL handler_go; /* the first handler call may return */
    volatile BOOL quit;
};

static struct receiver rx; /* one receiver at a time */
static ULONG failures;

static void loopback_address(struct sockaddr_in *addr)
{
    memset(addr, 0, sizeof(*addr));
    addr->sin_len = sizeof(*addr);
    addr->sin_family = AF_INET;
    addr->sin_port = htons(TEST_PORT);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

/* ------------------------------------------------------------ receiver --- */

/* The task exception code: Exec passes the signals in D0 and tc_ExceptData in
 * A1, and takes the signals to accept as exceptions again from D0. */
static ULONG __attribute__((noinline)) on_exception(ULONG signals asm("d0"),
                                                    struct receiver *r asm("a1"))
{
    if (++r->calls != 1)
        return signals;

    r->in_first = TRUE;
    if (r->mode == MODE_EXCEPT_BUSY)
    {
        /* the main program, at a higher priority, sends a datagram meanwhile */
        while (!r->handler_go && !r->quit)
            ;
    }
    else
    {
        /* Called out of Wait(), the handler runs under Forbid(), so nobody
         * can send. Do what the library would do for a datagram. */
        Signal(r->task, signals);
    }
    r->first_done = TRUE;
    return signals;
}

/* Read all that is queued. */
static void drain(struct Library *SocketBase, LONG sock, struct receiver *r)
{
    char buf[DGRAM_LEN];

    while (recv(sock, buf, sizeof(buf), 0) >= 0)
        r->received++;
}

/* Take @mask as an exception until the main program says quit. */
static void run_exceptions(struct receiver *r, ULONG mask)
{
    struct Task *me = r->task;
    APTR old_data = me->tc_ExceptData;
    APTR old_code = me->tc_ExceptCode;

    me->tc_ExceptData = r;
    me->tc_ExceptCode = (APTR)on_exception;
    SetExcept(mask, mask);
    r->ready = TRUE;

    if (r->mode == MODE_EXCEPT_BUSY)
        while (!r->quit)
            ;
    else
        Wait(QUIT_SIGNAL);

    SetExcept(0, mask);
    me->tc_ExceptData = old_data;
    me->tc_ExceptCode = old_code;
}

/* Sleep on @mask, reading what is there after each wake, until quit. */
static void run_signals(struct Library *SocketBase, LONG sock, struct receiver *r, ULONG mask)
{
    r->ready = TRUE;
    while (!r->quit)
    {
        ULONG events;

        Wait(mask | QUIT_SIGNAL);
        if (r->mode == MODE_SIGIO)
            drain(SocketBase, sock, r);
        else
            while (GetSocketEvents(&events) >= 0)
                if (events & FD_READ)
                    drain(SocketBase, sock, r);
    }
}

/* Bind the socket, arm the signal, run the mode. FALSE if it could not start. */
static BOOL receive(struct Library *SocketBase, struct receiver *r, ULONG mask)
{
    struct sockaddr_in addr;
    LONG on = 1;
    LONG events = FD_READ;
    BOOL event_mode = r->mode == MODE_EVENT;
    struct TagItem tags[] = {
        {event_mode ? SBTM_SETVAL(SBTC_SIGEVENTMASK) : SBTM_SETVAL(SBTC_SIGIOMASK), mask},
        {TAG_DONE, 0}};
    LONG sock = socket(AF_INET, SOCK_DGRAM, 0);

    if (sock < 0)
        return FALSE;

    loopback_address(&addr);
    BOOL ok = bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
              IoctlSocket(sock, FIONBIO, (APTR)&on) == 0 &&
              SocketBaseTagList(tags) == 0;
    if (ok && event_mode)
        ok = setsockopt(sock, SOL_SOCKET, SO_EVENTMASK, &events, sizeof(events)) == 0;
    if (ok && r->share)
    {
        r->share_id = ReleaseCopyOfSocket(sock, UNIQUE_ID);
        ok = r->share_id != -1;
    }

    if (ok)
    {
        /* the library signals once when SBTC_SIGIOMASK is set: start clean */
        SetSignal(0, mask);
        if (r->mode == MODE_SIGIO || event_mode)
            run_signals(SocketBase, sock, r, mask);
        else
            run_exceptions(r, mask);
    }
    CloseSocket(sock);
    return ok;
}

static void receiver_process(void)
{
    struct receiver *r = &rx;
    BYTE bit = AllocSignal(-1);
    struct Library *SocketBase = OpenLibrary((CONST_STRPTR) "bsdsocket.library", 4);

    r->task = FindTask(NULL);
    if (bit < 0 || SocketBase == NULL || !receive(SocketBase, r, 1UL << bit))
        r->failed = TRUE;

    if (SocketBase != NULL)
        CloseLibrary(SocketBase);
    if (bit >= 0)
        FreeSignal(bit);

    /* the parent may leave and unload this code once it has the signal: the
     * Forbid() holds it off until this process has ended */
    Forbid();
    Signal(r->parent, r->done_mask);
}

/* -------------------------------------------------------- main program --- */

static void report(BOOL ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

/* Wait until *counter is at least @want. FALSE after TIMEOUT_TICKS. */
static BOOL reaches(volatile ULONG *counter, ULONG want)
{
    for (LONG t = 0; *counter < want; t++)
    {
        if (t >= TIMEOUT_TICKS)
            return FALSE;
        Delay(1);
    }
    return TRUE;
}

/* The same for a flag that must become TRUE. */
static BOOL becomes_true(volatile BOOL *flag)
{
    for (LONG t = 0; !*flag; t++)
    {
        if (t >= TIMEOUT_TICKS)
            return FALSE;
        Delay(1);
    }
    return TRUE;
}

static void stop_receiver(void)
{
    rx.quit = TRUE;
    Signal(rx.task, QUIT_SIGNAL);
    Wait(rx.done_mask);
}

/* Start the receiver at the main program's priority plus @above. */
static BOOL start_receiver(enum receiver_mode mode, BOOL share, LONG above, ULONG done_mask)
{
    struct TagItem tags[] = {{NP_Entry, (ULONG)receiver_process},
                             {NP_Name, (ULONG) "sigwake receiver"},
                             {NP_StackSize, RECEIVER_STACK},
                             {NP_Priority, (ULONG)(FindTask(NULL)->tc_Node.ln_Pri + above)},
                             {TAG_DONE, 0}};

    memset(&rx, 0, sizeof(rx));
    rx.mode = mode;
    rx.share = share;
    rx.parent = FindTask(NULL);
    rx.done_mask = done_mask;
    SetSignal(0, done_mask);

    if (CreateNewProc(tags) == NULL)
        return FALSE;
    while (!rx.ready && !rx.failed)
        Delay(1);
    if (rx.failed)
    {
        Wait(done_mask);
        return FALSE;
    }
    return TRUE;
}

static BOOL send_one(struct Library *SocketBase, LONG sock)
{
    static char payload[DGRAM_LEN];
    struct sockaddr_in addr;

    loopback_address(&addr);
    return sendto(sock, payload, sizeof(payload), 0, (struct sockaddr *)&addr,
                  sizeof(addr)) == (LONG)sizeof(payload);
}

/* Bursts of datagrams; after each the receiver must have read all of them. */
static void test_signals(struct Library *SocketBase, LONG sock, ULONG done_mask,
                         enum receiver_mode mode, LONG above, const char *what)
{
    ULONG sent = 0;
    BOOL ok = start_receiver(mode, FALSE, above, done_mask);

    if (!ok)
    {
        report(FALSE, what);
        printf("     the receiver did not start\n");
        return;
    }
    for (ULONG round = 0; ok && round < ROUNDS; round++)
    {
        ULONG burst = 1 + round % BURST_MAX;

        for (ULONG i = 0; ok && i < burst; i++)
        {
            ok = send_one(SocketBase, sock);
            sent += ok;
        }
        ok = ok && reaches(&rx.received, sent);
    }
    report(ok, what);
    if (!ok)
        printf("     sent %lu, read %lu\n", sent, rx.received);
    stop_receiver();
}

/* One datagram at a time on a socket that both processes own. */
static void test_shared(struct Library *SocketBase, LONG sock, ULONG done_mask, ULONG io_mask)
{
    static const char what[] = "shared: each owner of a shared socket is signalled";
    struct TagItem arm[] = {{SBTM_SETVAL(SBTC_SIGIOMASK), io_mask}, {TAG_DONE, 0}};
    struct TagItem disarm[] = {{SBTM_SETVAL(SBTC_SIGIOMASK), 0}, {TAG_DONE, 0}};
    ULONG sent = 0;
    ULONG own_wakes = 0;

    if (!start_receiver(MODE_SIGIO, TRUE, -1, done_mask))
    {
        report(FALSE, what);
        printf("     the receiver did not start\n");
        return;
    }

    LONG copy = ObtainSocket(rx.share_id, AF_INET, SOCK_DGRAM, 0);
    BOOL ok = copy >= 0 && SocketBaseTagList(arm) == 0;
    while (ok && sent < ROUNDS)
    {
        SetSignal(0, io_mask);
        ok = send_one(SocketBase, sock);
        if (!ok)
            break;
        sent++;
        if (SetSignal(0, io_mask) & io_mask)
            own_wakes++;
        ok = own_wakes == sent && reaches(&rx.received, sent);
    }
    SocketBaseTagList(disarm);
    report(ok, what);
    if (!ok)
        printf("     sent %lu, this owner signalled %lu times, the other read %lu\n",
               sent, own_wakes, rx.received);
    if (copy >= 0)
        CloseSocket(copy);
    stop_receiver();
}

static void test_exception(struct Library *SocketBase, LONG sock, ULONG done_mask,
                           enum receiver_mode mode, const char *what)
{
    ULONG followups = 0;

    if (!start_receiver(mode, FALSE, -1, done_mask))
    {
        report(FALSE, what);
        printf("     the receiver did not start\n");
        return;
    }

    /* the first datagram's exception, and a second signal while it runs */
    BOOL ok = send_one(SocketBase, sock) && becomes_true(&rx.in_first);
    if (ok && mode == MODE_EXCEPT_BUSY)
        ok = send_one(SocketBase, sock);
    rx.handler_go = TRUE;
    ok = ok && becomes_true(&rx.first_done);
    Delay(SETTLE_TICKS);

    /* 1: the second signal is pending and only another Signal() delivers it */
    ULONG after_first = rx.calls;
    while (ok && followups < EXCEPT_FOLLOWUPS)
    {
        ULONG before = rx.calls;

        ok = send_one(SocketBase, sock) && reaches(&rx.calls, before + 1);
        followups += ok;
    }
    report(ok, what);
    printf("     handler calls before the next datagram: %lu; datagrams after it that reached the handler: %lu of %u\n",
           after_first, followups, EXCEPT_FOLLOWUPS);
    stop_receiver();
}

int main(void)
{
    int rc = RETURN_FAIL;
    LONG sock = -1;
    BYTE done_bit = AllocSignal(-1);
    BYTE io_bit = AllocSignal(-1);
    struct Library *SocketBase = OpenLibrary((CONST_STRPTR) "bsdsocket.library", 4);

    if (SocketBase != NULL)
        sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (done_bit < 0 || io_bit < 0 || sock < 0)
    {
        printf("sigwake: no signals, no bsdsocket.library or no socket\n");
    }
    else
    {
        ULONG done_mask = 1UL << done_bit;

        printf("sigwake: %s\n", (const char *)SocketBase->lib_IdString);
        test_signals(SocketBase, sock, done_mask, MODE_SIGIO, -1,
                     "sigio: a receiver of lower priority reads every datagram");
        test_signals(SocketBase, sock, done_mask, MODE_SIGIO, 1,
                     "sigio: a receiver of higher priority reads every datagram");
        test_signals(SocketBase, sock, done_mask, MODE_EVENT, -1,
                     "event: a receiver of lower priority reads every datagram");
        test_signals(SocketBase, sock, done_mask, MODE_EVENT, 1,
                     "event: a receiver of higher priority reads every datagram");
        test_shared(SocketBase, sock, done_mask, 1UL << io_bit);
        test_exception(SocketBase, sock, done_mask, MODE_EXCEPT_BUSY,
                       "exception: delivered again after a signal during the handler, receiver computing");
        test_exception(SocketBase, sock, done_mask, MODE_EXCEPT_ASLEEP,
                       "exception: delivered again after a signal during the handler, receiver in Wait()");
        printf("%s: %lu failed\n", failures == 0 ? "PASS" : "FAILED", failures);
        rc = failures == 0 ? RETURN_OK : RETURN_WARN;
    }

    if (sock >= 0)
        CloseSocket(sock);
    if (SocketBase != NULL)
        CloseLibrary(SocketBase);
    if (io_bit >= 0)
        FreeSignal(io_bit);
    if (done_bit >= 0)
        FreeSignal(done_bit);
    return rc;
}
