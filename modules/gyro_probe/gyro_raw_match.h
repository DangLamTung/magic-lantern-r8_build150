#ifndef _gyro_raw_match_h_
#define _gyro_raw_match_h_

/** Which moment does the first frame of a RAW file belong to?
 *
 * Two lists on the same clock: the start of every sensor readout (SensorDriverState 5,9), and one
 * event of mlv_lite per RAW frame. For the DMA interrupt the event is the end of the readout, so
 * the frame is the one whose readout started last before the event. If that was too short ago for
 * a complete readout, it is the one before.
 *
 * No camera calls in here, see tools/host_tests/test_gyro_raw.c. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct gyro_raw_vd { uint32_t t_us, done_us; };     /* (5,9), and the (5,10) after it or 0 */
struct gyro_raw_ev { uint32_t seq, t_us; };

struct gyro_raw_match
{
    uint32_t vd0_us;            /* start of the readout of the first frame */
    uint32_t period_us;
    uint32_t gap_us;            /* (5,9) -> (5,10), of the first frame */
    uint32_t frames;            /* covered by the log; less than asked for if it was full */
    int delay_min, delay_max;   /* readout start -> event */
};

#define GYRO_RAW_JITTER_US  2000

/* exact: the events are the DMA interrupt. Returns 1 if every frame could be matched; else 0 with
 * the reason. out->vd0_us is then the best guess, or 0 if there is none. */
static inline int gyro_raw_find(const struct gyro_raw_vd *vd, uint32_t vd_n,
                                const struct gyro_raw_ev *ev, uint32_t ev_n,
                                uint32_t first_seq, uint32_t frames, int exact,
                                struct gyro_raw_match *out, char *why, size_t why_cap)
{
    out->vd0_us = out->period_us = out->gap_us = out->frames = 0;
    out->delay_min = out->delay_max = 0;
    why[0] = 0;

    uint32_t e = 0;
    while (e < ev_n && ev[e].seq != first_seq) e++;
    uint32_t v = 0;
    while (e < ev_n && v + 1 < vd_n && vd[v + 1].t_us <= ev[e].t_us) v++;
    if (e >= ev_n || !vd_n || vd[v].t_us > ev[e].t_us)
    {
        snprintf(why, why_cap, "first frame not in the log (%d sensor, %d RAW events)", (int)vd_n, (int)ev_n);
        return 0;
    }
    if (frames > ev_n - e) frames = ev_n - e;
    if (frames > vd_n - v) frames = vd_n - v;
    out->frames = frames;

    /* a complete readout can't have started later than this before the event */
    uint32_t gap = vd[v].done_us ? vd[v].done_us - vd[v].t_us : 0;
    if (!gap && v) gap = vd[v - 1].done_us ? vd[v - 1].done_us - vd[v - 1].t_us : 0;
    out->gap_us = gap;
    uint32_t back = 0;
    if (exact && ev[e].t_us - vd[v].t_us + 1500u < gap)
    {
        if (!v)
        {
            snprintf(why, why_cap, "log starts after the first frame");
            return 0;
        }
        back = 1;
    }
    out->vd0_us = vd[v - back].t_us;

    uint32_t v0 = v;
    for (uint32_t k = 0; k < frames; k++)
    {
        while (v + 1 < vd_n && vd[v + 1].t_us <= ev[e + k].t_us) v++;
        if (exact && (ev[e + k].seq != first_seq + k || v != v0 + k))
        {
            snprintf(why, why_cap, "sensor and RAW frames differ at frame %d", (int)k);
            break;
        }
        int d = (int)(ev[e + k].t_us - vd[v - back].t_us);
        if (!k || d < out->delay_min) out->delay_min = d;
        if (!k || d > out->delay_max) out->delay_max = d;
    }
    if (v > v0) out->period_us = (vd[v].t_us - vd[v0].t_us + (v - v0) / 2) / (v - v0);

    if (why[0]) return 0;
    if (frames < 2 || !out->period_us)
    {
        snprintf(why, why_cap, "only %d frames", (int)frames);
        return 0;
    }
    if (!exact)
    {
        snprintf(why, why_cap, "frame match not measured in this mode");
        return 0;
    }
    if (out->delay_max - out->delay_min > GYRO_RAW_JITTER_US)
    {
        snprintf(why, why_cap, "RAW interrupt %d..%d us after the sensor", out->delay_min, out->delay_max);
        return 0;
    }
    return 1;
}

/* Start of the readout -> readout of the middle row of the recorded picture. rows_us: time of the
 * full picture (3388 rows in 4K); middle_us: until its middle row. */
static inline int gyro_raw_middle(int middle_us, int rows_us, int full_rows, int centre)
{
    return middle_us + centre * rows_us / full_rows;
}

#endif
