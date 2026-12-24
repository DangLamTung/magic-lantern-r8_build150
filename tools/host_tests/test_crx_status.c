/* Host test for modules/raw_video/mlv_lite/crx_status.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_status.c && /tmp/t
 */
#include <stdio.h>
#include <string.h>
#include "../../modules/raw_video/mlv_lite/crx_status.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

static int text(int step, const char * expected)
{
    char out[8];
    memset(out, 'x', sizeof(out));
    crx_step_text(step, out);
    return !strcmp(out, expected);
}

int main(void)
{
    CHECK(text(CRX_STEP_IDLE, "-") && text(CRX_STEP_ENCODE, "E") && text(CRX_STEP_STORE, "S"));
    CHECK(text(CRX_STEP_COPY, "C0") && text(CRX_STEP_COPY + 9, "C9") && text(CRX_STEP_COPY + 82, "C82"));
    CHECK(!strcmp(rec_step_name[REC_STEP_LOG], "log") && !strcmp(rec_step_name[REC_STEP_WRITE], "WRITE"));

    /* 25p with a slow frame: fine. Idle for a minute: fine. The next clip gets the full time. */
    struct crx_watch w = { 0, 0 };
    int now = 5000, done = 0;
    for (int i = 0; i < 300; i++, now += 200) CHECK(!crx_watch_stuck(&w, 0, done, now));
    for (int i = 0; i < 300; i++, now += 200) CHECK(!crx_watch_stuck(&w, 1, done += 5, now));
    int since = now - 200;
    for (; now <= since + CRX_STUCK_MS; now += 200) CHECK(!crx_watch_stuck(&w, 1, done, now));
    CHECK(crx_watch_stuck(&w, 1, done, since + CRX_STUCK_MS + 1));
    CHECK(!crx_watch_stuck(&w, 0, done, now) && !crx_watch_stuck(&w, 1, done, now + 200));

    /* 10 s at 50 MiB/s, then 10 s at 25; a clip longer than the table */
    struct write_log l;
    memset(&l, 0, sizeof(l));
    l.start_ms = 1000;
    for (int t = 0; t < 10000; t += 500) write_log_add(&l, 1000 + t, 1500 + t, 25600, 0);
    for (int t = 10000; t < 20000; t += 1000) write_log_add(&l, 1000 + t, 2000 + t, 25600, 1);
    CHECK(write_log_speed(l.kb[0], l.ms[0]) == 500 && write_log_speed(l.kb[1], l.ms[1]) == 500);
    CHECK(write_log_speed(l.kb[2], l.ms[2]) == 250 && l.kb[4] == 0);
    CHECK(write_log_speed(l.mem_kb[0], l.mem_ms[0]) == 500 && write_log_speed(l.mem_kb[1], l.mem_ms[1]) == 250);
    CHECK(l.slowest_ms == 1000 && l.slowest_at == 10000 && write_log_speed(100, 0) == 0);
    write_log_add(&l, 1000 + 3600000, 1000 + 3600700, 1000, 0);
    CHECK(l.ms[WRITE_LOG_PERIODS - 1] == 700);
    CHECK(write_log_speed(0x7FFFFFFF, 1000) > 0);

    printf(failed ? "FAILED\n" : "ok\n");
    return failed;
}
