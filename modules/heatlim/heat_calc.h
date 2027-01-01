/* Canon's heat limits on the R8 (firmware 1.5.0) and the raised ones. No camera calls, so tools/host_tests can use it. */
#ifndef _heat_calc_h_
#define _heat_calc_h_

#include <stdint.h>

#define HEAT_CHANNELS   6
#define HEAT_NONE       0x7FFF
#define HEAT_C(degrees) ((degrees) * 16)

/* A raised housing limit stays this far below Canon's limit for the electronics of the same sensor. */
#define HEAT_DEVICE_MARGIN HEAT_C(10)
#define HEAT_MAX_RAISE     HEAT_C(10)

/* A raised housing limit ends here. Canon's grows with the outside temperature, which reads too high after a warm start. */
#define HEAT_COVER_MAX     HEAT_C(60)

/* Outside movie mode Canon also stops at this limit of sensor 3 (0xE02FDF72, status 5). Not changed, only shown. */
#define HEAT_MAIN_SENSOR   3
#define HEAT_MAIN_LIMIT    HEAT_C(66)

/* The structure at *(0x61DC), 0x94 bytes, all temperatures in 1/16 degree C.
 * cover_rise: allowed rise of the housing over the outside temperature, measured once after power-on.
 * cover_limit: the sum of both (ROM 0xE02FE1F0). Which of the three tables counts depends on size and frame rate (0xE02FE338). */
struct heat_state
{
    uint32_t log_class;
    int16_t device_limit[HEAT_CHANNELS];        /* 04 */
    int16_t unknown_10[HEAT_CHANNELS + 1];      /* 10 */
    int16_t rise_idle[HEAT_CHANNELS];           /* 1E */
    int16_t rise_movie[HEAT_CHANNELS];          /* 2A */
    int16_t rise_4k_hfr[HEAT_CHANNELS];         /* 36 */
    int16_t device_scale, cover_scale;          /* 42, 0x100 = 1 */
    int16_t now[HEAT_CHANNELS];                 /* 46 */
    int16_t unknown_52;
    uint32_t movie;                             /* 54 */
    int16_t outside;                            /* 58 */
    int16_t limit_idle[HEAT_CHANNELS];          /* 5A */
    int16_t limit_movie[HEAT_CHANNELS];         /* 66 */
    int16_t unknown_72;
    uint32_t ignore_cover;                      /* 74, always 0 on the R8 (0xE02F79F4) */
    uint32_t unknown_78, unknown_7c;
    int16_t limit_4k_hfr[HEAT_CHANNELS];        /* 80 */
    uint32_t table;                             /* 8C: 0 idle, 1 4K at 50/60p, 2 movie */
    int16_t device_left, cover_left;            /* 90, 92 */
};
_Static_assert(sizeof(struct heat_state) == 0x94, "heat_state");

/* Canon's own limit, as 0xE02FE1F0 and 0xE02FE2F4 calculate it */
static inline int heat_canon_limit(int outside, int rise)
{
    int sum = outside + rise;
    return sum < 0 ? 0 : sum > HEAT_NONE ? HEAT_NONE : sum;
}

/* raise = 0 gives Canon's value. Never below Canon's limit, and at most 60 C and the margin below the limit of the electronics.
 * Sensors without a housing limit keep only Canon's limit for the electronics: a lower one there ended a 6016x3400 50p
 * recording before Canon's housing limit did. */
static inline int heat_limit(int canon, int device, int raise)
{
    int ceiling = device - HEAT_DEVICE_MARGIN;
    if (raise <= 0 || canon == HEAT_NONE) return canon;
    if (raise > HEAT_MAX_RAISE) raise = HEAT_MAX_RAISE;
    if (ceiling > HEAT_COVER_MAX) ceiling = HEAT_COVER_MAX;
    if (canon + raise <= ceiling) return canon + raise;
    return ceiling > canon ? ceiling : canon;
}

/* Only the values expected on a working camera: limits, scales, and a measured outside temperature */
static inline int heat_state_ok(const volatile struct heat_state *s)
{
    if (s->device_scale != 0x100 || s->cover_scale != 0x100 || s->ignore_cover || s->table > 2) return 0;
    if (s->outside < HEAT_C(-20) || s->outside > HEAT_C(60)) return 0;
    for (int i = 0; i < HEAT_CHANNELS; i++)
    {
        if (s->device_limit[i] < HEAT_C(50) || s->device_limit[i] > HEAT_C(110)) return 0;
        if (s->now[i] < HEAT_C(-30) || s->now[i] > HEAT_C(120)) return 0;
    }
    return 1;
}

/* The sensor closest to the limit where the camera switches off, for the table in use. raise = 0 is Canon's own limit. */
struct heat_nearest { int now, limit; };

static inline struct heat_nearest heat_nearest(const volatile struct heat_state *s, int raise)
{
    const volatile int16_t *rise = s->table == 0 ? s->rise_idle : s->table == 1 ? s->rise_4k_hfr : s->rise_movie;
    struct heat_nearest n = { s->now[HEAT_MAIN_SENSOR], s->movie ? HEAT_NONE : HEAT_MAIN_LIMIT };
    for (int i = 0; i < HEAT_CHANNELS; i++)
    {
        int limit = heat_limit(heat_canon_limit(s->outside, rise[i]), s->device_limit[i], raise);
        if (s->device_limit[i] < limit) limit = s->device_limit[i];
        if (limit - s->now[i] < n.limit - n.now) n = (struct heat_nearest) { s->now[i], limit };
    }
    return n;
}

static inline int heat_left(const volatile struct heat_state *s, int raise)
{
    struct heat_nearest n = heat_nearest(s, raise);
    return n.limit - n.now;
}

/* 0 = fine, 1 = warm, 2 = about to switch off. Falls back only 1 C above the threshold, so the display does not flicker. */
#define HEAT_WARM HEAT_C(5)
#define HEAT_HOT  HEAT_C(2)

static inline int heat_level(int left, int previous)
{
    if (left <= HEAT_HOT  || (previous == 2 && left < HEAT_HOT + HEAT_C(1))) return 2;
    if (left <= HEAT_WARM || (previous >= 1 && left < HEAT_WARM + HEAT_C(1))) return 1;
    return 0;
}

/* The preset after one step in the menu. It stops at both ends, and a step down stays where it is
 * when the camera is already too hot for the lower limit and would switch off at once. */
static inline int heat_step(int preset, int delta, int last, int left_after)
{
    int next = preset + (delta > 0 ? 1 : -1);
    if (next < 0 || next > last) return preset;
    if (next < preset && left_after <= 0) return preset;
    return next;
}

/* Writes the housing limits for this raise. Always calculated from Canon's numbers, so nothing adds up over time.
 * Returns the number of changed values, or -1 and writes nothing when a limit is neither Canon's nor one of ours. */
static inline int heat_apply(volatile struct heat_state *s, int raise, int previous)
{
    int changed = 0;
    for (int write = 0; write < 2; write++)
    {
        for (int t = 0; t < 3; t++)
        {
            const volatile int16_t *rise = t == 0 ? s->rise_idle : t == 1 ? s->rise_4k_hfr : s->rise_movie;
            volatile int16_t *limit = t == 0 ? s->limit_idle : t == 1 ? s->limit_4k_hfr : s->limit_movie;
            for (int i = 0; i < HEAT_CHANNELS; i++)
            {
                int canon = heat_canon_limit(s->outside, rise[i]);
                int want = heat_limit(canon, s->device_limit[i], raise);
                int now = limit[i];
                if (!write)
                {
                    if (now != canon && now != want && now != heat_limit(canon, s->device_limit[i], previous)) return -1;
                }
                else if (now != want)
                {
                    limit[i] = want;
                    changed++;
                }
            }
        }
    }
    return changed;
}

#endif
