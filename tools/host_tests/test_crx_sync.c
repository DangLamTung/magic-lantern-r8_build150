/* Host test of modules/raw_video/mlv_lite/crx_sync.h together with crx_pace.h
 *
 *   gcc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_sync.c && /tmp/t
 *
 * Four buffers, an encoder that sometimes needs longer than a frame: no frame may be lost, and one that
 * waited must not look like a gap from a slow shutter (crx_pace would show the frame before it again). */

#include <stdio.h>
#include "../../modules/raw_video/mlv_lite/crx_sync.h"
#include "../../modules/raw_video/mlv_lite/crx_pace.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("  FAILED line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

struct result { int frames, lost, extra, waited; };

/* step_us: time between sensor frames; every tenth frame needs slow_us in the encoder, the others work_us */
static struct result run(int period_us, int step_us, int work_us, int slow_us)
{
    static uint32_t mark[CRX_SYNC_MAX];
    struct crx_sync s;
    for (int i = 0; i < CRX_SYNC_MAX; i++) s.mark[i] = &mark[i];
    crx_sync_init(&s, 4, 1);

    struct crx_pace pace = { 0, 0, 0 };
    struct result r = { 0, 0, 0, 0 };
    uint32_t seen = 0;
    int busy = -1, busy_until = 0;

    for (int frame = 1; frame <= 1000; frame++)
    {
        int now = frame * step_us;
        for (;;)
        {
            if (busy >= 0 && busy_until <= now)
            {
                busy = crx_sync_release(&s);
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

        mark[s.target] = frame;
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
    return r;
}

int main(void)
{
    struct result r = run(20000, 20000, 17000, 30000);
    printf("50p, slow frames: %d frames, %d lost, %d repeated, %d waited\n", r.frames, r.lost, r.extra, r.waited);
    CHECK(r.waited > 50 && r.lost == 0 && r.extra == 0);

    r = run(20000, 20000, 26000, 26000);
    printf("50p, encoder too slow: %d frames, %d lost, %d repeated\n", r.frames, r.lost, r.extra);
    CHECK(r.lost > 100 && r.extra == 0);

    r = run(40000, 80000, 17000, 30000);
    printf("25p at 1/12 s: %d frames, %d lost, %d repeated\n", r.frames, r.lost, r.extra);
    CHECK(r.lost == 0 && r.extra == r.frames - 1);

    printf(failed ? "FAILED\n" : "ok\n");
    return failed;
}
