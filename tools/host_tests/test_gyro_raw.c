/* Host unit tests for modules/gyro_probe/gyro_raw_match.h: which sensor readout is a RAW frame?
 *
 *   gcc -O1 -Wall -Wextra -fsanitize=address,undefined tools/host_tests/test_gyro_raw.c -o /tmp/t && /tmp/t
 */
#include <assert.h>
#include <string.h>

#include "../../modules/gyro_probe/gyro_raw_match.h"

#define N 400
static struct gyro_raw_vd vd[N];
static struct gyro_raw_ev ev[N];
static struct gyro_raw_match m;
static char why[96];

/* Frame i is read out from 5000 + i * period, and its DMA interrupt comes `delay` later. The first
 * RAW event belongs to sensor frame `skip`. */
static void clip(uint32_t period, uint32_t gap, uint32_t delay, int skip)
{
    for (uint32_t i = 0; i < N; i++)
    {
        vd[i].t_us = 5000 + i * period;
        vd[i].done_us = vd[i].t_us + gap;
        ev[i].seq = 100 + i;
        ev[i].t_us = 5000 + (i + skip) * period + delay + i % 7 * 10;
    }
}

static int find(uint32_t vd_n, uint32_t ev_n, uint32_t seq, uint32_t frames, int exact)
{
    return gyro_raw_find(vd, vd_n, ev, ev_n, seq, frames, exact, &m, why, sizeof(why));
}

static void test_normal(void)
{
    clip(40000, 14000, 17500, 0);
    assert(find(300, 300, 103, 250, 1));
    assert(m.vd0_us == 5000 + 3 * 40000 && m.period_us == 40000 && m.gap_us == 14000);
    assert(m.frames == 250 && m.delay_min == 17500 && m.delay_max == 17560);

    clip(33367, 14000, 17500, 2);
    assert(find(300, 290, 100, 200, 1));
    assert(m.vd0_us == 5000 + 2 * 33367 && m.period_us == 33367);
    printf("PASS test_normal\n");
}

/* The interrupt comes after the next readout has started: the frame is still the one before. */
static void test_late_interrupt(void)
{
    clip(40000, 14000, 45000, 0);
    assert(find(300, 290, 105, 200, 1));
    assert(m.vd0_us == 5000 + 5 * 40000);
    assert(m.delay_min == 45000);

    clip(40000, 14000, 5000, 0);        /* wrong seq in this list: event 0 can only be readout -1 */
    assert(!find(300, 290, 100, 200, 1) && !m.vd0_us);
    assert(find(300, 290, 101, 200, 1) && m.vd0_us == 5000);
    printf("PASS test_late_interrupt\n");
}

static void test_lost(void)
{
    /* a sensor event is missing */
    clip(40000, 14000, 17500, 0);
    memmove(&vd[50], &vd[51], (N - 51) * sizeof(vd[0]));
    assert(!find(300, 290, 100, 200, 1) && m.vd0_us == 5000);
    assert(strstr(why, "at frame 50"));

    /* a RAW interrupt is missing: the counter goes on, but one frame too late */
    clip(40000, 14000, 17500, 0);
    for (int i = 60; i < N; i++) ev[i].t_us += 40000;
    assert(!find(300, 290, 100, 200, 1) && strstr(why, "at frame 60"));

    /* the interrupt moves */
    clip(40000, 14000, 17500, 0);
    ev[70].t_us += 5000;
    assert(!find(300, 290, 100, 200, 1) && strstr(why, "17500..22500"));
    printf("PASS test_lost\n");
}

static void test_limits(void)
{
    clip(40000, 14000, 17500, 0);
    assert(!find(0, 0, 100, 10, 1) && !m.vd0_us);
    assert(!find(300, 300, 99, 10, 1) && !m.vd0_us);
    assert(!find(300, 300, 100, 1, 1) && m.vd0_us);

    /* the log was full before the clip ended */
    assert(find(300, 300, 100, 5000, 1) && m.frames == 300);
    assert(find(200, 300, 100, 5000, 1) && m.frames == 200);

    /* other sources: always a guess, but with a start */
    assert(!find(300, 300, 110, 100, 0) && m.vd0_us == 5000 + 10 * 40000 && m.period_us == 40000);
    assert(strstr(why, "not measured"));

    /* no (5,10) seen */
    for (int i = 0; i < N; i++) vd[i].done_us = 0;
    assert(find(300, 300, 100, 100, 1) && m.gap_us == 0);
    printf("PASS test_limits\n");
}

static void test_middle(void)
{
    assert(gyro_raw_middle(7000, 16000, 3388, 0) == 7000);
    assert(gyro_raw_middle(7000, 16000, 3388, 847) == 11000);
    assert(gyro_raw_middle(7000, 16000, 3388, -847) == 3000);
    printf("PASS test_middle\n");
}

int main(void)
{
    test_normal();
    test_late_interrupt();
    test_lost();
    test_limits();
    test_middle();
    printf("ALL GYRO RAW TESTS PASSED\n");
    return 0;
}
