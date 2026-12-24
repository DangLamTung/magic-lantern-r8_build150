/* Host test for modules/raw_video/mlv_lite/crx_tail.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_tail.c && /tmp/t
 *
 * Simulates the sensor DMA (it is still writing the end of frame k after the vsync that
 * ends frame k), the vsync hook and compress_task with one or two buffers. Every frame
 * that the wait reports as complete must hold the bottom row of that very frame.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static void advance(int us);
static uint32_t now;
#define CRX_TAIL_NOW()   now
#define CRX_TAIL_PAUSE() advance(50)
#include "../../modules/raw_video/mlv_lite/crx_tail.h"

static struct crx_tail t;
static volatile uint32_t bottom[2];     /* last word of the crop in each buffer */
static int single, skip, period, tail_us;
static uint32_t vsync_at, tail_at;
static int capturing, tail_frame, tail_buf, cur_buf, tail_pending;
static int pos, busy, late, posted, posted_buf, posted_frame;

#define DATA(frame) (0x01000000u + (frame))

static void vsync(void)
{
    /* the frame captured until now ends tail_us after this vsync */
    tail_frame = capturing; tail_buf = cur_buf; tail_at = now + tail_us; tail_pending = 1;
    capturing++;
    if (busy)
    {
        cur_buf = single ? 0 : (pos + 1) % 2;
        crx_tail_capture(&t, cur_buf);
        late++;
        return;
    }
    t.vsync_us = now;
    cur_buf = single ? 0 : pos % 2;
    crx_tail_capture(&t, cur_buf);
    pos = (pos + 1) % 2;
    if (skip) { skip--; return; }
    busy = posted = 1; posted_buf = single ? 0 : pos; posted_frame = capturing - 1;
}

static void advance(int us)
{
    for (; us > 0; us--)
    {
        now++;
        if (tail_pending && now == tail_at) { bottom[tail_buf] = DATA(tail_frame); tail_pending = 0; }
        if (now == vsync_at) { vsync_at += period; vsync(); }
    }
}

static int torn, good, given_up;
static int no_wait;    /* control: compress at vsync, as before */
static int quiet;

static void run(const char *name, int is_single, int per, int tail, int encode, int jitter, int skips,
                int want_timeouts)
{
    single = is_single; period = per; tail_us = tail; skip = skips;
    now = 0xFFFFFFF0u - 100000;         /* the clock wraps during the test */
    vsync_at = now + 100; tail_pending = 0; capturing = 1; cur_buf = single ? 0 : 1; pos = 0;
    busy = posted = late = torn = good = given_up = 0;
    bottom[0] = bottom[1] = 0;
    crx_tail_reset(&t);
    if (!single) crx_tail_arm(&t, 0, &bottom[0]);
    srand(1);
    if (!skip) skip = 1;                /* the recorder never uses the first frame */

    for (int n = 0; n < 2000; n++)
    {
        while (!posted) advance(1);
        posted = 0;
        int buf = posted_buf, frame = posted_frame, late0 = late;
        advance(rand() % 300);          /* message queue */
        int ok = no_wait ? 1 : crx_tail_wait(&t, buf, &bottom[buf]);
        if (!ok) given_up++;
        else if (bottom[buf] == DATA(frame)) good++;
        else torn++;
        if (ok) advance(encode + (jitter && rand() % 20 == 0 ? jitter : 0));
        crx_tail_arm(&t, buf, &bottom[buf]);
        if (single && late != late0) t.writes[0] = 2;
        busy = 0;
        if (rand() % 200 == 0) skip = rand() % 4;
    }
    if (no_wait)
    {
        printf("%-34s good %4d torn %d\n", name, good, torn);
        if (!torn) { printf("FAILED: the simulation does not show the problem\n"); exit(1); }
        return;
    }
    if (!quiet) printf("%-34s good %4d torn %d given up %4d late %4d unmarked %3d waited %4d max %d us\n",
           name, good, torn, given_up, late, t.unmarked, t.waited, t.max_us);
    /* waiting must not cost frames when there is enough time */
    if (!jitter && encode + 25300 < period && late) { printf("FAILED: late frames\n"); exit(1); }
    if (torn || (want_timeouts ? !given_up : given_up)) { printf("FAILED\n"); exit(1); }
}

int main(void)
{
    run("25p, 4 ms tail, 10 ms work",      0, 40000,  4000, 10000,      0, 0, 0);
    run("30p, 7 ms tail, 12 ms work",      0, 33333,  7000, 12000,      0, 3, 0);
    run("tail done before the first look", 0, 40000,     1, 10000,      0, 0, 0);
    run("25p, some copies stuck 30 ms",    0, 40000,  4000, 10000,  32000, 0, 0);
    run("25p, stuck for several frames",   0, 40000,  4000, 10000, 200000, 2, 0);
    run("always too slow (6K)",            0, 40000,  7000, 45000,  20000, 0, 0);
    run("single buffer",                   1, 40000,  4000, 10000,  32000, 0, 0);
    run("end of frame after the limit",    0, 40000, 27000, 10000,      0, 0, 1);

    /* work that ends just before, at and after the next vsync and the end of the frame */
    quiet = 1;
    for (int e = 25000; e < 46000; e += 100)
        run("work ends around the next vsync", 0, 40000, 6000, e, 0, 0, 0);

    no_wait = 1;
    run("control: no wait",                0, 40000,  4000, 10000,      0, 0, 0);
    printf("ok\n");
    return 0;
}
