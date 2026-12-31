/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copies of received frames, for when the driver runs low on buffers.
 *
 * A received frame normally stays in the driver's buffer until the program
 * has read it (netdev_rx.c). Data that nobody reads therefore keeps buffers
 * from the driver, and a driver without buffers drops every frame, those of
 * other connections and pings included. So when the stack has borrowed as
 * many buffers as it may, further frames are copied into ordinary memory and
 * their buffers go straight back.
 *
 * Copies live in a memory pool of their own:
 *  - Fast RAM only. Chip RAM is small, and the custom chips need it.
 *  - Not in the lwIP heap (netstack_mem.c): while a netdev interface is up,
 *    that is the driver's memory and goes back to the driver when the interface is
 *    removed. A program may read a copy after that.
 *
 * The Amiga does not swap, so memory taken here is memory another program
 * cannot get. The copies may take a share of what is free now, not of what
 * the machine has.
 *
 * Everything here runs under the core lock.
 */

#include "netstack_sys.h"

#include <string.h>

#include <debug.h>

#include "netdev_priv.h"
#include "netstack.h"
#include "netstack_diag.h"

/* The pool takes memory from the system in pieces ("puddles") of this size
 * and gives each back once nothing in it is in use. */
#define RXCOPY_PUDDLE_SIZE (128UL * 1024)
/* a larger frame would get a puddle of its own; none is */
#define RXCOPY_PUDDLE_THRESH (16UL * 1024)

/* The copies may take one part in this many of the free Fast RAM. */
#define RXCOPY_FREE_SHARE 16

/* A copied frame: the custom pbuf with the frame's bytes behind it. */
struct NdRxCopy
{
    struct pbuf_custom nrc_Pc; /* must stay first */
    ULONG nrc_Size;            /* of this allocation */
};

static APTR rxcopy_pool;
static ULONG rxcopy_used;       /* bytes allocated from the pool */
static ULONG rxcopy_limit;      /* the most rxcopy_used may become */
static ULONG rxcopy_limit_tick; /* netstack.ns_Ticks when that was computed */
static BOOL rxcopy_full;        /* the limit was reached and has been logged */

static void rxcopy_pbuf_freed(struct pbuf *p)
{
    struct NdRxCopy *c = (struct NdRxCopy *)p;
    ULONG size = c->nrc_Size;

    rxcopy_used -= size;
    FreePooled(rxcopy_pool, c, size);
}

/* Bring the limit up to date, once per tick at most: AvailMem() is too slow
 * for every frame. */
static void rxcopy_update_limit(void)
{
    if (rxcopy_limit != 0 && rxcopy_limit_tick == netstack.ns_Ticks)
        return;

    /* what the copies hold counts as free, or they would lower their own
     * limit as they grow */
    rxcopy_limit = (AvailMem(MEMF_FAST) + rxcopy_used) / RXCOPY_FREE_SHARE;
    rxcopy_limit_tick = netstack.ns_Ticks;

    if (rxcopy_used < rxcopy_limit / 2)
        rxcopy_full = FALSE;
}

struct pbuf *ndif_rx_copy(const struct NetDevRxDesc *d)
{
    ULONG size = sizeof(struct NdRxCopy) + d->nrd_Len;
    struct NdRxCopy *c = NULL;

    rxcopy_update_limit();

    if (rxcopy_pool == NULL)
        rxcopy_pool = CreatePool(MEMF_PUBLIC | MEMF_FAST, RXCOPY_PUDDLE_SIZE,
                                 RXCOPY_PUDDLE_THRESH);

    if (rxcopy_pool != NULL && rxcopy_used + size <= rxcopy_limit)
        c = AllocPooled(rxcopy_pool, size);

    if (c == NULL)
    {
        /* once per episode, not per frame */
        if (!rxcopy_full)
        {
            rxcopy_full = TRUE;
            netstack_log(NS_LOG_WARNING,
                         "programs leave %lu KB of received data unread, no memory for more: "
                         "dropping frames",
                         rxcopy_used / 1024);
        }
        return NULL;
    }

    c->nrc_Size = size;
    c->nrc_Pc.custom_free_function = rxcopy_pbuf_freed;
    rxcopy_used += size;

    UBYTE *data = (UBYTE *)(c + 1);
    memcpy(data, d->nrd_Data, d->nrd_Len);

    /* PBUF_REF, as the zero-copy pbufs are: lwIP must not reuse the memory
     * for an answer (it does so for a ping), the network chip may not reach it. */
    return pbuf_alloced_custom(PBUF_RAW, (u16_t)d->nrd_Len, PBUF_REF, &c->nrc_Pc, data,
                               (u16_t)d->nrd_Len);
}

BOOL netdevif_rx_memory_low(void)
{
    if (rxcopy_used == 0)
        return FALSE;

    rxcopy_update_limit();
    return rxcopy_used > rxcopy_limit / 2;
}

void netdevif_rxcopy_release(void)
{
    /* A socket that a program released and nobody obtained may still hold
     * copies. The pool then stays, for a stack task started again. */
    if (rxcopy_pool == NULL || rxcopy_used != 0)
        return;

    DeletePool(rxcopy_pool);
    rxcopy_pool = NULL;
}
