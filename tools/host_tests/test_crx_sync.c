/* Host test of modules/raw_video/mlv_lite/crx_sync.h together with crx_pace.h
 *
 *   gcc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_sync.c && /tmp/t
 *
 * Four or five buffers, an encoder that sometimes needs longer than a frame: no frame may be lost, and one that
 * waited must not look like a gap from a slow shutter (crx_pace would show the frame before it again). */

#include <stdio.h>
#include "../../modules/raw_video/mlv_lite/crx_sync.h"
#include "../../modules/raw_video/mlv_lite/crx_pace.h"

static int failed;
static int channel[CRX_SYNC_MAX];   /* memory channel of each buffer */
static int window_us;     /* the camera reads the new address this long after the end of a frame */
#define CHECK(c) do { if (!(c)) { printf("  FAILED line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

struct result { int frames, lost, extra, waited, overwritten, same; };

/* step_us: time between sensor frames; every tenth frame needs slow_us in the encoder, the others work_us.
 * later: the camera uses a new address one frame after the next, as the R8 does */
static struct result run(int buffers, int later, int period_us, int step_us, int work_us, int slow_us)
{
    static uint32_t mark[CRX_SYNC_MAX];
    uint32_t picture[CRX_SYNC_MAX] = { 0 };     /* the mark is outside of the picture */
    struct crx_sync s;
    for (int i = 0; i < CRX_SYNC_MAX; i++) s.mark[i] = &mark[i];
    crx_sync_init(&s, buffers, 1);
    for (int i = 0; i < CRX_SYNC_MAX; i++) s.dram_ch[i] = channel[i];

    struct crx_pace pace = { 0, 0, 0 };
    struct result r = { 0 };
    uint32_t seen = 0;
    int busy = -1, busy_until = 0, dma = 1;

    for (int frame = 1; frame <= 1000; frame++)
    {
        int now = frame * step_us;
        for (;;)
        {
            if (busy >= 0 && busy_until <= now)
            {
                if (picture[busy] != s.busy_seq) r.overwritten++;
                int freed = s.busy;
                busy = crx_sync_release(&s);
                if (busy_until - (now - step_us) < window_us && crx_sync_can_rescue(&s, freed))
                    crx_sync_rescued(&s, freed);
                if (busy < 0) break;
            }
            else break;

            int lost = s.busy_seq - seen - 1;
            seen = s.busy_seq;
            crx_pace_frame(&pace, s.done_us[busy], lost, period_us);
            r.lost += lost;
            r.frames++;
            busy_until += r.frames % 10 ? work_us : slow_us;
        }

        int target = later ? dma : s.target;
        dma = s.target;
        mark[target] = picture[target] = frame;
        int done = crx_sync_frame_done(&s, 1, now & CRX_PACE_TIMER);
        if (done < 0) continue;

        int lost = seen ? s.busy_seq - seen - 1 : 0;
        if (seen) crx_pace_frame(&pace, s.done_us[done], lost, period_us);
        else crx_pace_start(&pace, s.done_us[done]);
        seen = s.busy_seq;
        r.lost += lost;
        r.frames++;
        busy = done;
        busy_until = now + (r.frames % 10 ? work_us : slow_us);
    }
    r.extra = pace.extra;
    r.waited = s.waited;
    r.same = s.same_ch;
    return r;
}

int main(void)
{
    struct result r = run(4, 0, 20000, 20000, 17000, 30000);
    printf("50p, slow frames: %d frames, %d lost, %d repeated, %d waited\n", r.frames, r.lost, r.extra, r.waited);
    CHECK(r.waited > 50 && r.lost == 0 && r.extra == 0);

    r = run(4, 0, 20000, 20000, 26000, 26000);
    printf("50p, encoder too slow: %d frames, %d lost, %d repeated\n", r.frames, r.lost, r.extra);
    CHECK(r.lost > 100 && r.extra == 0);

    r = run(4, 0, 40000, 80000, 17000, 30000);
    printf("25p at 1/12 s: %d frames, %d lost, %d repeated\n", r.frames, r.lost, r.extra);
    CHECK(r.lost == 0 && r.extra == r.frames - 1);

    for (int later = 0; later < 2; later++)
    {
        r = run(4, later, 20000, 20000, 17000, 30000);
        CHECK(r.lost == 0 && r.overwritten == 0);
        r = run(4, later, 20000, 20000, 17000, 46000);
        printf("50p, 46 ms every tenth frame, 4 buffers: %d frames, %d lost, %d overwritten\n", r.frames, r.lost, r.overwritten);
        CHECK(r.lost > 50 && r.overwritten == 0);
        r = run(5, later, 20000, 20000, 17000, 46000);
        printf("50p, 46 ms every tenth frame, 5 buffers: %d frames, %d lost, %d overwritten\n", r.frames, r.lost, r.overwritten);
        CHECK(r.lost == 0 && r.extra == 0 && r.overwritten == 0);
        r = run(5, later, 20000, 20000, 26000, 26000);
        CHECK(r.lost > 100 && r.overwritten == 0);
    }

    /* two of the five buffers in the other memory channel: the camera never writes where the encoder reads */
    channel[0] = channel[1] = channel[4] = 1;
    channel[2] = channel[3] = 2;
    for (int later = 0; later < 2; later++)
    {
        r = run(5, later, 20000, 20000, 12000, 12000);
        printf("50p, 12 ms, two channels: %d frames, %d lost, %d on the same channel\n", r.frames, r.lost, r.same);
        CHECK(r.lost == 0 && r.extra == 0 && r.overwritten == 0 && r.same <= 1);
        r = run(5, later, 20000, 20000, 17000, 46000);
        printf("50p, 46 ms every tenth frame, two channels: %d frames, %d lost, %d on the same channel\n", r.frames, r.lost, r.same);
        CHECK(r.lost == 0 && r.extra == 0 && r.overwritten == 0);
    }
    for (int i = 0; i < CRX_SYNC_MAX; i++) channel[i] = 0;

    /* 46 ms every tenth frame loses a frame with four buffers. Saved if the address is read late enough */
    for (window_us = 0; window_us <= 20000; window_us += 5000)
    {
        r = run(4, 1, 20000, 20000, 17000, 46000);
        printf("50p, 46 ms every tenth frame, 4 buffers, address read after %d us: %d frames, %d lost, %d overwritten\n",
               window_us, r.frames, r.lost, r.overwritten);
        CHECK(r.overwritten == 0 && r.extra == 0 && (window_us < 10000 ? r.lost > 50 : r.lost == 0));
        r = run(5, 1, 20000, 20000, 17000, 62000);
        CHECK(r.overwritten == 0 && r.extra == 0);
        r = run(4, 1, 20000, 20000, 26000, 26000);
        CHECK(r.overwritten == 0 && r.lost > 100);
    }

    printf(failed ? "FAILED\n" : "ok\n");
    return failed;
}
