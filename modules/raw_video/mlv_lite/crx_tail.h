#ifndef _crx_tail_h_
#define _crx_tail_h_

/** Has the sensor finished writing the frame we are about to compress?
 *
 * At LiveView vsync the DMA is still writing the lower part of the previous frame
 * (on the R8 it is near row 2000-2250 of 3496). An encoder started at vsync can
 * overtake it and then reads what the buffer held before: with two buffers, the
 * bottom of the picture two frames ago.
 *
 * So the last word of the crop window is marked while the buffer belongs to
 * compress_task, and the next frame in this buffer is compressed only after the
 * mark has been overwritten.
 *
 * A mark proves something only if exactly one capture was sent to the buffer since
 * it was set. After a dropped or skipped frame the same buffer is written twice, and
 * the first of the two already removes the mark. Those frames wait for a fixed time
 * instead ("unmarked"): the longest wait seen in this clip plus a margin.
 *
 * No camera calls in here, see tools/host_tests/test_crx_tail.c. The includer defines
 *   CRX_TAIL_NOW()    microseconds, may wrap at 32 bits
 *   CRX_TAIL_PAUSE()  a short delay between two looks at the mark
 */

#include <stdint.h>

#define CRX_TAIL_MARK       0x5AC35AC3
#define CRX_TAIL_MAX_US     15000       /* after vsync; then the frame is given up */
#define CRX_TAIL_MARGIN_US  3000
#define CRX_TAIL_SETTLE_US  30000       /* nothing more is written this long after vsync */

struct crx_tail
{
    volatile int writes[2];     /* captures sent to each buffer since it was marked */
    volatile uint32_t vsync_us; /* vsync that ended the frame in work */
    int frames;                 /* frames checked with a mark */
    int waited;                 /* ... that were not complete at the first look */
    int unmarked;               /* fixed wait, no valid mark */
    int timeouts;
    int timeouts_in_row;
    int max_us;                 /* vsync -> complete */
    int64_t sum_us;
};

/* start of a clip: no buffer has a valid mark */
static inline void crx_tail_reset(struct crx_tail *t)
{
    *t = (struct crx_tail) { .writes = { 2, 2 } };
}

/* Only while no capture can be on its way to this buffer. The counter goes first:
 * a vsync in between then makes the mark invalid, not wrongly valid. */
static inline void crx_tail_arm(struct crx_tail *t, int i, volatile uint32_t *mark)
{
    t->writes[i] = 0;
    *mark = CRX_TAIL_MARK;
}

/* from vsync: the next capture goes to buffer i */
static inline void crx_tail_capture(struct crx_tail *t, int i)
{
    t->writes[i]++;
}

/* Returns 1 when the frame is complete, 0 if the mark is still there at the limit. */
static inline int crx_tail_wait(struct crx_tail *t, int i, volatile uint32_t *mark)
{
    int marked = t->writes[i] == 1;
    int limit = CRX_TAIL_MAX_US;
    int looks = 0;

    if (!marked && t->max_us && t->max_us + CRX_TAIL_MARGIN_US < limit)
    {
        limit = t->max_us + CRX_TAIL_MARGIN_US;
    }

    while (1)
    {
        /* time first: the mark is always looked at once after the limit */
        uint32_t us = CRX_TAIL_NOW() - t->vsync_us;

        if (marked && *mark != CRX_TAIL_MARK)
        {
            t->frames++;
            t->waited += looks > 0;
            t->sum_us += us;
            if ((int) us > t->max_us) t->max_us = us;
            t->timeouts_in_row = 0;
            return 1;
        }

        if (us >= (uint32_t) limit)
        {
            break;
        }
        looks++;
        CRX_TAIL_PAUSE();
    }

    /* a fixed wait cannot be trusted right after a frame that took too long */
    if (marked || t->timeouts_in_row)
    {
        /* The frame is lost. But if its end is only late, it would remove the mark that is
         * set for the next frame: stay until it has arrived, or will not come at all. */
        while (!(marked && *mark != CRX_TAIL_MARK) &&
               CRX_TAIL_NOW() - t->vsync_us < CRX_TAIL_SETTLE_US)
        {
            CRX_TAIL_PAUSE();
        }
        t->timeouts++;
        t->timeouts_in_row++;
        return 0;
    }
    t->unmarked++;
    return 1;
}

#endif /* _crx_tail_h_ */
