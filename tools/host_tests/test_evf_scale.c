#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define ML_W          720
#define ML_H          480
#define DISPLAY_EVF_W 1024
#define DISPLAY_EVF_H 682

int main(void)
{
    uint16_t evf_x_map[DISPLAY_EVF_W];
    for (int x = 0; x < DISPLAY_EVF_W; x++)
    {
        evf_x_map[x] = (uint16_t)((x * ML_W) / DISPLAY_EVF_W);
    }

    assert(evf_x_map[0] == 0);
    assert(evf_x_map[DISPLAY_EVF_W - 1] == ML_W - 1);
    for (int x = 0; x < DISPLAY_EVF_W; x++)
    {
        assert(evf_x_map[x] < ML_W);
        if (x > 0)
        {
            assert(evf_x_map[x] >= evf_x_map[x - 1]);
            assert(evf_x_map[x] - evf_x_map[x - 1] <= 1);
        }
    }

    int prev_y = 0;
    for (int y = 0; y < DISPLAY_EVF_H; y++)
    {
        int sy = (y * ML_H) / DISPLAY_EVF_H;
        assert(sy >= 0 && sy < ML_H);
        assert(sy >= prev_y);
        assert(sy - prev_y <= 1);
        prev_y = sy;
    }
    assert(((0 * ML_H) / DISPLAY_EVF_H) == 0);
    assert((((DISPLAY_EVF_H - 1) * ML_H) / DISPLAY_EVF_H) == ML_H - 1);

    printf("test_evf_scale: PASS (720x480 -> %dx%d exact bounds & monotonic)\n",
           DISPLAY_EVF_W, DISPLAY_EVF_H);
    return 0;
}
