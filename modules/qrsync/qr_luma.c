#include "qr_luma.h"

#include <string.h>

#define COARSE_BINS 256
#define FINE_BINS 64

static void bump(uint16_t *count)
{
    if (*count != 65535u)
        (*count)++;
}

static uint16_t sample14(const uint8_t *row, int64_t x)
{
    int64_t bit = x * 14;
    int64_t byte = bit >> 3;
    int shift = (int) (bit & 7);
    uint32_t bits = (uint32_t) row[byte] | ((uint32_t) row[byte + 1] << 8);
    if (shift > 2)
        bits |= (uint32_t) row[byte + 2] << 16;
    return (uint16_t) ((bits >> shift) & 0x3fffu);
}

union histogram {
    uint16_t coarse[COARSE_BINS];
    uint16_t fine[2][FINE_BINS];
};

static int find_percentiles(const uint8_t *rows, int pitch, int x0, int step,
                            int dst_w, int dst_h, int *black_out, int *white_out)
{
    union histogram hist;
    memset(hist.coarse, 0, sizeof(hist.coarse));

    int64_t sampled = 0;
    unsigned phase = 0;
    for (int j = 0; j < dst_h; j++) {
        const uint8_t *row = rows + (int64_t) j * pitch;
        for (int i = 0; i < dst_w; i++) {
            if ((phase++ & 3u) != 0)
                continue;
            int64_t x = ((int64_t) x0 + (int64_t) i * step) | 1;
            uint16_t v = sample14(row, x);
            bump(&hist.coarse[v >> 6]);
            sampled++;
        }
    }

    int64_t low_need = (sampled + 99) / 100;
    int64_t high_need = sampled / 100 + 1;
    int low_bin = 0, high_bin = COARSE_BINS - 1;
    int64_t low_below = 0, high_above = 0;
    for (int64_t acc = 0; low_bin < COARSE_BINS; low_bin++) {
        if (acc + hist.coarse[low_bin] >= low_need)
            break;
        acc += hist.coarse[low_bin];
        low_below = acc;
    }
    for (int64_t acc = 0; high_bin >= 0; high_bin--) {
        if (acc + hist.coarse[high_bin] >= high_need)
            break;
        acc += hist.coarse[high_bin];
        high_above = acc;
    }
    if (low_bin >= COARSE_BINS || high_bin < 0 || low_bin == high_bin)
        return 0;

    memset(hist.fine, 0, sizeof(hist.fine));
    phase = 0;
    for (int j = 0; j < dst_h; j++) {
        const uint8_t *row = rows + (int64_t) j * pitch;
        for (int i = 0; i < dst_w; i++) {
            if ((phase++ & 3u) != 0)
                continue;
            int64_t x = ((int64_t) x0 + (int64_t) i * step) | 1;
            uint16_t v = sample14(row, x);
            int bin = v >> 6;
            if (bin == low_bin)
                bump(&hist.fine[0][v & 63]);
            else if (bin == high_bin)
                bump(&hist.fine[1][v & 63]);
        }
    }

    int64_t low_target = low_need - low_below;
    int low_sub = 0;
    for (int64_t acc = 0; low_sub < FINE_BINS; low_sub++) {
        acc += hist.fine[0][low_sub];
        if (acc >= low_target)
            break;
    }
    int64_t high_target = high_need - high_above;
    int high_sub = FINE_BINS - 1;
    for (int64_t acc = 0; high_sub >= 0; high_sub--) {
        acc += hist.fine[1][high_sub];
        if (acc >= high_target)
            break;
    }

    int black = low_bin * 64 + low_sub;
    int white = high_bin * 64 + high_sub;
    if (white - black < 64)
        return 0;
    *black_out = black;
    *white_out = white;
    return 1;
}

int qr_luma_from_raw14le(const uint8_t *rows, int pitch, int x0, int w, int step,
                         uint8_t *dst, int dst_w, int dst_h)
{
    if (!rows || !dst || pitch <= 0 || w <= 0 || x0 < 0 ||
        step < 2 || (step & 1) || dst_w <= 0 || dst_h <= 0)
        return 0;

    int64_t x_last = ((int64_t) x0 + (int64_t) (dst_w - 1) * step) | 1;
    int64_t x_limit = (int64_t) x0 + w;
    int64_t row_bits = (int64_t) pitch * 8;
    if (x_last >= x_limit || x_last * 14 + 14 > row_bits)
        return 0;

    int black, white;
    if (!find_percentiles(rows, pitch, x0, step, dst_w, dst_h, &black, &white))
        return 0;
    uint32_t span = (uint32_t) (white - black);

    for (int j = 0; j < dst_h; j++) {
        const uint8_t *row = rows + (int64_t) j * pitch;
        uint8_t *out = dst + (int64_t) j * dst_w;
        for (int i = 0; i < dst_w; i++) {
            int64_t x = ((int64_t) x0 + (int64_t) i * step) | 1;
            int v = sample14(row, x);
            if (v <= black)
                out[i] = 0;
            else if (v >= white)
                out[i] = 255;
            else
                out[i] = (uint8_t) (((uint32_t) (v - black) * 255u) / span);
        }
    }
    return 1;
}
