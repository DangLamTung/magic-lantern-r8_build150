/* Host unit tests for modules/gyro_probe/gyro_sync_math.h.
 *
 * Build & run:
 *   gcc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -o /tmp/test_gyro_sync tools/host_tests/test_gyro_sync.c
 *   /tmp/test_gyro_sync
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../modules/gyro_probe/gyro_sync_math.h"

static void test_div_round(void)
{
    assert(gyro_div_round(5, 2) == 3);
    assert(gyro_div_round(-5, 2) == -3);
    assert(gyro_div_round(-5000, 1000) == -5);
    assert(gyro_div_round(-5499, 1000) == -5);
    assert(gyro_div_round(-5500, 1000) == -6);
    assert(gyro_div_round(5499, 1000) == 5);
    assert(gyro_div_round(5500, 1000) == 6);
    assert(gyro_div_round(0, 1000) == 0);
    printf("PASS test_div_round\n");
}

static void test_ring_indexing(void)
{
    const uint32_t cap = 16384u;
    assert(gyro_ring_count(0u, cap) == 0u);
    assert(gyro_ring_count(100u, cap) == 100u);
    assert(gyro_ring_count(cap, cap) == cap);
    assert(gyro_ring_count(25000u, cap) == cap);

    /* Before wrap: logical i maps to physical i. */
    assert(gyro_ring_idx(100u, 100u, cap, 0u) == 0u);
    assert(gyro_ring_idx(100u, 100u, cap, 99u) == 99u);

    /* After 25000 pushes into 16384 ring: head = 25000 % 16384 = 8616. */
    uint32_t head = 25000u & (cap - 1u);
    assert(gyro_ring_idx(head, 25000u, cap, 0u) == head);
    assert(gyro_ring_idx(head, 25000u, cap, cap - 1u) == ((head + cap - 1u) & (cap - 1u)));
    assert(gyro_ring_idx(head, 25000u, cap, cap - head) == 0u);
    printf("PASS test_ring_indexing\n");
}

static void test_check_imu_ring(void)
{
    enum { CAP = 32 };
    struct sync_imu ring[CAP];
    char reason[96];

    /* 1. Underflow check: anchor_us < 1000 must fail cleanly. */
    memset(ring, 0, sizeof(ring));
    for (uint32_t i = 0; i < 10; i++) ring[i].t_us = i * 500u;
    assert(!gyro_check_imu_ring(ring, CAP, 10, 10, 0, 500u, 2000u, 20000u, reason, sizeof(reason)));

    /* 2. Tail check: ring ends at clip_end_us (missing +500 us tail) must fail. */
    for (uint32_t i = 0; i < 10; i++) ring[i].t_us = 1000u + i * 500u; /* 1000 .. 5500 */
    assert(!gyro_check_imu_ring(ring, CAP, 10, 10, 0, 2000u, 5500u, 20000u, reason, sizeof(reason)));
    /* With clip_end_us = 5000 (need_end = 5500), it must pass! */
    assert(gyro_check_imu_ring(ring, CAP, 10, 10, 0, 2000u, 5000u, 20000u, reason, sizeof(reason)));

    /* 3. Mid-clip gap > max_gap_us must fail. */
    struct sync_imu gapped[CAP];
    memset(gapped, 0, sizeof(gapped));
    gapped[0].t_us = 1000u;
    gapped[1].t_us = 2000u;
    gapped[2].t_us = 25000u; /* 23 ms gap */
    gapped[3].t_us = 26000u;
    assert(!gyro_check_imu_ring(gapped, CAP, 4, 4, 0, 2000u, 25000u, 20000u, reason, sizeof(reason)));
    assert(strstr(reason, "IMU gap") != NULL);

    /* 4. Wrapped ring spanning across CAP-1 -> 0. */
    struct sync_imu wr[CAP];
    memset(wr, 0, sizeof(wr));
    uint32_t head = 20;
    for (uint32_t i = 0; i < CAP; i++)
    {
        uint32_t idx = (head + i) % CAP;
        wr[idx].t_us = 5000u + i * 500u; /* 5000 .. 20500 */
    }
    assert(gyro_check_imu_ring(wr, CAP, head, CAP, 1, 6000u, 20000u, 20000u, reason, sizeof(reason)));
    assert(!gyro_check_imu_ring(wr, CAP, head, CAP, 1, 6000u, 20100u, 20000u, reason, sizeof(reason)));
    printf("PASS test_check_imu_ring\n");
}

static void test_resample_non_wrapped_bounds(void)
{
    /* Heap-allocate exact valid count so ASan catches any out-of-bounds read! */
    const uint32_t n = 12;
    struct sync_imu *ring = calloc(n, sizeof(*ring));
    assert(ring != NULL);
    for (uint32_t i = 0; i < n; i++)
    {
        ring[i].t_us = 1000u + i * 500u; /* 1000 .. 6500 */
        ring[i].gp = -5;
        ring[i].gy = 7;
        ring[i].gr = -13;
        ring[i].ax = 100;
        ring[i].ay = -200;
        ring[i].az = 16384;
    }

    char reason[96];
    assert(gyro_check_imu_ring(ring, n, 0, n, 0, 2000u, 6000u, 20000u, reason, sizeof(reason)));

    struct gyro_cursor cur;
    gyro_cursor_init(&cur, ring, n, 0, 0);
    for (uint32_t out_t = 2000u; out_t <= 6000u; out_t += 1000u)
    {
        struct sync_imu avg;
        assert(gyro_resample_window(ring, n, 0, n, 0, &cur, out_t, &avg));
        assert(avg.t_us == out_t);
        assert(avg.gp == -5);
        assert(avg.gy == 7);
        assert(avg.gr == -13);
        assert(avg.ax == 100);
        assert(avg.ay == -200);
        assert(avg.az == 16384);
    }

    /* Non-wrapped ring inside larger capacity where tail slots are garbage zeros. */
    struct sync_imu big[64];
    memset(big, 0, sizeof(big));
    memcpy(big, ring, n * sizeof(*ring));
    gyro_cursor_init(&cur, big, 64, n, 0);
    for (uint32_t out_t = 2000u; out_t <= 6000u; out_t += 1000u)
    {
        struct sync_imu avg;
        assert(gyro_resample_window(big, 64, n, n, 0, &cur, out_t, &avg));
        assert(avg.gp == -5 && avg.gy == 7 && avg.gr == -13);
    }

    free(ring);
    printf("PASS test_resample_non_wrapped_bounds\n");
}

static void test_resample_wrapped_and_phase(void)
{
    /* Step at t = 3000: 0 for t < 3000, 100 for t >= 3000.
     * Centered window (out_t - 500, out_t + 500]:
     *   out_t = 2000 -> [1500, 2500] -> 0
     *   out_t = 3000 -> [2500, 3500] -> 50 (zero phase lag!)
     *   out_t = 4000 -> [3500, 4500] -> 100
     */
    const uint32_t cap = 16;
    struct sync_imu ring[16];
    memset(ring, 0, sizeof(ring));
    uint32_t head = 10; /* wraps across 15 -> 0 */
    for (uint32_t i = 0; i < cap; i++)
    {
        uint32_t idx = (head + i) % cap;
        uint32_t t = 500u + i * 500u; /* 500 .. 8000 */
        ring[idx].t_us = t;
        ring[idx].gp = t >= 3000u ? 100 : 0;
        ring[idx].gy = t >= 3000u ? -100 : 0;
    }

    struct gyro_cursor cur;
    gyro_cursor_init(&cur, ring, cap, head, 1);
    struct sync_imu avg;

    assert(gyro_resample_window(ring, cap, head, cap, 1, &cur, 2000u, &avg));
    assert(avg.gp == 0 && avg.gy == 0);

    assert(gyro_resample_window(ring, cap, head, cap, 1, &cur, 3000u, &avg));
    assert(avg.gp == 50 && avg.gy == -50);

    assert(gyro_resample_window(ring, cap, head, cap, 1, &cur, 4000u, &avg));
    assert(avg.gp == 100 && avg.gy == -100);

    /* Ensure cursor stays consistent across the wraparound boundary. */
    assert(gyro_resample_window(ring, cap, head, cap, 1, &cur, 7000u, &avg));
    assert(avg.gp == 100 && avg.gy == -100);

    printf("PASS test_resample_wrapped_and_phase\n");
}

int main(void)
{
    test_div_round();
    test_ring_indexing();
    test_check_imu_ring();
    test_resample_non_wrapped_bounds();
    test_resample_wrapped_and_phase();
    printf("ALL GYRO SYNC TESTS PASSED\n");
    return 0;
}
