/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * bsdsocket.library — resident structure and library lifecycle.
 *
 * Per-opener child bases: LibOpen copies the root base (jump table
 * included) and initializes the opener's private state — errno, fd table,
 * wait signal, WaitSelect timer. The opening task owns the copy; the
 * root only counts. The first open (under root->openLock) starts the
 * stack: netstack init, the timer task, and the netdev interface
 * bring-up with DHCP.
 */

#include "sb_base.h"

#include <exec/resident.h>

#include <minlist.h>

#include <debug.h>

#include "netstack.h"
#include <memory.h> /* memcpy (emu68-common: no Exec call) */

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void);
LONG __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
    return -1;
}

extern const UBYTE endOfCode;
static const char libraryName[] = LIBRARY_NAME;
static const char libraryIdString[] = LIBRARY_IDSTRING;
static const APTR initTable[4];

const struct Resident bsdsocketResident __attribute__((used, section(".text.modhdr"))) = {
    RTC_MATCHWORD,
    (struct Resident *)&bsdsocketResident,
    (APTR)&endOfCode,
    RTF_AUTOINIT,
    LIBRARY_VERSION,
    NT_LIBRARY,
    0,
    (APTR)&libraryName,
    (APTR)&libraryIdString,
    (APTR)initTable,
};

ULONG LibExpunge(struct SocketBase *base asm("a6"))
{
    Kprintf("[bsdsocket] %s: base 0x%08lx\n", __func__, (ULONG)base);
    struct SocketBase *root = SB_ROOT(base);

    if (root->libNode.lib_OpenCnt > 0)
    {
        root->libNode.lib_Flags |= LIBF_DELEXP;
        return 0;
    }

    /* A running stack is not expungeable. While the stack task exists it may
     * own a netdev ATTACH that handed the driver function pointers into this
     * code (plus its DHCP lease), and every opener expects the stack — at
     * minimum loopback and its parked sockets — to persist. lib_OpenCnt
     * legitimately drops to zero all the time (apps open and close the
     * library around each individual call) and expunging in those windows
     * would tear the network down under them. The sanctioned way down is the
     * control port's shutdown handshake (sb_netctl.c): once it has stopped
     * the stack task, stackTask is NULL and this path runs for real — from
     * the NetShutdown command's RemLibrary. It also runs when the stack
     * never started, or failed to. */
    if (root->stackTask != NULL)
    {
        root->libNode.lib_Flags |= LIBF_DELEXP;
        return 0;
    }

    /* orphaned ReleaseSocket parkings die with the library (the pool frees
     * their memory wholesale; the pcbs die with the stack) */
    sb_stack_stop(root);
    sb_log_exit(root);

    if (root->sockPool != NULL)
    {
        DeletePool(root->sockPool);
        root->sockPool = NULL;
    }
    _NewMinList(&root->releasedSockets);

    ULONG segList = root->segList;

    Forbid();
    Remove((struct Node *)root);
    Permit();

    ULONG size = (ULONG)root->libNode.lib_NegSize + root->libNode.lib_PosSize;
    FreeMem((APTR)((ULONG)root - root->libNode.lib_NegSize), size);

    return segList;
}

/* The library's Exec base: set once from LibInit's a6, read by every exec call
 * in the library and its port layer (EXEC_BASE_NAME), so nothing reads address 4. */
struct ExecBase *SysBase;

static struct Library *LibInit(struct Library *base asm("d0"), ULONG seglist asm("a0"), struct ExecBase *execBase asm("a6"))
{
    struct SocketBase *root = (struct SocketBase *)base;
    SysBase = execBase;

    root->segList = seglist;
    root->libNode.lib_Revision = (UWORD)LIBRARY_REVISION;
    root->root = NULL;
    root->stackTask = NULL;
    root->sockPool = NULL;
    root->openCount = 0;
    root->shuttingDown = FALSE;
    root->nextSockId = 1;
    root->defaultDomain[0] = '\0';
    _NewMinList(&root->releasedSockets);
    _NewMinList(&root->openers);
    InitSemaphore(&root->openLock);
    sb_log_init(root);

    Kprintf("[bsdsocket] initialized\n");
    return base;
}

static void child_cleanup(struct SocketBase *b)
{
    KprintfT("[bsdsocket] %s: base 0x%08lx\n", __func__, (ULONG)b);
    if (b->fd != NULL)
    {
        /* orphaned sockets die with the base */
        for (ULONG i = 0; i < b->fdCount; i++)
        {
            if (b->fd[i] != NULL)
            {
                netstack_lock();
                sb_sock_free(b, b->fd[i]);
                netstack_unlock();
                b->fd[i] = NULL;
            }
        }
        FreeMem(b->fd, b->fdCount * sizeof(struct SbSocket *));
        b->fd = NULL;
    }

    if (b->timerOpen)
    {
        CloseDevice(&b->timerReq->tr_node);
        b->timerOpen = FALSE;
    }
    if (b->timerReq != NULL)
    {
        DeleteIORequest(&b->timerReq->tr_node);
        b->timerReq = NULL;
    }
    if (b->timerPort != NULL)
    {
        DeleteMsgPort(b->timerPort);
        b->timerPort = NULL;
    }
    if (b->sigBit != -1)
    {
        FreeSignal(b->sigBit);
        b->sigBit = -1;
    }
}

struct SocketBase *LibOpen(ULONG version asm("d0"), struct SocketBase *base asm("a6"))
{
    /* exec 3.2 does the version check itself; D0 here is leftover junk */
    Kprintf("[bsdsocket] %s: task %s\n", __func__, (ULONG)FindTask(NULL)->tc_Node.ln_Name);
    struct SocketBase *root = SB_ROOT(base);
    (void)version;

    ObtainSemaphore(&root->openLock);

    /* a NetShutdown is in progress: the stack is going away, no new
     * clients. Once it completes and the library is expunged, a fresh
     * OpenLibrary loads and starts everything anew. */
    if (root->shuttingDown)
    {
        ReleaseSemaphore(&root->openLock);
        return NULL;
    }

    if (root->stackTask == NULL)
    {
        if (root->sockPool == NULL)
            root->sockPool = CreatePool(MEMF_PUBLIC, 16384, 4096);
        if (root->sockPool == NULL || sb_stack_start(root) != 0)
        {
            Kprintf("[bsdsocket] stack startup failed\n");
            ReleaseSemaphore(&root->openLock);
            return NULL;
        }
    }

    /* the child base: a full copy including the jump table */
    ULONG negSize = root->libNode.lib_NegSize;
    ULONG posSize = root->libNode.lib_PosSize;
    UBYTE *mem = AllocMem(negSize + posSize, MEMF_PUBLIC);
    if (mem == NULL)
    {
        ReleaseSemaphore(&root->openLock);
        return NULL;
    }
    memcpy(mem, (UBYTE *)root - negSize, negSize + posSize);
    /* The jump table is code, and this memory may have held other code before:
     * without this the CPU, or Emu68, may still run that. */
    CacheClearE(mem, negSize, CACRF_ClearI | CACRF_ClearD);

    struct SocketBase *b = (struct SocketBase *)(mem + negSize);
    b->root = root;
    b->libNode.lib_OpenCnt = 1;
    b->libNode.lib_Flags &= (UBYTE)~LIBF_DELEXP;

    b->task = FindTask(NULL);
    b->sigBit = AllocSignal(-1);
    b->breakMask = SIGBREAKF_CTRL_C;
    b->sigIoMask = 0;
    b->sigUrgMask = 0;
    b->sigEventMask = 0;
    b->internalErrno = 0;
    b->errnoPtr = &b->internalErrno;
    b->errnoSize = sizeof(LONG);
    b->hErrno = 0;
    b->hErrnoPtr = &b->hErrno;
    b->logStat = 0;
    b->logTagPtr = NULL;
    b->logFacility = SB_LOG_USER;
    b->logMask = SB_LOGMASK_ALL;
    b->timerPort = CreateMsgPort();
    b->timerReq = (struct timerequest *)CreateIORequest(b->timerPort, sizeof(struct timerequest));
    b->timerOpen = FALSE;
    b->dnsDone = FALSE;
    b->fdCount = SB_FD_COUNT;
    b->fd = AllocMem(b->fdCount * sizeof(struct SbSocket *), MEMF_PUBLIC | MEMF_CLEAR);

    if (b->timerReq != NULL &&
        OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ, &b->timerReq->tr_node, 0) == 0)
        b->timerOpen = TRUE;

    if (b->sigBit == -1 || b->fd == NULL || !b->timerOpen)
    {
        child_cleanup(b);
        FreeMem(mem, negSize + posSize);
        ReleaseSemaphore(&root->openLock);
        return NULL;
    }

    root->libNode.lib_OpenCnt++;
    root->libNode.lib_Flags &= (UBYTE)~LIBF_DELEXP;
    root->openCount++;
    AddTail((struct List *)&root->openers, (struct Node *)&b->openNode);

    ReleaseSemaphore(&root->openLock);
    return b;
}

ULONG LibClose(struct SocketBase *base asm("a6"))
{
    Kprintf("[bsdsocket] %s: base 0x%08lx, task %s\n", __func__, (ULONG)base, (ULONG)FindTask(NULL)->tc_Node.ln_Name);
    struct SocketBase *root = SB_ROOT(base);

    if (base->root == NULL)
    {
        /* closing the root directly — nothing sane to do */
        return 0;
    }

    /* a log hook this opener installed and never cleared dies with it */
    sb_log_owner_closed(root, base);
    child_cleanup(base);

    /* Deregister BEFORE the base is freed (it holds the openers link), and
     * only then free the memory. When the last client of a pending
     * NetShutdown closes, wake the stack task so it can finish the job. */
    ObtainSemaphore(&root->openLock);
    Remove((struct Node *)&base->openNode);
    root->libNode.lib_OpenCnt--;
    root->openCount--;
    if (root->shuttingDown && root->openCount == 0 && root->stackTask != NULL)
        Signal(root->stackTask, SIGBREAKF_CTRL_E);
    ReleaseSemaphore(&root->openLock);

    ULONG negSize = base->libNode.lib_NegSize;
    ULONG posSize = base->libNode.lib_PosSize;
    FreeMem((UBYTE *)base - negSize, negSize + posSize);

    if (root->libNode.lib_OpenCnt == 0 && (root->libNode.lib_Flags & LIBF_DELEXP))
        return LibExpunge(root);

    return 0;
}

ULONG LibNull(void)
{
    Kprintf("[bsdsocket] %s called\n", __func__);
    return 0;
}

/* Placeholders for the unimplemented LVOs: -1 for the LONG-returning
 * majority, NULL for the pointer-returning ones (an app checking != NULL
 * must not be handed -1). */
LONG LibStub(void)
{
    Kprintf("[bsdsocket] %s: unimplemented LVO called\n", __func__);
    return -1;
}

APTR LibStubNull(void)
{
    Kprintf("[bsdsocket] %s: unimplemented LVO called\n", __func__);
    return NULL;
}

static const APTR initTable[4] = {
    (APTR)sizeof(struct SocketBase),
    (APTR)bsdsocket_functable,
    NULL,
    (APTR)LibInit};
