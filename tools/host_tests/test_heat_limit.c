/* Host test for modules/heatlim/heat_calc.h, with the values read from an EOS R8.
 *
 *   cc -Wall -Wextra -Werror -o /tmp/test_heat_limit tools/host_tests/test_heat_limit.c && /tmp/test_heat_limit
 *   /tmp/test_heat_limit <raise in 1/16 C> <0x94 bytes as hex>    prints the structure after heat_apply()
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../modules/heatlim/heat_calc.h"

#define N HEAT_NONE

static struct heat_state camera(void)
{
    struct heat_state s = {
        .device_limit = { 1552, 1552, 1552, 1352, 1092, 1268 },
        .rise_idle    = { N, N, 406, N, 360, N },
        .rise_movie   = { N, N, 398, N, 352, N },
        .rise_4k_hfr  = { N, N, 390, N, 300, N },
        .device_scale = 256, .cover_scale = 256,
        .now = { 575, 451, 511, 554, 422, 602 },
        .movie = 1, .outside = 387, .table = 1,
        .limit_idle   = { N, N, 793, N, 747, N },
        .limit_movie  = { N, N, 785, N, 739, N },
        .limit_4k_hfr = { N, N, 777, N, 687, N },
    };
    return s;
}

static int apply_hex(int raise, const char *hex)
{
    struct heat_state s;
    uint8_t *b = (uint8_t *) &s;
    for (size_t i = 0; i < sizeof(s); i++)
    {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return 2;
        b[i] = v;
    }
    if (!heat_state_ok(&s) || heat_apply(&s, raise, 0) < 0) return 3;
    for (size_t i = 0; i < sizeof(s); i++) printf("%02x", b[i]);
    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3) return apply_hex(atoi(argv[1]), argv[2]);

    struct heat_state stock = camera(), s = stock;
    assert(heat_state_ok(&s));
    assert(heat_left(&s, 0) == 265);                                /* 16.6 C, as the camera said */

    s.now[3] = HEAT_C(65);
    assert(heat_left(&s, 0) == 265);                                /* 66 C counts only outside movie mode */
    s.movie = 0;
    assert(heat_left(&s, 0) == HEAT_C(1));
    s = stock;

    /* Canon's preset changes nothing */
    assert(heat_apply(&s, 0, 0) == 0 && !memcmp(&s, &stock, sizeof(s)));

    /* raised, repeated, changed and back to Canon: nothing adds up */
    int previous = 0;
    static const int order[] = { 3, 3, 6, 10, 10, 3, 10, 0, 6, 0 };
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++)
    {
        int raise = HEAT_C(order[i]);
        assert(heat_apply(&s, raise, previous) >= 0);
        assert(heat_apply(&s, raise, raise) == 0);
        assert(s.limit_4k_hfr[4] == 687 + raise && s.limit_4k_hfr[2] == 777 + raise);
        assert(heat_left(&s, raise) == 265 + raise);
        assert(!memcmp(s.device_limit, stock.device_limit, sizeof(s.device_limit)));
        previous = raise;
    }
    assert(!memcmp(&s, &stock, sizeof(s)));

    /* every outside temperature and raise: never below Canon's limit, never within the margin unless Canon is there itself */
    for (int outside = HEAT_C(-20); outside <= HEAT_C(60); outside++)
        for (int raise = 0; raise <= HEAT_C(40); raise += 8)
            for (int i = 0; i < HEAT_CHANNELS; i++)
            {
                int canon = heat_canon_limit(outside, stock.rise_4k_hfr[i]), device = stock.device_limit[i];
                int limit = heat_limit(canon, device, raise);
                if (!raise || canon == N) { assert(limit == canon); continue; }
                assert(limit <= device - HEAT_DEVICE_MARGIN || limit == canon);
                assert(limit <= HEAT_COVER_MAX || limit == canon);
                assert(limit >= canon && limit <= canon + HEAT_MAX_RAISE);
            }

    /* a value from somebody else: nothing is written */
    s = stock;
    s.limit_movie[2] = 900;
    struct heat_state foreign = s;
    assert(heat_apply(&s, HEAT_C(6), 0) == -1 && !memcmp(&s, &foreign, sizeof(s)));

    /* not measured yet, or not this structure */
    s = stock; s.outside = N; assert(!heat_state_ok(&s));
    s = stock; s.ignore_cover = 1; assert(!heat_state_ok(&s));
    s = stock; s.device_limit[0] = 0; assert(!heat_state_ok(&s));
    memset(&s, 0, sizeof(s)); assert(!heat_state_ok(&s));

    /* what the display shows: the sensor closest to its limit */
    s = stock;
    assert(heat_nearest(&s, 0).now == 422 && heat_nearest(&s, 0).limit == 687);
    s.now[3] = HEAT_C(84);
    assert(heat_nearest(&s, HEAT_C(10)).limit == 1352 && heat_left(&s, HEAT_C(10)) == HEAT_C(0.5));

    /* warning levels, without flicker around the thresholds */
    assert(heat_level(HEAT_C(5) + 1, 0) == 0 && heat_level(HEAT_C(5), 0) == 1 && heat_level(HEAT_C(2), 1) == 2);
    assert(heat_level(HEAT_C(5) + 8, 1) == 1 && heat_level(HEAT_C(6), 1) == 0 && heat_level(HEAT_C(2) + 8, 2) == 2 && heat_level(HEAT_C(3), 2) == 1);
    assert(heat_level(HEAT_C(-1), 0) == 2);

    /* menu steps: no jump from one end to the other, no step down that switches the camera off */
    assert(heat_step(0, -1, 3, HEAT_C(9)) == 0 && heat_step(3, 1, 3, HEAT_C(9)) == 3);
    assert(heat_step(0, 1, 3, 0) == 1 && heat_step(2, -1, 3, 1) == 1 && heat_step(2, -1, 3, 0) == 2);

    printf("heat limit: ok\n");
    return 0;
}
