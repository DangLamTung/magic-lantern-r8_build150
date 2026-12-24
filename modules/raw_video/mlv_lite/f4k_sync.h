#ifndef _f4k_sync_h_
#define _f4k_sync_h_

/** Buffers of the full-width 4K source, see f4k.h.
 *
 * Canon asks for an address once per frame, one or more frames before the picture is in memory,
 * and may be told "none": then that frame is not written. So a buffer is only given while nobody
 * else uses it, and nothing can be overwritten:
 *
 *   FREE -> SENT  given to Canon, last word marked
 *        -> DONE  the mark is gone, so the picture is complete
 *        -> WORK  one at a time, the oldest first
 *        -> FREE
 *
 * The two users may run on different cores, so there is no lock: Canon's task does every step but
 * the last one, WORK -> FREE, which is ours.
 *
 * No camera calls in here, see tools/host_tests/test_f4k_sync.c.
 */

#include <stdint.h>
#include "f4k.h"

#define F4K_MARK        0x5AC35AC3
#define F4K_LOST_AFTER  6           /* frames; the picture normally takes 3 or less */

enum { F4K_FREE, F4K_SENT, F4K_DONE, F4K_WORK };

struct f4k_sync
{
    int n;
    volatile uint32_t *mark[F4K_MAX_BUFFERS];   /* the last word of the picture */
    volatile int state[F4K_MAX_BUFFERS];
    uint32_t number[F4K_MAX_BUFFERS];           /* of the frame in this buffer */
    volatile uint32_t frames;                   /* asked for by Canon so far */
    volatile int complete;
    int missed;                                 /* never written */
    int no_buffer;                              /* frames without a free buffer */
    int slowest;                                /* frames from the request to the complete picture */
};

/* Canon prepares a frame. give: may it have a buffer? Returns the buffer, or -1. */
static int f4k_sync_next(struct f4k_sync *s, int give)
{
    int next = -1;

    s->frames++;
    for (int i = 0; i < s->n; i++)
    {
        if (s->state[i] == F4K_SENT)
        {
            int age = s->frames - s->number[i];
            if (*s->mark[i] != F4K_MARK)
            {
                s->state[i] = F4K_DONE;
                s->complete++;
                if (age > s->slowest) s->slowest = age;
            }
            else if (age > F4K_LOST_AFTER)
            {
                s->state[i] = F4K_FREE;
                s->missed++;
            }
        }
        if (s->state[i] == F4K_FREE && next < 0) next = i;
    }

    if (!give) return -1;
    if (next < 0)
    {
        s->no_buffer++;
        return -1;
    }
    *s->mark[next] = F4K_MARK;
    s->number[next] = s->frames;
    s->state[next] = F4K_SENT;
    return next;
}

/* The oldest complete picture, or -1 if there is none, or the last one is still in work. */
static int f4k_sync_take(struct f4k_sync *s)
{
    int oldest = -1;
    for (int i = 0; i < s->n; i++)
    {
        if (s->state[i] == F4K_WORK) return -1;
        if (s->state[i] == F4K_DONE && (oldest < 0 || (int32_t)(s->number[i] - s->number[oldest]) < 0)) oldest = i;
    }
    if (oldest >= 0) s->state[oldest] = F4K_WORK;
    return oldest;
}

/* Is Canon still writing? */
static int f4k_sync_pending(const struct f4k_sync *s)
{
    int pending = 0;
    for (int i = 0; i < s->n; i++) pending += s->state[i] == F4K_SENT && *s->mark[i] == F4K_MARK;
    return pending;
}

#endif
