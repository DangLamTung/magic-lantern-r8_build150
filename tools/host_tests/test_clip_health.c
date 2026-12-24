/* Host test for modules/raw_video/mlv_lite/clip_health.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_clip_health.c && /tmp/t
 */
#include <stdio.h>
#include "../../modules/raw_video/mlv_lite/clip_health.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

int main(void)
{
    struct clip_health h;
    int t0 = 100000;

    /* lens moves for 30 s, then stands still; display off at 60 s; one event at 40 s */
    clip_health_start(&h, t0);
    CHECK(h.moved_ms == -1 && h.event_ms == -1 && h.display_off_ms == -1);
    for (int t = 0; t < 100000; t += 200)
    {
        clip_health_sample(&h, t0 + t, 700 + (t < 30000 ? t : 30000), t < 60000);
        if (t == 40000) clip_health_event(&h, t0 + t);
    }
    CHECK(h.moves[0] == 24 && h.moves[5] == 25 && h.moves[6] == 1 && h.moves[7] == 0);
    CHECK(h.moved_ms == 30000 && h.display_off_ms == 60000);
    CHECK(h.events == 1 && h.event_ms == 40000 && h.pos == 30700);

    /* a clip longer than the table; the next clip starts clean, its first sample is no move */
    clip_health_sample(&h, t0 + 3600000, 1, 1);
    CHECK(h.moves[HEALTH_PERIODS - 1] == 1);
    clip_health_start(&h, t0);
    clip_health_sample(&h, t0, 5, 1);
    CHECK(h.moves[0] == 0 && h.moved_ms == -1 && h.events == 0);

    printf(failed ? "FAILED\n" : "ok\n");
    return failed;
}
