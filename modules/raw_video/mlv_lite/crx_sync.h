#ifndef _crx_sync_h_
#define _crx_sync_h_

/** Which full-size buffer gets the next sensor frame, and which one is complete?
 *
 * ML's vsync on the R8 is a software timer. It has the right rate, but any phase
 * relative to the sensor, and a redirection written at a bad moment is overwritten
 * by Canon, who programs the RAW DMA again for every frame. So this one runs in the
 * interrupt at the end of each RAW frame, and hands Canon the buffer to program.
 *
 * Canon reads that address once per frame. It is not known whether this happens
 * before or after the end of the previous frame, so the address given now is used
 * either for the next frame or for the one after it. Nothing here depends on it:
 * a mark in every buffer tells which one was written, and the last two targets
 * are never given to the encoder or chosen again.
 *
 * With two buffers the second case leaves no free one: then the buffer in work is
 * chosen, and its frame counts as torn if it is still in work when the DMA gets there.
 *
 * With four buffers a complete frame can wait while the encoder is busy, so that one slow
 * frame does not cost the next one. crx_sync_release() then returns the waiting frame.
 *
 * No camera calls in here.
 */

#include <stdint.h>

#define CRX_SYNC_MARK   0x5AC35AC3
#define CRX_SYNC_MAX    4

struct crx_sync
{
    int n;                                  /* buffers: 2 to 4 */
    volatile uint32_t *mark[CRX_SYNC_MAX];  /* a word that every frame overwrites */
    int armed[CRX_SYNC_MAX];
    int target;                             /* the last choice */
    volatile int busy;                      /* buffer in work, -1 = none */
    volatile int torn;                      /* ... and the DMA got there too early */
    volatile uint32_t seq;                  /* RAW frames since the start */
    volatile uint32_t busy_seq;             /* seq of the frame in work */
    volatile int waiting;                   /* complete, the next one to work on, -1 = none */
    uint32_t waiting_seq;
    volatile uint32_t done_us[CRX_SYNC_MAX];    /* DIGIC timer when the frame in work or waiting was complete */
    int waited;                             /* frames saved that way */
    int now, next;                          /* the address was used for the next frame / one later */
    int dropped;                            /* complete, but the previous one was in work */
    int missed;                             /* no buffer was written */
};

/* target: the buffer that Canon uses now */
static inline void crx_sync_init(struct crx_sync *s, int n, int target)
{
    s->n = n;
    s->target = target;
    s->busy = s->waiting = -1;
    s->waited = 0;
    s->torn = 0;
    s->seq = s->busy_seq = 0;
    s->now = s->next = s->dropped = s->missed = 0;
    for (int i = 0; i < CRX_SYNC_MAX; i++) s->armed[i] = 0;
}

/* From the interrupt at the end of a RAW frame. Sets s->target, the buffer to program next.
 * Returns the buffer that is complete and now in work (until s->busy = -1), or -1. */
static inline int crx_sync_frame_done(struct crx_sync *s, int accept, uint32_t now_us)
{
    int last = s->target;
    int done = -1;

    s->seq++;
    for (int i = 0; i < s->n; i++)
    {
        if (s->armed[i] && *s->mark[i] != CRX_SYNC_MARK)
        {
            s->armed[i] = 0;
            if (done < 0 || done == last) done = i;
        }
    }

    int done_now = done == last;
    if (done < 0) s->missed++;
    else if (done_now) s->now++;
    else s->next++;

    /* the DMA may start with this one from here on */
    if (!done_now && s->busy == last) s->torn = 1;

    if (done >= 0 && accept && s->busy < 0)
    {
        s->torn = 0;
        s->busy_seq = s->seq;
        s->busy = done;
        s->done_us[done] = now_us;
    }
    else if (done >= 0 && accept && s->waiting < 0 && s->n > 3)
    {
        s->waiting_seq = s->seq;
        s->waiting = done;
        s->done_us[done] = now_us;
        s->waited++;
        done = -1;
    }
    else
    {
        if (done >= 0 && accept) s->dropped++;
        done = -1;
    }

    int target = -1;
    for (int i = 0; i < s->n; i++)
    {
        if (i != last && i != s->waiting && (target < 0 || target == s->busy)) target = i;
    }
    if (target == s->busy && done_now)
    {
        target = last;      /* two buffers, address used at once: write over the dropped frame */
    }
    s->target = target;
    s->armed[target] = 1;
    *s->mark[target] = CRX_SYNC_MARK;
    return done;
}

/* Call with interrupts disabled so it does not race with crx_sync_frame_done(). */
static inline int crx_sync_release(struct crx_sync *s)
{
    s->busy = -1;
    if (s->waiting < 0) return -1;
    s->busy = s->waiting;
    s->busy_seq = s->waiting_seq;
    s->waiting = -1;
    s->torn = 0;
    return s->busy;
}

#endif /* _crx_sync_h_ */
