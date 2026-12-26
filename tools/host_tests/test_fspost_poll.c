/* Host tests for fspost F2/F3 fixes (real r8_fio.h + fspost_poll.h helpers).
 * Compile with: gcc -Wall -Wextra -Werror -fsanitize=address,undefined
 */
#define R8_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../modules/r8_common/r8_fio.h"
#include "../../modules/fspost/fspost_poll.h"

struct mock_entry {
    const char *dir;
    const char *name;
    uint32_t ts;
    int is_dir;
};

struct mock_fs {
    struct mock_entry entries[64];
    int count;
    int scan_calls;
};

static void fs_reset(struct mock_fs *fs)
{
    memset(fs, 0, sizeof(*fs));
}

static void fs_add(struct mock_fs *fs, const char *dir, const char *name,
                   uint32_t ts, int is_dir)
{
    assert(fs->count < 64);
    struct mock_entry *e = &fs->entries[fs->count++];
    e->dir = dir;
    e->name = name;
    e->ts = ts;
    e->is_dir = is_dir;
}

static const char *fs_latest_dir(const struct mock_fs *fs)
{
    const char *best_dir = "B:/DCIM/100CANON";
    int best_num = -1;
    for (int i = 0; i < fs->count; i++) {
        const char *d = fs->entries[i].dir;
        if (!d) continue;
        const char *s = strstr(d, "/DCIM/");
        if (!s) continue;
        s += 6;
        if (s[0] >= '1' && s[0] <= '9' &&
            s[1] >= '0' && s[1] <= '9' &&
            s[2] >= '0' && s[2] <= '9') {
            int num = (s[0] - '0') * 100 + (s[1] - '0') * 10 + (s[2] - '0');
            if (num > best_num) {
                best_num = num;
                best_dir = d;
            }
        }
    }
    return best_dir;
}

static int mock_find_latest_jpg(void *ctx, char *out, size_t cap, uint32_t *out_ts)
{
    struct mock_fs *fs = (struct mock_fs *)ctx;
    fs->scan_calls++;
    const char *dir = fs_latest_dir(fs);
    struct r8_dcim_best best;
    r8_dcim_best_init(&best);
    for (int i = 0; i < fs->count; i++) {
        struct mock_entry *e = &fs->entries[i];
        if (strcmp(e->dir, dir) != 0) continue;
        r8_dcim_best_consider(&best, e->name, e->ts, e->is_dir, ".JPG", "XP_");
    }
    if (!best.name[0]) return -2;
    fp_poll_copy_name(out, cap, best.name);
    if (out_ts) *out_ts = best.ts;
    return 0;
}

static void trigger_shot(struct fp_poll_state *st, uint32_t now)
{
    st->shot_ms = now;
    st->shot_pending = 1;
    st->logged_defer = 0;
}

static void test_case_jpg_before_first_poll(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));

    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0100.JPG", 100, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "XP_0100.JPG", 101, 0);

    /* First safe idle tick adopts baseline before any shot. */
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    assert(strcmp(st.last_seen, "IMG_0100.JPG") == 0);
    assert(st.last_seen_ts == 100);

    /* First photo after power-on is already on the card before the first poll. */
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0101.JPG", 110, 0);
    trigger_shot(&st, 1200);
    assert(fp_poll_step(&st, 1200, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0101.JPG") == 0);

    /* Must not trigger a second time for the same photo. */
    assert(fp_poll_step(&st, 2000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    printf("[PASS] test_case_jpg_before_first_poll\n");
}

static void test_case_jpg_after_first_poll_with_xp(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));

    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0102.JPG", 100, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "XP_0102.JPG", 105, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    assert(strcmp(st.last_seen, "IMG_0102.JPG") == 0);

    /* Shot fired, but new JPG is not flushed to SD yet; newer XP_0102.JPG is present. */
    trigger_shot(&st, 2000);
    assert(fp_poll_step(&st, 2000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(strcmp(st.last_seen, "IMG_0102.JPG") == 0);
    assert(st.shot_pending == 1);

    /* New JPG lands before the next 400 ms poll. */
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0104.JPG", 110, 0);
    assert(fp_poll_step(&st, 2399, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(fp_poll_step(&st, 2400, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0104.JPG") == 0);
    assert(st.shot_pending == 0);
    printf("[PASS] test_case_jpg_after_first_poll_with_xp\n");
}

static void test_case_manual_skips_xp_and_allows_custom_prefix(void)
{
    struct mock_fs fs;
    char out[32];
    uint32_t ts = 0;
    fs_reset(&fs);

    fs_add(&fs, "B:/DCIM/100CANON", "XP_9999.JPG", 9999, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "xp_0500.jpg", 9998, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0104.JPG", 200, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "ABCD0105.JPG", 205, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "ABCD0106.CR3", 300, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "DIR_0999.JPG", 9999, 1);

    assert(mock_find_latest_jpg(&fs, out, sizeof(out), &ts) == 0);
    assert(strcmp(out, "ABCD0105.JPG") == 0);
    assert(ts == 205);
    printf("[PASS] test_case_manual_skips_xp_and_allows_custom_prefix\n");
}

static void test_case_five_photos_in_a_row(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];
    static const char *const imgs[5] = {
        "IMG_0101.JPG", "IMG_0102.JPG", "IMG_0103.JPG", "IMG_0104.JPG", "IMG_0105.JPG"
    };
    static const char *const xps[5] = {
        "XP_0101.JPG", "XP_0102.JPG", "XP_0103.JPG", "XP_0104.JPG", "XP_0105.JPG"
    };
    int seen[5] = {0};

    fs_reset(&fs);
    memset(&st, 0, sizeof(st));
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0100.JPG", 100, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "XP_0100.JPG", 101, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);

    uint32_t t = 2000;
    for (int i = 0; i < 5; i++) {
        trigger_shot(&st, t);
        /* First poll before file lands. */
        assert(fp_poll_step(&st, t, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
        t += 400;
        fs_add(&fs, "B:/DCIM/100CANON", imgs[i], (uint32_t)(110 + i * 10), 0);
        assert(fp_poll_step(&st, t, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
        assert(strncmp(out, "XP_", 3) != 0);
        assert(strcmp(out, imgs[i]) == 0);
        seen[i]++;
        /* Simulate fspost writing XP_ output right after processing. */
        fs_add(&fs, "B:/DCIM/100CANON", xps[i], (uint32_t)(112 + i * 10), 0);
        t += 400;
        assert(fp_poll_step(&st, t, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
        t += 400;
    }
    for (int i = 0; i < 5; i++) {
        assert(seen[i] == 1);
    }
    printf("[PASS] test_case_five_photos_in_a_row\n");
}

static void test_case_rollover_9999_to_0001(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];

    /* Same directory rollover (timestamp advances). */
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_9999.JPG", 1000, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "XP_9999.JPG", 1001, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    assert(strcmp(st.last_seen, "IMG_9999.JPG") == 0);

    trigger_shot(&st, 2000);
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0001.JPG", 1002, 0);
    assert(fp_poll_step(&st, 2000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0001.JPG") == 0);

    /* Next folder rollover (100CANON -> 101CANON) even if FAT timestamp matches. */
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_9999.JPG", 1000, 0);
    fs_add(&fs, "B:/DCIM/100CANON", "XP_9999.JPG", 1001, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);

    trigger_shot(&st, 2000);
    fs_add(&fs, "B:/DCIM/101CANON", "IMG_0001.JPG", 1000, 0);
    assert(fp_poll_step(&st, 2000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0001.JPG") == 0);

    /* Rollover while same-dir timestamp happens to be equal (ts==1000): r8_dcim_is_newer returns 1 on name change. */
    assert(r8_dcim_is_newer("IMG_0001.JPG", 1000, "IMG_9999.JPG", 1000) == 1);
    assert(r8_dcim_is_newer("IMG_9999.JPG", 1000, "IMG_9999.JPG", 1000) == 0);
    assert(r8_dcim_is_newer("IMG_0001.JPG", 999, "IMG_9999.JPG", 1000) == 0);
    printf("[PASS] test_case_rollover_9999_to_0001\n");
}

static void test_case_empty_card_and_defer(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];

    fs_reset(&fs);
    memset(&st, 0, sizeof(st));

    /* Recording or LiveView must defer baseline with ZERO SD calls. */
    assert(fp_poll_step(&st, 500, 1, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(fp_poll_step(&st, 600, 0, 1, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(fs.scan_calls == 0);

    /* Idle on empty card adopts empty baseline once. */
    assert(fp_poll_step(&st, 700, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    assert(st.seen_init == 1 && st.last_seen[0] == '\0');
    assert(fs.scan_calls == 1);

    /* Subsequent idle ticks without shot perform zero SD calls. */
    assert(fp_poll_step(&st, 800, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(fs.scan_calls == 1);

    /* First shot on empty card is processed once. */
    trigger_shot(&st, 900);
    assert(fp_poll_step(&st, 900, 0, 1, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    assert(fs.scan_calls == 1);
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0001.JPG", 50, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0001.JPG") == 0);
    printf("[PASS] test_case_empty_card_and_defer\n");
}

/* LiveView stays on from power-on until the first photo: the baseline is taken after it. */
static void test_case_first_photo_before_baseline(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0100.JPG", 100, 0);
    assert(fp_poll_step(&st, 1000, 0, 1, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_NONE);
    trigger_shot(&st, 2000);
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0101.JPG", 110, 0);
    st.cur_file_number = 101;
    assert(fp_poll_step(&st, 2100, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    assert(strcmp(out, "IMG_0101.JPG") == 0 && !st.shot_pending);

    /* RAW-only shot: the newest JPG is an old one and must not be processed. */
    memset(&st, 0, sizeof(st));
    trigger_shot(&st, 3000);
    st.cur_file_number = 102;
    assert(fp_poll_step(&st, 3100, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    printf("[PASS] test_case_first_photo_before_baseline\n");
}

/* A photo taken while the previous one was processed for over 5 s. */
static void test_case_photo_during_processing(void)
{
    struct mock_fs fs;
    struct fp_poll_state st;
    char out[32];
    fs_reset(&fs);
    memset(&st, 0, sizeof(st));
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0100.JPG", 100, 0);
    assert(fp_poll_step(&st, 1000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_BASELINE);
    trigger_shot(&st, 2000);
    fs_add(&fs, "B:/DCIM/100CANON", "IMG_0101.JPG", 110, 0);
    assert(fp_poll_step(&st, 9000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TRIGGER);
    trigger_shot(&st, 10000);
    assert(fp_poll_step(&st, 16000, 0, 0, 0, mock_find_latest_jpg, &fs, out, sizeof(out)) == FP_POLL_TIMEOUT);
    printf("[PASS] test_case_photo_during_processing\n");
}

int main(void)
{
    test_case_jpg_before_first_poll();
    test_case_jpg_after_first_poll_with_xp();
    test_case_manual_skips_xp_and_allows_custom_prefix();
    test_case_five_photos_in_a_row();
    test_case_rollover_9999_to_0001();
    test_case_empty_card_and_defer();
    test_case_first_photo_before_baseline();
    test_case_photo_during_processing();
    printf("ALL fspost_poll TESTS PASSED\n");
    return 0;
}
