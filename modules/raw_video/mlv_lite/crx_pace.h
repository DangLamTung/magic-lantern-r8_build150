#ifndef _crx_pace_h_
#define _crx_pace_h_

/** How many frame periods does a recorded frame last?
 *
 * With a shutter slower than the frame rate allows, the sensor delivers fewer frames (M30-2247:
 * 12.5 per second at 1/13 s, in a 25p clip). The file has a fixed rate, so without a correction the
 * picture gets shorter than the sound. The writer shows the frame before the gap again instead.
 *
 * Only gaps between frames count, not the time since the start: a small difference between the
 * clocks must not add frames in a long clip. No camera calls in here. */

#include <stdint.h>

#define CRX_PACE_TIMER  0xFFFFF         /* DIGIC timer: 20 bits of microseconds */

struct crx_pace
{
    uint32_t last_us;
    int32_t rest_us;        /* what rounding left over, for gaps that are no multiple of the period */
    int extra;              /* periods so far without a frame of their own */
};

static inline void crx_pace_start(struct crx_pace *p, uint32_t t_us)
{
    p->last_us = t_us;
    p->rest_us = 0;
    p->extra = 0;
}

/* t_us: DIGIC timer when the next frame was complete; without frames for 1 s the clip ends anyway
 * (crx_sync_check), so one turn of it is enough. lost: frames since the last one that the sensor
 * delivered and we did not save; they already have numbers. */
static inline void crx_pace_frame(struct crx_pace *p, uint32_t t_us, int lost, int period_us)
{
    int32_t gap = (int32_t)((t_us - p->last_us) & CRX_PACE_TIMER) - lost * period_us;
    p->last_us = t_us;
    if (gap <= period_us + period_us / 4)
    {
        p->rest_us = 0;
        return;
    }
    gap += p->rest_us;
    int periods = (gap + period_us / 2) / period_us;
    p->rest_us = gap - periods * period_us;
    p->extra += periods - 1;
}

#endif
