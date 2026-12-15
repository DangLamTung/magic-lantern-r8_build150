/*
 * se_bake.h - render a resolved look into a 17^3 RGB cube.
 *
 * Shared by the host baker (tools/fs_to_cube) and the camera-side one (fsgui's
 * "bake wheel" action), so both produce the same bytes for the same look and a
 * cube baked on the camera can be compared against one baked on the desktop.
 *
 * Spatial stages are the caller's job to switch off (grain, halation): a 3D LUT
 * is a pointwise map.
 */
#ifndef SE_BAKE_H
#define SE_BAKE_H

#include "se.h"
#include "look.h"

/* Row width the look pipeline expects: MCU-sized and even. */
static int se_bake_width(int n)
{
    return ((n * n + 15) / 16) * 16;
}

/* Bytes of arena the look needs for baking an n^3 cube at `width`. */
static size_t se_bake_arena_bytes(const se_look *lk, int n)
{
    return se_look_fit((se_look *)lk, se_bake_width(n), (size_t)64 * 1024 * 1024);
}

typedef int (*se_bake_emit)(void *ctx, const uint8_t *row, int width);

/* Feed the cube through the look. `emit` receives n rows of width
 * se_bake_width(n); only the first n*n pixels of each row are real.
 * `row_buf` must hold se_bake_width(n) * 3 bytes (912 for n = 17); the caller
 * owns it because the camera build has no malloc to reach for here. */
static se_err se_bake_cube(se_look_run *run, int n, uint8_t *row_buf,
                           se_bake_emit emit, void *ctx)
{
    int width = se_bake_width(n);
    uint8_t *src = row_buf;
    se_err err = SE_OK;
    int b;

    if (!src) return SE_E_NOMEM;
    for (b = 0; b < n && err == SE_OK; b++)
    {
        int x;
        memset(src, 0, (size_t)width * 3u);
        for (x = 0; x < n * n; x++)
        {
            int r = x % n, g = x / n;
            /* round to nearest: truncating put every node up to a level low */
            src[x * 3 + 0] = (uint8_t)((r * 255 + (n - 1) / 2) / (n - 1));
            src[x * 3 + 1] = (uint8_t)((g * 255 + (n - 1) / 2) / (n - 1));
            src[x * 3 + 2] = (uint8_t)((b * 255 + (n - 1) / 2) / (n - 1));
        }
        err = se_look_rows(run, src, 1, emit, ctx);
    }
    return err;
}

#endif /* SE_BAKE_H */
