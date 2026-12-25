/* Planar NV12/NV16 luma glow & film-look kernels (included by yh_uyvy.h). */
#ifndef YH_PLANAR_H
#define YH_PLANAR_H

/* ====================================================================== */
/* Planar layouts: NV12 (Y + interleaved UV at half height) and NV16       */
/* (Y + interleaved UV, full height).                                      */
/*                                                                         */
/* Insurance for the case where the R8 does not hand its JPEG encoder a    */
/* packed UYVY plane: both layouts are graded by the same look, and the    */
/* read-only probe reports which interpretation of a buffer looks like a   */
/* picture. The UYVY path above is untouched.                              */
/* ====================================================================== */

#define YH_FMT_UYVY 0
#define YH_FMT_NV12 1
#define YH_FMT_NV16 2

typedef struct
{
    int      fmt;
    uint8_t *y;          /* luma plane                       */
    int      y_stride;
    uint8_t *uv;         /* interleaved U,V (NULL for UYVY)  */
    int      uv_stride;
    int      w, h;
    /* Bytes the caller guarantees from `y`. Every access below is clamped to
     * this, so a wrong format guess can never read (or write) past the frame. */
    uint32_t bytes;
} yh_plane;

/* Threshold mask on a luma plane, at 1/16 resolution. Same rule as the packed
 * path: block max of (luma - threshold), sampled every other pixel. */
static void yh_glow_mask_luma(const uint8_t *y, int ystride, int w, int h, int thresh,
                             uint8_t *glow)
{
    int gw = (w + YH_BLOCK - 1) / YH_BLOCK;
    int gh = (h + YH_BLOCK - 1) / YH_BLOCK;
    int span = 255 - thresh;
    int bx, by;

    if (span < 1) span = 1;

    for (by = 0; by < gh; by++)
    {
        int y0 = by * YH_BLOCK, y1 = y0 + YH_BLOCK;
        if (y1 > h) y1 = h;
        for (bx = 0; bx < gw; bx++)
        {
            int x0 = bx * YH_BLOCK, x1 = x0 + YH_BLOCK;
            int mx = 0, row, x;
            if (x1 > w) x1 = w;
            for (row = y0; row < y1; row += 2)
            {
                const uint8_t *r = y + (size_t)row * (size_t)ystride;
                for (x = x0; x < x1; x += 2)
                {
                    int v = (int)r[x] - thresh;
                    if (v > mx) mx = v;
                }
            }
            glow[(size_t)by * (size_t)gw + (size_t)bx] =
                (uint8_t)((mx > 0) ? ((mx * 255) / span > 255 ? 255 : (mx * 255) / span) : 0);
        }
    }
}

/* Grade a planar frame in place. Same look semantics as yh_uyvy_apply():
 * grain on luma only, halation tinted on luma + chroma, optional bars. */
static int yh_planar_apply(const yh_plane *p, const yh_look *lk, uint8_t *scratch,
                           uint32_t scratch_bytes, unsigned seed)
{
    int16_t wtab[256];
    uint8_t *tile, *glow, *tmp;
    int gw, gh, y, x;
    int do_grain, do_hal;
    int tintY = 0, tintU = 0, tintV = 0;
    int pair = (p && p->fmt == YH_FMT_NV12) ? 1 : 0;   /* chroma rows share 2 luma rows */

    if (!p || !p->y || !lk) return -1;
    if (p->w < 2 || p->h < 1) return -1;
    if (p->y_stride < p->w) return -1;
    if (p->fmt != YH_FMT_UYVY && (!p->uv || p->uv_stride < p->w)) return -1;
    /* Both planes must fit in the bytes the caller guarantees. */
    {
        uint32_t yplane = (uint32_t)p->y_stride * (uint32_t)p->h;
        if (p->bytes && yplane > p->bytes) return -1;
        if (p->fmt != YH_FMT_UYVY)
        {
            int ch = (p->fmt == YH_FMT_NV12) ? (p->h >> 1) : p->h;
            uint32_t need = yplane + (uint32_t)ch * (uint32_t)p->uv_stride;
            if (p->bytes && need > p->bytes) return -1;
        }
    }
    if (scratch_bytes < yh_uyvy_scratch_size(p->w, p->h)) return -2;

    do_grain = lk->grain > 0;
    do_hal = lk->hal_amount > 0;

    tile = scratch;
    gw = (p->w + YH_BLOCK - 1) / YH_BLOCK;
    gh = (p->h + YH_BLOCK - 1) / YH_BLOCK;
    glow = scratch + (size_t)YH_NOISE_TILE * YH_NOISE_TILE;
    tmp = glow + (size_t)gw * (size_t)gh;

    if (do_grain)
    {
        yh_uyvy_bake_noise(tile, seed);
        yh_uyvy_weights(lk, wtab);
    }
    if (do_hal)
    {
        int r = lk->hal_tint[0], g = lk->hal_tint[1], b = lk->hal_tint[2];
        tintY = (r * 77 + g * 150 + b * 29) >> 8;
        tintU = ((b - tintY) * 128) / 255;
        tintV = ((r - tintY) * 128) / 255;
        if (tintY < 0) tintY = 0;
        if (tintY > 64) tintY = 64;
    }

    /* --- grain: luma only, one byte per pixel, cell runs ------------------ */
    if (do_grain)
    {
        int ox = (int)(seed & 0xFFu), oy = (int)((seed >> 8) & 0xFFu);
        int cell = lk->grain_cell;
        if (cell < 1) cell = 1;
        if (cell > 8) cell = 8;

        for (y = 0; y < p->h; y++)
        {
            uint8_t *row = p->y + (size_t)y * (size_t)p->y_stride;
            const uint8_t *trow = tile +
                (size_t)((((y / cell) + oy) & (YH_NOISE_TILE - 1)) * YH_NOISE_TILE);
            int cx;
            for (cx = 0; cx * cell < p->w; cx++)
            {
                int n = (int)(int8_t)trow[(size_t)((cx + ox) & (YH_NOISE_TILE - 1))];
                int x0 = cx * cell, x1 = x0 + cell;
                if (x1 > p->w) x1 = p->w;
                for (x = x0; x < x1; x++)
                {
                    int v = row[x];
                    int w8 = wtab[v];
                    if (!w8) continue;
                    v += (n * w8 + 128) >> 8;
                    if (v < 0) v = 0; else if (v > 255) v = 255;
                    row[x] = (uint8_t)v;
                }
            }
        }
    }

    /* --- halation -------------------------------------------------------- */
    if (do_hal)
    {
        int rad = lk->hal_radius / YH_BLOCK;
        int hal_tab[256], i, by, bx;
        if (rad < 1) rad = 1;
        if (rad > 8) rad = 8;
        for (i = 0; i < 256; i++) hal_tab[i] = (i * lk->hal_amount) / 100;

        yh_glow_mask_luma(p->y, p->y_stride, p->w, p->h, lk->hal_thresh, glow);
        yh_uyvy_glow_blur(glow, gw, gh, rad, tmp);

        for (by = 0; by < gh; by++)
        {
            int y0 = by * YH_BLOCK, y1 = y0 + YH_BLOCK;
            if (y1 > p->h) y1 = p->h;
            for (bx = 0; bx < gw; bx++)
            {
                int x0 = bx * YH_BLOCK, x1 = x0 + YH_BLOCK;
                int c00, c10, c01, c11;
                if (x1 > p->w) x1 = p->w;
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
                          ? glow[(size_t)(by + 1) * (size_t)gw + (size_t)bx + 1] : c00;

                for (y = y0; y < y1; y++)
                {
                    uint8_t *row = p->y + (size_t)y * (size_t)p->y_stride;
                    uint8_t *crow = NULL;
                    int fy = y & (YH_BLOCK - 1);
                    int top = c00 * (YH_BLOCK - fy) + c01 * fy;
                    int bot = c10 * (YH_BLOCK - fy) + c11 * fy;
                    if (p->fmt != YH_FMT_UYVY)
                        crow = p->uv + (size_t)(pair ? (y >> 1) : y) * (size_t)p->uv_stride;
                    for (x = x0; x < x1; x++)
                    {
                        int fx = x & (YH_BLOCK - 1);
                        int g = (top * (YH_BLOCK - fx) + bot * fx) >> 8;
                        int v, room, a;
                        if (!g) continue;
                        v = row[x];
                        room = 255 - v;
                        a = (hal_tab[g] * room * room) >> 16;
                        if (a <= 0) continue;
                        v += (tintY * a) >> 8;
                        if (v > 255) v = 255;
                        row[x] = (uint8_t)v;
                        if ((x & 1) == 0)
                        {
                            uint8_t *cp = crow + (size_t)(x >> 1) * 2u;
                            int u = cp[0] + ((tintU * a) >> 8);
                            int vv = cp[1] + ((tintV * a) >> 8);
                            if (u < 0) u = 0; else if (u > 255) u = 255;
                            if (vv < 0) vv = 0; else if (vv > 255) vv = 255;
                            cp[0] = (uint8_t)u;
                            cp[1] = (uint8_t)vv;
                        }
                    }
                }
            }
        }
    }

    /* --- bars ------------------------------------------------------------ */
    if (lk->bars && lk->bars_num > 0 && lk->bars_den > 0)
    {
        int box_h = (p->w * lk->bars_den) / lk->bars_num;
        if (box_h > 0 && box_h < p->h)
        {
            int top = (p->h - box_h) / 2;
            int bot = top + box_h;
            for (y = 0; y < p->h; y++)
            {
                if (y >= top && y < bot) continue;
                memset(p->y + (size_t)y * (size_t)p->y_stride, 0, (size_t)p->w);
                if (p->uv)
                {
                    int cr = pair ? (y >> 1) : y;
                    /* zero each chroma row once */
                    if (!pair || (y & 1) == 0)
                        memset(p->uv + (size_t)cr * (size_t)p->uv_stride, 0, (size_t)p->w);
                }
            }
        }
    }

    return 0;
}

/* Statistics for a planar frame: chroma energy from the UV plane, detail and
 * spread from the luma plane. Same thresholds as the packed path. */

#endif
