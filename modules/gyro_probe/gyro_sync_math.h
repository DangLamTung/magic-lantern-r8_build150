#ifndef _gyro_sync_math_h_
#define _gyro_sync_math_h_

/** Pure ring-buffer, coverage-check, and 1 kHz resampling helpers for gyroprb.
 *
 * No camera calls here so both gyro_probe.c and tools/host_tests/test_gyro_sync.c
 * compile and test the exact same code.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct sync_imu {
    uint32_t t_us;
    int16_t ax, ay, az;          /* processed accel (+0xAE/B0/B2), offset-binary decoded */
    int16_t gp, gy, gr;
};

struct gyro_cursor {
    uint32_t pos;                /* logical index in [0, valid] of next unread sample */
    struct sync_imu prev;        /* last sample at or before current window */
};

static inline int gyro_div_round(int64_t s, int64_t d)
{
    return (int)((s >= 0 ? s + d / 2 : s - d / 2) / d);
}

/* Number of valid entries in a power-of-2 ring buffer after `total` pushes. */
static inline uint32_t gyro_ring_count(uint32_t total, uint32_t cap)
{
    return total < cap ? total : cap;
}

/* Physical index of logical entry `i` (0 = oldest) in a power-of-2 ring buffer. */
static inline uint32_t gyro_ring_idx(uint32_t head, uint32_t total, uint32_t cap, uint32_t i)
{
    uint32_t start = total < cap ? 0u : head;
    return (start + i) & (cap - 1u);
}

/* Physical index of logical entry `i` for a non-power-of-2 ring buffer. */
static inline uint32_t gyro_ring_idx_mod(uint32_t head, uint32_t wrapped,
                                         uint32_t cap, uint32_t i)
{
    uint32_t start = wrapped ? head : 0u;
    uint32_t idx = start + i;
    return idx >= cap ? idx - cap : idx;
}

/* Verify that the IMU ring covers [anchor_us - 1000, clip_end_us + 500] with no
 * gap > max_gap_us inside the clip window. Uses %d only (R8 ROM vsnprintf). */
static inline int gyro_check_imu_ring(const struct sync_imu *ring, uint32_t cap,
                                      uint32_t head, uint32_t n, uint32_t wrapped,
                                      uint32_t anchor_us, uint32_t clip_end_us,
                                      uint32_t max_gap_us,
                                      char *reason, size_t reason_cap)
{
    uint32_t valid = wrapped ? cap : n;
    if (!ring || valid < 2u)
    {
        if (reason && reason_cap) snprintf(reason, reason_cap, "no IMU samples");
        return 0;
    }
    if (anchor_us < 1000u)
    {
        if (reason && reason_cap) snprintf(reason, reason_cap, "IMU pre-roll <1ms before t=0");
        return 0;
    }
    uint32_t first_idx = wrapped ? head : 0u;
    if (ring[first_idx].t_us > anchor_us - 1000u)
    {
        if (reason && reason_cap)
            snprintf(reason, reason_cap, "IMU ring no longer holds full t=0 window");
        return 0;
    }
    uint32_t need_end = clip_end_us + 500u;
    uint32_t idx = first_idx;
    uint32_t prev = 0;
    for (uint32_t k = 0; k < valid; k++)
    {
        uint32_t t = ring[idx].t_us;
        if (k && t > anchor_us && t - prev > max_gap_us)
        {
            if (reason && reason_cap)
                snprintf(reason, reason_cap, "IMU gap %d us at %d",
                         (int)(t - prev), (int)prev);
            return 0;
        }
        if (t >= need_end) return 1;
        prev = t;
        if (++idx >= cap) idx = 0u;
    }
    if (reason && reason_cap) snprintf(reason, reason_cap, "IMU ends before the clip");
    return 0;
}

static inline void gyro_cursor_init(struct gyro_cursor *c, const struct sync_imu *ring,
                                    uint32_t cap, uint32_t head, uint32_t wrapped)
{
    uint32_t start = wrapped ? head : 0u;
    (void)cap;
    c->pos = 0u;
    c->prev = ring[start];
}

/* Time-weighted average of the IMU ring over (out_t - 500, out_t + 500],
 * strictly bounded by `valid` so non-wrapped rings never read unwritten slots.
 * Writes bias-free counts to *out. Returns 1 on success, 0 if total <= 0. */
static inline int gyro_resample_window(const struct sync_imu *ring, uint32_t cap,
                                       uint32_t head, uint32_t valid, uint32_t wrapped,
                                       struct gyro_cursor *cursor, uint32_t out_t,
                                       struct sync_imu *out)
{
    if (!ring || valid < 1u || !cursor || !out) return 0;

    int64_t win_start = (int64_t)out_t - 500;
    int64_t win_end = (int64_t)out_t + 500;
    int64_t s_gx = 0, s_gy = 0, s_gz = 0, s_ax = 0, s_ay = 0, s_az = 0;
    int64_t total = 0;

    /* Advance cursor->prev / cursor->pos to the first sample strictly after win_start. */
    while (cursor->pos < valid)
    {
        uint32_t idx = gyro_ring_idx_mod(head, wrapped, cap, cursor->pos);
        struct sync_imu cur = ring[idx];
        if ((int64_t)cur.t_us > win_start) break;
        cursor->prev = cur;
        cursor->pos++;
    }

    struct sync_imu cur_prev = cursor->prev;
    uint32_t p = cursor->pos;
    while (p < valid)
    {
        uint32_t idx = gyro_ring_idx_mod(head, wrapped, cap, p);
        struct sync_imu cur = ring[idx];
        if ((int64_t)cur.t_us > win_end) break;

        int64_t seg0 = cur_prev.t_us, seg1 = cur.t_us;
        int64_t a = seg0 > win_start ? seg0 : win_start;
        int64_t b = seg1 < win_end ? seg1 : win_end;
        if (b > a)
        {
            int64_t dt = b - a;
            s_gx += (int64_t)cur_prev.gp * dt;
            s_gy += (int64_t)cur_prev.gy * dt;
            s_gz += (int64_t)cur_prev.gr * dt;
            s_ax += (int64_t)cur_prev.ax * dt;
            s_ay += (int64_t)cur_prev.ay * dt;
            s_az += (int64_t)cur_prev.az * dt;
            total += dt;
        }
        cur_prev = cur;
        p++;
        if ((int64_t)cur.t_us >= win_end) break;
    }

    if ((int64_t)cur_prev.t_us < win_end)
    {
        int64_t a = (int64_t)cur_prev.t_us > win_start ? (int64_t)cur_prev.t_us : win_start;
        int64_t dt = win_end - a;
        if (dt > 0)
        {
            s_gx += (int64_t)cur_prev.gp * dt;
            s_gy += (int64_t)cur_prev.gy * dt;
            s_gz += (int64_t)cur_prev.gr * dt;
            s_ax += (int64_t)cur_prev.ax * dt;
            s_ay += (int64_t)cur_prev.ay * dt;
            s_az += (int64_t)cur_prev.az * dt;
            total += dt;
        }
    }

    cursor->prev = cur_prev;
    cursor->pos = p;
    if (total <= 0) return 0;

    out->t_us = out_t;
    out->gp = (int16_t)gyro_div_round(s_gx, total);
    out->gy = (int16_t)gyro_div_round(s_gy, total);
    out->gr = (int16_t)gyro_div_round(s_gz, total);
    out->ax = (int16_t)gyro_div_round(s_ax, total);
    out->ay = (int16_t)gyro_div_round(s_ay, total);
    out->az = (int16_t)gyro_div_round(s_az, total);
    return 1;
}

#endif /* _gyro_sync_math_h_ */
