/* Host test of the buffer hand-over in modules/raw_video/mlv_lite/f4k_sync.h
 *
 *   gcc -O1 -Wall -fsanitize=address,undefined -o /tmp/t tools/host_tests/test_f4k_sync.c && /tmp/t
 *
 * A model of the camera: a frame that got a buffer is written `delay` frames later (in parts: the
 * mark goes last), and the encoder needs `work` tenths of a frame for each picture. Checked:
 * no buffer is written while it is in work, no picture is lost or shown twice, order is kept. */

#include <stdio.h>
#include <stdlib.h>
#include "../../modules/raw_video/mlv_lite/f4k_sync.h"

static int errors;
#define CHECK(x) do { if (!(x)) { errors++; printf("  line %d: %s\n", __LINE__, #x); } } while (0)

struct result { int got, last; };

static struct result run(int n, int delay, int work, int skip_every)
{
    enum { FRAMES = 440, DRAIN = 60 };     /* DRAIN: no new frames at the end, time to work off all buffers */
    static uint32_t end[F4K_MAX_BUFFERS], id[F4K_MAX_BUFFERS];
    struct f4k_sync s = { .n = n };
    for (int i = 0; i < n; i++) { s.mark[i] = &end[i]; end[i] = id[i] = 0; }

    struct { int at, buffer; uint32_t id; } job[FRAMES + 1];
    int jobs = 0, first = 0, busy = -1, busy_until = 0, given = 0, skipped = 0;
    uint32_t last = 0, busy_id = 0;
    struct result r = { 0, 0 };

    for (int t = 0; t < FRAMES * 10; t++)       /* tenths of a frame */
    {
        while (first < jobs && job[first].at == t)
        {
            CHECK(job[first].buffer != busy);
            id[job[first].buffer] = job[first].id;
            end[job[first].buffer] = job[first].id;
            first++;
        }
        if (busy >= 0 && t >= busy_until)
        {
            CHECK(id[busy] == busy_id);
            s.state[busy] = F4K_FREE;       /* f4k_release(): goes on with the next one at once */
            busy = f4k_sync_take(&s);
            if (busy >= 0)
            {
                CHECK(s.number[busy] == id[busy]);
                CHECK(s.number[busy] > last);
                last = busy_id = s.number[busy];
                busy_until = t + work;
                r.got++;
            }
        }
        if (t % 10 == 0)
        {
            int b = f4k_sync_next(&s, t < (FRAMES - DRAIN) * 10);
            if (b >= 0)
            {
                CHECK(b != busy);
                given++;
                if (skip_every && given % skip_every == 0) skipped++;       /* Canon doesn't write it */
                else
                {
                    job[jobs].at = t + delay;
                    job[jobs].buffer = b;
                    job[jobs++].id = s.frames;
                }
            }
        }
        if (t % 10 == 0 && busy < 0)
        {
            busy = f4k_sync_take(&s);
            if (busy >= 0)
            {
                CHECK(s.number[busy] == id[busy]);
                CHECK(s.number[busy] > last);
                last = busy_id = s.number[busy];
                busy_until = t + work;
                r.got++;
            }
        }
        else if (busy >= 0) CHECK(f4k_sync_take(&s) == -1);
    }
    CHECK(f4k_sync_pending(&s) == 0);
    CHECK(r.got == given - skipped);
    CHECK(s.missed == skipped);
    r.last = s.no_buffer;
    return r;
}

int main(void)
{
    /* normal: every frame arrives */
    for (int delay = 2; delay <= 29; delay++)
    {
        struct result r = run(4, delay, 3, 0);
        printf("4 buffers, written after %d.%d frames, work 0.3: %d frames, %d without buffer\n", delay / 10, delay % 10, r.got, r.last);
        if (delay <= 26) CHECK(r.last == 0 && r.got == 380);
    }
    for (int delay = 2; delay <= 16; delay++) CHECK(run(3, delay, 3, 0).last == 0);
    for (int delay = 2; delay <= 50; delay++) CHECK(run(8, delay, 3, 0).last == 0);

    /* slower than a frame now and then is fine, as long as the average is not */
    CHECK(run(8, 20, 9, 0).last == 0);

    /* bad cases: frames get lost, but nothing is torn or repeated */
    for (int n = F4K_MIN_BUFFERS; n <= F4K_MAX_BUFFERS; n++)
        for (int delay = 1; delay < 50; delay += 3)
            for (int work = 1; work < 60; work += 4)
                for (int skip = 0; skip < 30; skip += 7) run(n, delay, work, skip);

    /* the counter wraps */
    uint32_t word[3] = { 0, 0, 0 };
    struct f4k_sync s = { .n = 3, .mark = { &word[0], &word[1], &word[2] }, .frames = 0xFFFFFFFE };
    int a = f4k_sync_next(&s, 1), b = f4k_sync_next(&s, 1);
    word[a] = word[b] = 1;
    f4k_sync_next(&s, 0);
    CHECK(f4k_sync_take(&s) == a);
    s.state[a] = F4K_FREE;
    CHECK(f4k_sync_take(&s) == b);

    printf(errors ? "FAILED: %d errors\n" : "ok\n", errors);
    return errors != 0;
}
