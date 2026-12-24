/* Host test for modules/raw_video/mlv_lite/crx_sync.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_sync.c && /tmp/t
 *
 * Simulates the RAW DMA (one frame per period, 30 ms long), Canon's address update once
 * per frame, before or after the end of the previous frame, and compress_task. A frame
 * that is not reported as torn must be the right one, and nobody may have written to
 * its buffer while it was in work.
 */
#include <stdio.h>
#include <stdlib.h>
#include "../../modules/raw_video/mlv_lite/crx_sync.h"

#define READOUT 300         /* all times in 0.1 ms */

static struct crx_sync s;
static volatile uint32_t word[3];
static int first[3], last_row[3];   /* frame number at the top and at the bottom */

static int quiet;

static void run(const char *name, int n, int period, int update_at, int work, int jitter,
                int want_all, int lose)
{
    int base = 0, programmed = 0, cur = 0;
    int left = 0, buf = -1, frame = 0, wrong = 0, good = 0, torn = 0;
    unsigned seq = 0;

    srand(1);
    for (int i = 0; i < 3; i++) { word[i] = 0; first[i] = last_row[i] = -1; s.mark[i] = &word[i]; }
    crx_sync_init(&s, n, 0);

    for (int t = 0; t < 2000 * period; t++)
    {
        int f = t / period, at = t % period;
        int lost = lose && f % lose == 5;

        if (at == update_at) programmed = base;         /* Canon, every frame */
        if (at == 0) { cur = programmed; if (!lost) first[cur] = f; }
        if (at == READOUT && !lost)
        {
            last_row[cur] = f;
            word[cur] = 0x01000000 + f;
            int done = crx_sync_frame_done(&s, f > 2);
            base = s.target;
            if (done >= 0)
            {
                buf = done; frame = f; seq = s.busy_seq;
                left = work + (jitter && rand() % 10 == 0 ? rand() % jitter : 0) + 1;
                if (done != cur || seq != s.seq) wrong++;
            }
        }
        if (left && --left == 0)
        {
            int intact = first[buf] == frame && last_row[buf] == frame;
            if (s.torn) torn++;
            else if (intact) good++;
            else wrong++;
            s.busy = -1;
        }
    }

    /* two buffers are not enough if the address is used one frame later and the work is
     * longer than a frame: then all frames may be torn, but they must say so */
    int hopeless = n == 2 && update_at < READOUT && work >= period;
    int failed = wrong || (!good && !hopeless) || (want_all && good + (lose ? 3 * (2000 / lose) : 0) < 1996);

    if (!quiet || failed) printf("%-44s good %4d torn %3d dropped %4d missed %3d, now %4d next %4d, wrong %d\n",
           name, good, torn, s.dropped, s.missed, s.now, s.next, wrong);
    if (failed) { printf("FAILED\n"); exit(1); }
}

int main(void)
{
    /* update_at 200: before the end of the previous frame; 350: after it */
    for (int n = 2; n <= 3; n++)
    {
        printf("%d buffers\n", n);
        run("25p, late update",                     n, 400, 350,  50,   0, 1, 0);
        run("25p, early update",                    n, 400, 200,  50,   0, 1, 0);
        run("25p, early update, 35 ms work",        n, 400, 200, 350,   0, 1, 0);
        run("25p, late update, 35 ms work",         n, 400, 350, 350,   0, 1, 0);
        run("25p, early update, sometimes too slow",n, 400, 200, 200, 900, 0, 0);
        run("25p, late update, sometimes too slow", n, 400, 350, 200, 900, 0, 0);
        run("25p, early update, always too slow",   n, 400, 200, 450,   0, 0, 0);
        run("25p, late update, always too slow",    n, 400, 350, 450,   0, 0, 0);
        run("30p, early update",                    n, 333, 100, 250, 200, 0, 0);
        run("lost frames, early update",            n, 400, 200,  50,   0, 1, 40);
        run("lost frames, late update",             n, 400, 350,  50,   0, 1, 40);
        quiet = 1;
        for (int w = 300; w < 900; w += 7)
        {
            run("early update, 30 to 90 ms work",   n, 400, 200, w, 0, 0, 0);
            run("late update, 30 to 90 ms work",    n, 400, 350, w, 0, 0, 0);
        }
        quiet = 0;
    }
    printf("ok\n");
    return 0;
}
