/* Pure polling state machine for fspost auto-after-shot (shared with host tests). */
#ifndef _FSPOST_POLL_H_
#define _FSPOST_POLL_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../r8_common/r8_fio.h"

enum fp_poll_action {
    FP_POLL_NONE = 0,
    FP_POLL_BASELINE = 1,
    FP_POLL_TIMEOUT = 2,
    FP_POLL_TRIGGER = 3,
};

struct fp_poll_state {
    char last_seen[32];
    uint32_t last_seen_ts;
    int seen_init;
    volatile int shot_pending;
    volatile uint32_t shot_ms;
    uint32_t last_poll_ms;
    int has_polled;
    int logged_defer;
    int cur_file_number;    /* Canon's number of the last file, 0 = unknown; set by the caller */
};

static inline void fp_poll_copy_name(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Advance auto-after-shot polling by one safe CBR tick.
 * - Baseline is adopted on the first safe idle tick BEFORE checking shot_pending,
 *   so the first photo taken after power-on is processed instead of becoming the
 *   baseline (MODULE_INIT stays zero-FIO).
 * - If a photo was taken before that tick (LiveView stayed on), the newest JPG is that
 *   photo when it has Canon's current file number, and it is processed.
 * - The card is always searched once before giving up, so a photo taken while another
 *   one was processed is not lost.
 * - Uses r8_dcim_is_newer() instead of lexicographic strcmp(), handling custom
 *   prefixes and 9999 -> 0001 rollover.
 */
static inline enum fp_poll_action fp_poll_step(
    struct fp_poll_state *st,
    uint32_t now,
    int recording,
    int lv,
    int lvrun,
    int (*find_latest)(void *ctx, char *out, size_t cap, uint32_t *out_ts),
    void *ctx,
    char *out_name,
    size_t out_cap)
{
    if (!st || !find_latest) return FP_POLL_NONE;

    if (!st->seen_init)
    {
        if (recording || (lv && !lvrun))
            return FP_POLL_NONE;
        char latest[32];
        uint32_t ts = 0;
        if (find_latest(ctx, latest, sizeof(latest), &ts) == 0)
        {
            fp_poll_copy_name(st->last_seen, sizeof(st->last_seen), latest);
            st->last_seen_ts = ts;
            if (st->shot_pending && st->cur_file_number > 0 &&
                r8_dcf_number(latest) == st->cur_file_number)
            {
                st->seen_init = 1;
                st->shot_pending = 0;
                fp_poll_copy_name(out_name, out_cap, latest);
                return FP_POLL_TRIGGER;
            }
        }
        else
        {
            st->last_seen[0] = '\0';
            st->last_seen_ts = 0;
        }
        st->seen_init = 1;
        return FP_POLL_BASELINE;
    }

    if (!st->shot_pending) return FP_POLL_NONE;
    if (recording || (lv && !lvrun))
    {
        /* Keep pending set and reset timeout window until safe. */
        st->shot_ms = now;
        st->logged_defer = 1;
        return FP_POLL_NONE;
    }
    if (st->has_polled && (uint32_t)(now - st->last_poll_ms) < 400u)
        return FP_POLL_NONE;
    st->last_poll_ms = now;
    st->has_polled = 1;

    char latest[32];
    uint32_t ts = 0;
    if (find_latest(ctx, latest, sizeof(latest), &ts) == 0 &&
        r8_dcim_is_newer(latest, ts, st->last_seen, st->last_seen_ts))
    {
        fp_poll_copy_name(st->last_seen, sizeof(st->last_seen), latest);
        st->last_seen_ts = ts;
        st->shot_pending = 0;
        fp_poll_copy_name(out_name, out_cap, latest);
        return FP_POLL_TRIGGER;
    }
    if ((uint32_t)(now - st->shot_ms) > 5000u)
    {
        st->shot_pending = 0;
        return FP_POLL_TIMEOUT;
    }
    return FP_POLL_NONE;
}

#endif /* _FSPOST_POLL_H_ */
