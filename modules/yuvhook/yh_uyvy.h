/** yh_uyvy — grain + halation + aspect bars on Canon's still-frame YUV plane.
 *
 * Canon's develop path hands the finished frame to the hardware JPEG encoder as
 * packed UYVY 4:2:2: four bytes per two pixels, U0 Y0 V0 Y1, row stride =
 * 2 * width. The 6D port (magiclantern-eosr / film_sim) confirmed this layout on
 * a real body, and grading it in place is what makes the look reach the saved
 * JPEG with no decode and no re-encode.
 *
 * This file is pure C with no ML/DryOS dependency so the exact same code can be
 * compiled on the host and measured (tools/yuvhook_host_test). All arithmetic is
 * integer: no floats, no divisions inside the pixel loops, and the halation glow
 * is computed at 1/16 resolution so its cost does not depend on the radius.
 *
 * Safety: every write is bounded by (rows, stride) that the caller supplies, and
 * the composite pass skips any 16x16 block whose glow is zero, so a frame with
 * no highlights is not touched by the halation pass at all.
 */
#ifndef YH_UYVY_H
#define YH_UYVY_H

#include <stdint.h>
#include <string.h>

#define YH_NOISE_TILE   256                 /* int8 tile, 64 KB            */
#define YH_GLOW_SHIFT   4                   /* glow map is 1/16 resolution */
#define YH_BLOCK        16                  /* composite block size        */

typedef struct
{
    int      grain;         /* 0..100                                        */
    int      grain_cell;    /* noise repeat in pixels, 1..8                  */
    int      hal_amount;    /* 0..400                                        */
    int      hal_thresh;    /* 0..255                                        */
    int      hal_radius;    /* 1..48, in full-resolution pixels              */
    int      hal_tint[3];   /* R,G,B 0..255 (converted to UYVY deltas below) */
    int      bars;          /* 0 = no bars, else crop to bars_num:bars_den   */
    int      bars_num;
    int      bars_den;
} yh_look;

/* Scratch the apply pass needs for a w x h frame: the noise tile plus the glow
 * map. Call yh_uyvy_scratch_size() before allocating. */
static uint32_t yh_uyvy_scratch_size(int w, int h)
{
    uint32_t gw = (uint32_t)((w + YH_BLOCK - 1) / YH_BLOCK);
    uint32_t gh = (uint32_t)((h + YH_BLOCK - 1) / YH_BLOCK);
    /* noise tile + glow map + its blur scratch + a little slack */
    return (uint32_t)YH_NOISE_TILE * YH_NOISE_TILE + 2u * gw * gh + 256u;
}

static void yh_uyvy_init(yh_look *lk)
{
    memset(lk, 0, sizeof(*lk));
    lk->grain_cell = 2;
    lk->hal_thresh = 215;
    lk->hal_radius = 10;
    lk->hal_tint[0] = 255;
    lk->hal_tint[1] = 72;
    lk->hal_tint[2] = 18;
}

/* Same hash family as modules/fspost/se/look.c so a stock grains the same way
 * whether it was rendered by fspost on the host or here in the camera. */
static unsigned yh_hash(unsigned x, unsigned y, unsigned seed)
{
    unsigned h = x * 374761393u + y * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

/* Bake the int8 noise tile once (per arm / per boot). Two octaves with bilinear
 * interpolation, exactly the construction film grain needs: a single hash per
 * square cell reads as tiles, not as emulsion. */
static void yh_uyvy_bake_noise(uint8_t *tile, unsigned seed)
{
    int8_t *t = (int8_t *)(void *)tile;
    int x, y;

    for (y = 0; y < YH_NOISE_TILE; y++)
    {
        for (x = 0; x < YH_NOISE_TILE; x++)
        {
            /* Octave 1: interpolate a lattice every 4 texels. */
            int cx = x >> 2, cy = y >> 2;
            int fx = x & 3, fy = y & 3;
            int a = (int)(yh_hash((unsigned)cx, (unsigned)cy, seed) & 0xFF) - 128;
            int b = (int)(yh_hash((unsigned)cx + 1u, (unsigned)cy, seed) & 0xFF) - 128;
            int c = (int)(yh_hash((unsigned)cx, (unsigned)cy + 1u, seed) & 0xFF) - 128;
            int d = (int)(yh_hash((unsigned)cx + 1u, (unsigned)cy + 1u, seed) & 0xFF) - 128;
            int top = (a * (4 - fx) + b * fx) >> 2;
            int bot = (c * (4 - fx) + d * fx) >> 2;
            int v = (top * (4 - fy) + bot * fy) >> 2;
            /* Octave 2: half-size lattice at a quarter weight, for the clumps. */
            {
                int hx = x >> 1, hy = y >> 1;
                int n = (int)(yh_hash((unsigned)hx, (unsigned)hy, seed ^ 0x9E3779B9u) & 0xFF) - 128;
                v += n >> 2;
            }
            if (v > 127) v = 127;
            if (v < -127) v = -127;
            t[(unsigned)y * YH_NOISE_TILE + (unsigned)x] = (int8_t)v;
        }
    }
}

/* Amplitude weight per luma: 4v(1-v), so grain vanishes in clipped whites and in
 * blacks where there is nothing to modulate (the same rule fspost uses). */
static void yh_uyvy_weights(const yh_look *lk, int16_t wtab[256])
{
    int v;
    /* fspost's baked engine measures sigma ~= 0.14 * grain on a midtone flat patch
     * (0.89 at 10, 2.65 at 18, 4.32 at 30). This kernel's int8 tile has sigma ~74,
     * so the weight carries an 11/4 gain to land on the same amplitude. */
    int amp = (lk->grain * 62) / 100;
    amp = (amp * 2) / 7;
    amp = (amp * 13) / 3;
    for (v = 0; v < 256; v++)
    {
        int k = (4 * v * (256 - v)) >> 8;          /* 0..256, 4v(1-v) */
        wtab[v] = (int16_t)((amp * k) >> 8);
    }
}

/* --- halation ------------------------------------------------------------ */

/* Pass 1: block-max of (luma - threshold) at 1/16 resolution. */
static void yh_uyvy_glow_mask(const uint8_t *base, int stride, int w, int h,
                              int thresh, uint8_t *glow)
{
    int gw = (w + YH_BLOCK - 1) / YH_BLOCK;
    int gh = (h + YH_BLOCK - 1) / YH_BLOCK;
    int span = 255 - thresh;
    int bx, by;

    if (span < 1) span = 1;

    for (by = 0; by < gh; by++)
    {
        int y0 = by * YH_BLOCK;
        int y1 = y0 + YH_BLOCK;
        if (y1 > h) y1 = h;
        for (bx = 0; bx < gw; bx++)
        {
            int x0 = bx * YH_BLOCK;
            int x1 = x0 + YH_BLOCK;
            int mx = 0, y, x;
            if (x1 > w) x1 = w;
            /* Sample every other pixel on both axes: halation is a bloom of
             * many pixels, so a highlight thinner than 2 px is not what this is
             * for, and it quarters the cost of finding the blocks. */
            for (y = y0; y < y1; y += 2)
            {
                const uint8_t *row = base + (size_t)y * (size_t)stride;
                for (x = x0; x < x1; x += 2)
                {
                    int v = (int)row[(size_t)x * 2u + 1u] - thresh;
                    if (v > mx) mx = v;
                }
            }
            glow[(size_t)by * (size_t)gw + (size_t)bx] =
                (uint8_t)((mx > 0) ? ((mx * 255) / span > 255 ? 255 : (mx * 255) / span) : 0);
        }
    }
}

/* Separable box blur over the glow map, radius in glow pixels. Two passes of a
 * running sum: cost per cell does not depend on the radius. */
static void yh_uyvy_glow_blur(uint8_t *glow, int gw, int gh, int rad, uint8_t *tmp)
{
    int x, y;
    int win = 2 * rad + 1;

    if (rad < 1) return;

    /* horizontal: glow -> tmp */
    for (y = 0; y < gh; y++)
    {
        const uint8_t *src = glow + (size_t)y * (size_t)gw;
        uint8_t *dst = tmp + (size_t)y * (size_t)gw;
        int sum = 0;
        for (x = -rad; x <= rad; x++)
        {
            int xx = x < 0 ? 0 : (x >= gw ? gw - 1 : x);
            sum += src[xx];
        }
        for (x = 0; x < gw; x++)
        {
            int add = x + rad + 1, sub = x - rad;
            dst[x] = (uint8_t)(sum / win);
            sum += src[add >= gw ? gw - 1 : add];
            sum -= src[sub < 0 ? 0 : sub];
        }
    }
    /* vertical: tmp -> glow */
    for (x = 0; x < gw; x++)
    {
        int sum = 0;
        for (y = -rad; y <= rad; y++)
        {
            int yy = y < 0 ? 0 : (y >= gh ? gh - 1 : y);
            sum += tmp[(size_t)yy * (size_t)gw + (size_t)x];
        }
        for (y = 0; y < gh; y++)
        {
            int add = y + rad + 1, sub = y - rad;
            glow[(size_t)y * (size_t)gw + (size_t)x] = (uint8_t)(sum / win);
            sum += tmp[(size_t)(add >= gh ? gh - 1 : add) * (size_t)gw + (size_t)x];
            sum -= tmp[(size_t)(sub < 0 ? 0 : sub) * (size_t)gw + (size_t)x];
        }
    }
}

/* --- main pass ----------------------------------------------------------- */

/* Apply grain + halation + bars in place.
 *
 * base   : first byte of the UYVY plane (U0 Y0 V0 Y1 ...)
 * stride : bytes per row (2 * width for packed UYVY)
 * w, h   : pixels
 * lk     : the look
 * scratch: buffer of at least yh_uyvy_scratch_size(w, h) bytes
 * seed   : per-frame seed so the grain does not repeat identically
 *
 * Returns 0 on success, negative on a bad argument. */
static int yh_uyvy_apply(uint8_t *base, int stride, int w, int h, const yh_look *lk,
                         uint8_t *scratch, uint32_t scratch_bytes, unsigned seed)
{
    int16_t wtab[256];
    uint8_t *tile;
    uint8_t *glow, *tmp;
    int gw, gh, y, x;
    int do_grain = lk->grain > 0;
    int do_hal = lk->hal_amount > 0;
    int tintY = 0, tintU = 0, tintV = 0;

    if (!base || stride < w * 2 || w < 2 || h < 1 || !lk) return -1;
    if (scratch_bytes < yh_uyvy_scratch_size(w, h)) return -2;

    tile = scratch;
    gw = (w + YH_BLOCK - 1) / YH_BLOCK;
    gh = (h + YH_BLOCK - 1) / YH_BLOCK;
    glow = scratch + (size_t)YH_NOISE_TILE * YH_NOISE_TILE;
    tmp = glow + (size_t)gw * (size_t)gh;

    if (do_grain)
    {
        yh_uyvy_bake_noise(tile, seed);
        yh_uyvy_weights(lk, wtab);
    }

    if (do_hal)
    {
        /* tint (R,G,B) 0..255 -> additive deltas for U and V (BT.601-ish) and a
         * small luma lift. Fixed point, applied as (delta * a) >> 8. */
        int r = lk->hal_tint[0], g = lk->hal_tint[1], b = lk->hal_tint[2];
        tintY = (r * 77 + g * 150 + b * 29) >> 8;
        tintU = ((b - tintY) * 128) / 255;
        tintV = ((r - tintY) * 128) / 255;
        if (tintY < 0) tintY = 0;
        if (tintY > 64) tintY = 64;          /* never blow the luma up */
    }

    /* --- grain (luma only: chroma is shared per pixel pair and stays clean) --
     * The noise texel is constant for `cell` consecutive pixels, so the row is
     * walked in runs of `cell` and the inner loop is a plain byte loop: no
     * divisions, no per-pixel cell bookkeeping. */
    if (do_grain)
    {
        int ox = (int)(seed & 0xFFu);
        int oy = (int)((seed >> 8) & 0xFFu);
        int cell = lk->grain_cell;

        if (cell < 1) cell = 1;
        if (cell > 8) cell = 8;

        for (y = 0; y < h; y++)
        {
            uint8_t *row = base + (size_t)y * (size_t)stride;
            const uint8_t *trow = tile +
                (size_t)((((y / cell) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE);
            int cx;

            for (cx = 0; cx * cell < w; cx++)
            {
                int n = (int)(int8_t)trow[(size_t)((cx + ox) & (YH_NOISE_TILE - 1))];
                int x0 = cx * cell;
                int x1 = x0 + cell;
                int x;
                if (x1 > w) x1 = w;
                for (x = x0; x < x1; x++)
                {
                    uint8_t *yp = row + (size_t)x * 2u + 1u;
                    int v = *yp;
                    int w8 = wtab[v];
                    if (!w8) continue;
                    v += (n * w8 + 128) >> 8;
                    if (v < 0) v = 0; else if (v > 255) v = 255;
                    *yp = (uint8_t)v;
                }
            }
        }
    }

    /* --- halation ----------------------------------------------------------- */
    if (do_hal)
    {
        int rad = lk->hal_radius / YH_BLOCK;
        if (rad < 1) rad = 1;
        if (rad > 8) rad = 8;

        int hal_tab[256];
        int i;
        for (i = 0; i < 256; i++) hal_tab[i] = (i * lk->hal_amount) / 100;

        yh_uyvy_glow_mask(base, stride, w, h, lk->hal_thresh, glow);
        yh_uyvy_glow_blur(glow, gw, gh, rad, tmp);

        /* Composite. The glow map is 1/16 resolution, so it is sampled
         * bilinearly here: a block-constant glow would paint the halo in 16x16
         * squares. Blocks whose four neighbouring cells are all zero are skipped
         * entirely, which is most of a normal frame and is what keeps the cost
         * down. */
        {
            int by, bx;
            for (by = 0; by < gh; by++)
            {
                int y0 = by * YH_BLOCK, y1 = y0 + YH_BLOCK;
                if (y1 > h) y1 = h;
                for (bx = 0; bx < gw; bx++)
                {
                    int x0 = bx * YH_BLOCK, x1 = x0 + YH_BLOCK;
                    int c00, c10, c01, c11;
                    if (x1 > w) x1 = w;
                    if (!glow[(size_t)by * (size_t)gw + (size_t)bx] &&
                        !(by + 1 < gh && glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx]) &&
                        !(bx + 1 < gw && glow[(size_t)by * (size_t)gw + (size_t)bx + 1]) &&
                        !(by + 1 < gh && bx + 1 < gw &&
                          glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1]))
                        continue;

                    c00 = glow[(size_t)by * (size_t)gw + (size_t)bx];
                    c10 = (bx + 1 < gw) ? glow[(size_t)by * (size_t)gw + (size_t)bx + 1] : c00;
                    c01 = (by + 1 < gh) ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx] : c00;
                    c11 = (by + 1 < gh && bx + 1 < gw)
                              ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1]
                              : c00;

                    for (y = y0; y < y1; y++)
                    {
                        uint8_t *row = base + (size_t)y * (size_t)stride;
                        int fy = y & (YH_BLOCK - 1);
                        int top = (c00 * (YH_BLOCK - fy) + c01 * fy);
                        int bot = (c10 * (YH_BLOCK - fy) + c11 * fy);
                        for (x = x0; x < x1; x++)
                        {
                            uint8_t *px = row + (size_t)x * 2u;
                            int fx = x & (YH_BLOCK - 1);
                            int g = (top * (YH_BLOCK - fx) + bot * fx) >> 8;  /* /16/16 */
                            int v, room, a;
                            if (!g) continue;
                            v = px[1];
                            room = 255 - v;
                            a = (hal_tab[g] * room * room) >> 16;
                            if (a <= 0) continue;
                            v += (tintY * a) >> 8;
                            if (v > 255) v = 255;
                            px[1] = (uint8_t)v;
                            if ((x & 1) == 0)
                            {
                                /* Canon R8 UYVY chroma is signed int8 (-128..+127, 0 = neutral),
                                 * proven on IMG_7505.JPG. */
                                int u = (int)(int8_t)px[0] + ((tintU * a) >> 8);
                                int vv = (int)(int8_t)px[2] + ((tintV * a) >> 8);
                                if (u < -128) u = -128; else if (u > 127) u = 127;
                                if (vv < -128) vv = -128; else if (vv > 127) vv = 127;
                                px[0] = (uint8_t)(int8_t)u;
                                px[2] = (uint8_t)(int8_t)vv;
                            }
                        }
                    }
                }
            }
        }
    }

    /* --- aspect bars: black out the top/bottom bands ------------------------ */
    /* bars_num:bars_den is width:height, so the picture height is w*den/num. */
    if (lk->bars && lk->bars_num > 0 && lk->bars_den > 0)
    {
        int box_h = (w * lk->bars_den) / lk->bars_num;
        if (box_h > 0 && box_h < h)
        {
            int top = (h - box_h) / 2;
            int bot = top + box_h;
            for (y = 0; y < h; y++)
            {
                if (y >= top && y < bot) continue;
                {
                    uint8_t *row = base + (size_t)y * (size_t)stride;
                    memset(row, 0, (size_t)w * 2u);
                }
            }
        }
    }

    return 0;
}


/* Single-pass strip grade with LOCAL halation: the glow map is built from this
 * strip alone (no extra full-frame read), blurred in-place and composited.
 * Halation bleeding across a strip boundary is cut, which is the trade for
 * halving the EDMAC traffic when LiveView must keep running. */
static void yh_uyvy_strip_apply_all(uint8_t *strip, int stride, int w, int sh,
                                    int y0, int total_h, const yh_look *lk,
                                    const uint8_t *tile, const int16_t wtab[256],
                                    uint8_t *glow, uint8_t *tmp,
                                    unsigned seed)
{
    int y, gw, gh, do_hal;
    int tintY = 0, tintU = 0, tintV = 0;
    int hal_tab[256];

    gw = (w + YH_BLOCK - 1) / YH_BLOCK;
    gh = (sh + YH_BLOCK - 1) / YH_BLOCK;
    do_hal = (lk->hal_amount > 0);

    if (do_hal)
    {
        int i, rad = lk->hal_radius / YH_BLOCK;
        int r = lk->hal_tint[0], g = lk->hal_tint[1], b = lk->hal_tint[2];
        if (rad < 1) rad = 1;
        if (rad > 8) rad = 8;
        tintY = (r * 77 + g * 150 + b * 29) >> 8;
        tintU = ((b - tintY) * 128) / 255;
        tintV = ((r - tintY) * 128) / 255;
        if (tintY < 0) tintY = 0;
        if (tintY > 64) tintY = 64;
        for (i = 0; i < 256; i++) hal_tab[i] = (i * lk->hal_amount) / 100;
        yh_uyvy_glow_mask(strip, stride, w, sh, lk->hal_thresh, glow);
        yh_uyvy_glow_blur(glow, gw, gh, rad, tmp);
    }

    /* grain (luma only) */
    if (lk->grain > 0)
    {
        int ox = (int)(seed & 0xFFu);
        int oy = (int)((seed >> 8) & 0xFFu);
        int cell = lk->grain_cell;
        if (cell < 1) cell = 1;
        if (cell > 8) cell = 8;
        if (cell == 2)
        {
            /* Fast path for default cell=2: one 32-bit UYVY word holds both Y0
             * and Y1 of the same grain cell, so 1 word load + 1 word store
             * grades 2 pixels with zero inner loop. */
            int pairs = w >> 1;
            for (y = 0; y < sh; y++)
            {
                uint32_t *row32 = (uint32_t *)(void *)(strip + (size_t)y * (size_t)stride);
                const int8_t *trow = (const int8_t *)(tile +
                    (size_t)(((((y0 + y) >> 1) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE));
                int cx;
                for (cx = 0; cx < pairs; cx++)
                {
                    int n = (int)trow[(cx + ox) & (YH_NOISE_TILE - 1)];
                    uint32_t px = row32[cx];
                    int y0v = (int)((px >> 8) & 0xFFu);
                    int y1v = (int)(px >> 24);
                    int w0 = wtab[y0v];
                    int w1 = wtab[y1v];
                    if ((w0 | w1) == 0) continue;
                    y0v += (n * w0 + 128) >> 8;
                    y1v += (n * w1 + 128) >> 8;
                    if (y0v < 0) y0v = 0; else if (y0v > 255) y0v = 255;
                    if (y1v < 0) y1v = 0; else if (y1v > 255) y1v = 255;
                    row32[cx] = (px & 0x00FF00FFu) | ((uint32_t)y0v << 8) | ((uint32_t)y1v << 24);
                }
            }
        }
        else
        {
            for (y = 0; y < sh; y++)
            {
                uint8_t *row = strip + (size_t)y * (size_t)stride;
                const uint8_t *trow = tile +
                    (size_t)(((((y0 + y) / cell) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE);
                int cx;
                for (cx = 0; cx * cell < w; cx++)
                {
                    int n = (int)(int8_t)trow[(size_t)((cx + ox) & (YH_NOISE_TILE - 1))];
                    int x0 = cx * cell;
                    int x1 = x0 + cell;
                    int x;
                    if (x1 > w) x1 = w;
                    for (x = x0; x < x1; x++)
                    {
                        uint8_t *yp = row + (size_t)x * 2u + 1u;
                        int v = *yp;
                        int w8 = wtab[v];
                        if (!w8) continue;
                        v += (n * w8 + 128) >> 8;
                        if (v < 0) v = 0; else if (v > 255) v = 255;
                        *yp = (uint8_t)v;
                    }
                }
            }
        }
    }

    /* halation composite (local glow) */
    if (do_hal)
    {
        int by, bx;
        for (by = 0; by < gh; by++)
        {
            int ry0 = by * YH_BLOCK;
            int ry1 = ry0 + YH_BLOCK;
            if (ry1 > sh) ry1 = sh;
            for (bx = 0; bx < gw; bx++)
            {
                int x0 = bx * YH_BLOCK;
                int x1 = x0 + YH_BLOCK;
                int c00, c10, c01, c11;
                if (x1 > w) x1 = w;
                c00 = glow[(size_t)by * (size_t)gw + (size_t)bx];
                c10 = (bx + 1 < gw) ? glow[(size_t)by * (size_t)gw + (size_t)bx + 1] : c00;
                c01 = (by + 1 < gh) ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx] : c00;
                c11 = (by + 1 < gh && bx + 1 < gw)
                          ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1] : c00;
                if ((c00 | c10 | c01 | c11) == 0) continue;
                for (y = ry0; y < ry1; y++)
                {
                    uint8_t *row = strip + (size_t)y * (size_t)stride;
                    int fy = (y0 + y) & (YH_BLOCK - 1);
                    int top = c00 * (YH_BLOCK - fy) + c01 * fy;
                    int bot = c10 * (YH_BLOCK - fy) + c11 * fy;
                    int x;
                    for (x = x0; x < x1; x++)
                    {
                        uint8_t *px = row + (size_t)x * 2u;
                        int fx = x & (YH_BLOCK - 1);
                        int g = (top * (YH_BLOCK - fx) + bot * fx) >> 8;
                        int v, room, a;
                        if (!g) continue;
                        v = px[1];
                        room = 255 - v;
                        a = (hal_tab[g] * room * room) >> 16;
                        if (a <= 0) continue;
                        v += (tintY * a) >> 8;
                        if (v > 255) v = 255;
                        px[1] = (uint8_t)v;
                        if ((x & 1) == 0)
                        {
                            int u = (int)(int8_t)px[0] + ((tintU * a) >> 8);
                            int vv = (int)(int8_t)px[2] + ((tintV * a) >> 8);
                            if (u < -128) u = -128; else if (u > 127) u = 127;
                            if (vv < -128) vv = -128; else if (vv > 127) vv = 127;
                            px[0] = (uint8_t)(int8_t)u;
                            px[2] = (uint8_t)(int8_t)vv;
                        }
                    }
                }
            }
        }
    }

    /* aspect bars */
    if (lk->bars && lk->bars_num > 0 && lk->bars_den > 0)
    {
        int box_h = (w * lk->bars_den) / lk->bars_num;
        if (box_h > 0 && box_h < total_h)
        {
            int top = (total_h - box_h) / 2;
            int bot = top + box_h;
            for (y = 0; y < sh; y++)
            {
                int fy = y0 + y;
                if (fy >= top && fy < bot) continue;
                memset(strip + (size_t)y * (size_t)stride, 0, (size_t)w * 2u);
            }
        }
    }
}

/* Strip-based UYVY grading for IBus-only frames (DRAM Ch3 on EOS R8).
 * Caller bakes `tile` (64 KB) and `wtab[256]` once per frame, fills + blurs
 * `glow` (gw x gh) once if halation is on, then calls this for each strip of
 * `sh` rows starting at full-frame row `y0`. Zero seams across strips. */
static void yh_uyvy_strip_grade(uint8_t *strip, int stride, int w, int sh,
                                int y0, int total_h, const yh_look *lk,
                                const uint8_t *tile, const int16_t wtab[256],
                                const uint8_t *glow, int gw, int gh,
                                const int hal_tab[256],
                                int tintY, int tintU, int tintV,
                                unsigned seed)
{
    int y;

    if (lk->grain > 0)
    {
        int ox = (int)(seed & 0xFFu);
        int oy = (int)((seed >> 8) & 0xFFu);
        int cell = lk->grain_cell;
        if (cell < 1) cell = 1;
        if (cell > 8) cell = 8;

        if (cell == 2)
        {
            /* Fast path for default cell=2: one 32-bit UYVY word holds both Y0
             * and Y1 of the same grain cell, so 1 word load + 1 word store
             * grades 2 pixels with zero inner loop. */
            int pairs = w >> 1;
            for (y = 0; y < sh; y++)
            {
                uint32_t *row32 = (uint32_t *)(void *)(strip + (size_t)y * (size_t)stride);
                const int8_t *trow = (const int8_t *)(tile +
                    (size_t)(((((y0 + y) >> 1) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE));
                int cx;
                for (cx = 0; cx < pairs; cx++)
                {
                    int n = (int)trow[(cx + ox) & (YH_NOISE_TILE - 1)];
                    uint32_t px = row32[cx];
                    int y0v = (int)((px >> 8) & 0xFFu);
                    int y1v = (int)(px >> 24);
                    int w0 = wtab[y0v];
                    int w1 = wtab[y1v];
                    if ((w0 | w1) == 0) continue;
                    y0v += (n * w0 + 128) >> 8;
                    y1v += (n * w1 + 128) >> 8;
                    if (y0v < 0) y0v = 0; else if (y0v > 255) y0v = 255;
                    if (y1v < 0) y1v = 0; else if (y1v > 255) y1v = 255;
                    row32[cx] = (px & 0x00FF00FFu) | ((uint32_t)y0v << 8) | ((uint32_t)y1v << 24);
                }
            }
        }
        else
        {
            for (y = 0; y < sh; y++)
            {
                uint8_t *row = strip + (size_t)y * (size_t)stride;
                const uint8_t *trow = tile +
                    (size_t)(((((y0 + y) / cell) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE);
                int cx;
                for (cx = 0; cx * cell < w; cx++)
                {
                    int n = (int)(int8_t)trow[(size_t)((cx + ox) & (YH_NOISE_TILE - 1))];
                    int x0 = cx * cell;
                    int x1 = x0 + cell;
                    int x;
                    if (x1 > w) x1 = w;
                    for (x = x0; x < x1; x++)
                    {
                        uint8_t *yp = row + (size_t)x * 2u + 1u;
                        int v = *yp;
                        int w8 = wtab[v];
                        if (!w8) continue;
                        v += (n * w8 + 128) >> 8;
                        if (v < 0) v = 0; else if (v > 255) v = 255;
                        *yp = (uint8_t)v;
                    }
                }
            }
        }
    }

    if (lk->hal_amount > 0 && glow)
    {
        int by0 = y0 >> YH_GLOW_SHIFT;
        int by1 = (y0 + sh + YH_BLOCK - 1) >> YH_GLOW_SHIFT;
        int by, bx;
        if (by1 > gh) by1 = gh;

        for (by = by0; by < by1; by++)
        {
            int ry0 = (by << YH_GLOW_SHIFT) - y0;
            int ry1 = ry0 + YH_BLOCK;
            if (ry0 < 0) ry0 = 0;
            if (ry1 > sh) ry1 = sh;
            for (bx = 0; bx < gw; bx++)
            {
                int x0 = bx << YH_GLOW_SHIFT;
                int x1 = x0 + YH_BLOCK;
                int c00, c10, c01, c11;
                if (x1 > w) x1 = w;

                c00 = glow[(size_t)by * (size_t)gw + (size_t)bx];
                c10 = (bx + 1 < gw) ? glow[(size_t)by * (size_t)gw + (size_t)bx + 1] : c00;
                c01 = (by + 1 < gh) ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx] : c00;
                c11 = (by + 1 < gh && bx + 1 < gw)
                          ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1]
                          : c00;
                if ((c00 | c10 | c01 | c11) == 0) continue;

                for (y = ry0; y < ry1; y++)
                {
                    uint8_t *row = strip + (size_t)y * (size_t)stride;
                    int fy = (y0 + y) & (YH_BLOCK - 1);
                    int top = c00 * (YH_BLOCK - fy) + c01 * fy;
                    int bot = c10 * (YH_BLOCK - fy) + c11 * fy;
                    int x;
                    for (x = x0; x < x1; x++)
                    {
                        uint8_t *px = row + (size_t)x * 2u;
                        int fx = x & (YH_BLOCK - 1);
                        int g = (top * (YH_BLOCK - fx) + bot * fx) >> 8;
                        int v, room, a;
                        if (!g) continue;
                        v = px[1];
                        room = 255 - v;
                        a = (hal_tab[g] * room * room) >> 16;
                        if (a <= 0) continue;
                        v += (tintY * a) >> 8;
                        if (v > 255) v = 255;
                        px[1] = (uint8_t)v;
                        if ((x & 1) == 0)
                        {
                            int u = (int)(int8_t)px[0] + ((tintU * a) >> 8);
                            int vv = (int)(int8_t)px[2] + ((tintV * a) >> 8);
                            if (u < -128) u = -128; else if (u > 127) u = 127;
                            if (vv < -128) vv = -128; else if (vv > 127) vv = 127;
                            px[0] = (uint8_t)(int8_t)u;
                            px[2] = (uint8_t)(int8_t)vv;
                        }
                    }
                }
            }
        }
    }

    if (lk->bars && lk->bars_num > 0 && lk->bars_den > 0)
    {
        int box_h = (w * lk->bars_den) / lk->bars_num;
        if (box_h > 0 && box_h < total_h)
        {
            int top = (total_h - box_h) / 2;
            int bot = top + box_h;
            for (y = 0; y < sh; y++)
            {
                int fy = y0 + y;
                if (fy >= top && fy < bot) continue;
                memset(strip + (size_t)y * (size_t)stride, 0, (size_t)w * 2u);
            }
        }
    }
}



#include "yh_planar.h"
#include "yh_detect.h"
#endif /* YH_UYVY_H */
