#ifndef _clip_health_h_
#define _clip_health_h_

/** Is the rest of the camera still alive during a clip?
 *
 * In two CRM clips on the R8 the recording went on while the autofocus had stopped, and the
 * camera did not respond afterwards. The clip log could not tell when that happened. This
 * notes over the clip when the lens moved, when the last button event arrived, and whether
 * Canon switched the display off. No camera calls in here.
 */

#include <stdint.h>
#include <string.h>

#define HEALTH_PERIOD_MS    5000
#define HEALTH_PERIODS      36      /* the last one holds all the rest */

struct clip_health
{
    int start_ms;
    int pos;                            /* last known focus position */
    int samples;
    uint16_t moves[HEALTH_PERIODS];     /* samples with another position than the one before */
    int moved_ms;                       /* since the start of the clip, -1: never */
    volatile int events, event_ms;      /* from GuiMainTask */
    int display_off_ms;                 /* first time, -1: never */
};

static inline void clip_health_start(struct clip_health * h, int now)
{
    memset(h, 0, sizeof(*h));
    h->start_ms = now;
    h->moved_ms = h->event_ms = h->display_off_ms = -1;
}

static inline void clip_health_sample(struct clip_health * h, int now, int pos, int display_on)
{
    int t = now - h->start_ms;
    int i = t / HEALTH_PERIOD_MS;
    if (i < 0) i = 0;
    if (i >= HEALTH_PERIODS) i = HEALTH_PERIODS - 1;
    if (h->samples++ && pos != h->pos)
    {
        h->moves[i]++;
        h->moved_ms = t;
    }
    h->pos = pos;
    if (!display_on && h->display_off_ms < 0) h->display_off_ms = t;
}

static inline void clip_health_event(struct clip_health * h, int now)
{
    h->event_ms = now - h->start_ms;
    h->events++;
}

#endif /* _clip_health_h_ */
