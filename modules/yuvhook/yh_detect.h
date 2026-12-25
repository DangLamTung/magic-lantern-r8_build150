/* Format detection & picture-statistics helpers (included by yh_uyvy.h). */
#ifndef YH_DETECT_H
#define YH_DETECT_H

static void yh_planar_stats(const yh_plane *p, uint32_t bytes, int *mc, int *md, int *spread)
{
    long sc = 0, sd = 0, n = 0;
    int lo = 255, hi = 0, i, x, vh;

    if (!p || !p->y) { if (mc) *mc = 0; if (md) *md = 0; if (spread) *spread = 0; return; }

    vh = p->h;
    for (i = 0; i < 16; i++)
    {
        int row = (int)((long long)(i + 1) * (vh - 2) / 17);
        const uint8_t *r = p->y + (size_t)row * (size_t)p->y_stride;
        for (x = 1; x + 1 < p->w; x++)
        {
            sd += (r[x] > r[x + 1] ? r[x] - r[x + 1] : r[x + 1] - r[x]);
            if (r[x] < lo) lo = r[x];
            if (r[x] > hi) hi = r[x];
            n++;
        }
    }
    if (p->uv)
    {
        int ch = (p->fmt == YH_FMT_NV12) ? p->h / 2 : p->h;
        int cw = p->w / 2;
        /* Clamp to what the caller says is there: reading an NV12 buffer as
         * NV16 would otherwise walk past the end of the frame. */
        {
            uint32_t yplane = (uint32_t)p->y_stride * (uint32_t)p->h;
            uint32_t avail = (p->bytes > yplane) ? (p->bytes - yplane) : 0u;
            int ch_max = p->uv_stride > 0 ? (int)(avail / (uint32_t)p->uv_stride) : 0;
            if (ch > ch_max) ch = ch_max;
        }
        if (ch < 2 || cw < 2) { ch = 0; }
        for (i = 0; i < 16 && ch >= 2; i++)
        {
            int row = (int)((long long)(i + 1) * (ch - 2) / 17);
            const uint8_t *r = p->uv + (size_t)row * (size_t)p->uv_stride;
            for (x = 0; x < cw; x++)
            {
                int u = (int)(int8_t)r[x * 2 + 0];
                int v = (int)(int8_t)r[x * 2 + 1];
                sc += (u < 0 ? -u : u) + (v < 0 ? -v : v);
            }
        }
    }
    else
    {
        /* packed: chroma sampled from the same buffer via the caller's stats */
        sc = 0;
    }
    if (mc) *mc = n ? (int)(sc / (n > 0 ? n : 1)) : 0;
    if (md) *md = n ? (int)(sd / n) : 0;
    if (spread) *spread = hi - lo;
    (void)bytes;
}

static int yh_planar_is_picture(const yh_plane *p, uint32_t bytes)
{
    int mc, md, sp;
    if (!p || !p->y || bytes < 65536u) return 0;
    yh_planar_stats(p, bytes, &mc, &md, &sp);
    /* `md` is the step between ADJACENT bytes of the luma plane, which is what
     * separates a real planar luma from packed UYVY read as planar: packed data
     * alternates luma and chroma bytes there, so md lands around 50-60, while a
     * true luma plane stays in single digits. Measured on a real 24 MP frame:
     * NV12 0, UYVY-read-as-NV12 56. This is the format discriminator, so the
     * packed path (pair-wise md, ~3) and this one must not share a threshold. */
    return mc <= 64 && md <= 25 && sp >= 8;
}

/* ---- diagnostics used by the hook before it writes anything -------------- */

/* Three statistics with no stride assumption, on packed UYVY:
 *   mc = mean |U|+|V| (chroma energy), md = mean |Y(x+1)-Y(x)| (detail),
 *   spread = luma range.  A picture scores low/low/high; zeroed memory scores
 *   0/0/0 and random memory scores high/high/255. */
static void yh_uyvy_stats(const void *p, uint32_t bytes, int *mc, int *md, int *spread)
{
    const uint8_t *b = (const uint8_t *)p;
    long sc = 0, sd = 0, n = 0;
    int lo = 255, hi = 0, i, x;

    if (bytes < 1024u)
    {
        if (mc) *mc = 0;
        if (md) *md = 0;
        if (spread) *spread = 0;
        return;
    }
    for (i = 0; i < 16; i++)
    {
        uint32_t off = (uint32_t)((long long)i * (bytes - 1024) / 16);
        const uint8_t *q = b + off;
        for (x = 0; x < 256; x++)
        {
            int u = (int)(int8_t)q[0], y0 = q[1], v = (int)(int8_t)q[2], y1 = q[3];
            sc += (u < 0 ? -u : u) + (v < 0 ? -v : v);
            sd += (y1 > y0 ? y1 - y0 : y0 - y1);
            if (y0 < lo) lo = y0;
            if (y0 > hi) hi = y0;
            if (y1 < lo) lo = y1;
            if (y1 > hi) hi = y1;
            q += 4;
            n += 2;
        }
    }
    if (mc) *mc = n ? (int)(sc / n) : 0;
    if (md) *md = n ? (int)(sd / (n / 2)) : 0;
    if (spread) *spread = hi - lo;
}

/* Row stride from the picture itself, the same measurement the 6D port used:
 * at the true stride two consecutive rows are neighbours in the scene and differ
 * by very little; at a wrong one they are unrelated. Candidates are the still
 * JPEG widths this body produces, ascending so a stride of exactly twice the
 * real one (which also lines rows up) does not win.
 * Returns 0 when nothing scores like a picture. */
static uint32_t yh_uyvy_detect_stride(const void *p, uint32_t bytes, uint32_t limit)
{
    static const uint32_t cand[] = { 4800u, 5952u, 7968u, 12000u, 13120u };
    const uint8_t *b = (const uint8_t *)p;
    uint32_t best_s = 0, best = 0xFFFFFFFFu;
    unsigned k;

    for (k = 0; k < sizeof cand / sizeof cand[0]; k++)
    {
        uint32_t st = cand[k];
        long tot = 0, n = 0;
        int i, x;
        if (limit && st > limit) continue;
        if (bytes / st < 24u) continue;
        for (i = 0; i < 16; i++)
        {
            uint32_t r = (uint32_t)((long long)(i + 1) * (bytes / st - 2) / 17);
            const uint8_t *a = b + (size_t)r * st;
            const uint8_t *c = a + st;
            for (x = 0; x < 128; x++)
            {
                int d = (int)a[x * 4 + 1] - (int)c[x * 4 + 1];
                tot += (d < 0 ? -d : d);
                n++;
            }
        }
        if (n)
        {
            uint32_t sc = (uint32_t)(tot / n);
            if (sc < best) { best = sc; best_s = st; }
        }
    }
    return best <= 20u ? best_s : 0;
}

/* Full-frame height for a row stride, for the still sizes this body produces.
 * A bounded memory probe cannot reveal the height of a 48 MB frame, so the
 * geometry that gets written is taken from the stride, never from the probe:
 * writing "as many rows as 8 MB happens to cover" is how the end of a frame gets
 * overrun. Returns 0 for an unknown stride. */
static int yh_uyvy_plane_height(uint32_t stride)
{
    switch (stride)
    {
    case 12000u: return 4000;    /* 6000 x 4000  (L)  */
    case 7968u:  return 2656;    /* 3984 x 2656  (M)  */
    case 5952u:  return 1984;    /* 2976 x 1984  (S1) */
    case 4800u:  return 1600;    /* 2400 x 1600  (S2) */
    case 13120u: return 4368;    /* 6560 x 4368 padding variant seen in dumps */
    default:     return 0;
    }
}

/* Planar geometry tables: the still widths this body produces, and the frame
 * height that goes with each (the chroma plane size follows from the format). */
static int yh_planar_plane_height(uint32_t width)
{
    switch (width)
    {
    case 6000u: return 4000;
    case 3984u: return 2656;
    case 2976u: return 1984;
    case 2400u: return 1600;
    case 6560u: return 4368;
    default:    return 0;
    }
}

/* Row stride of a planar luma plane, detected from the content: at the true
 * width two consecutive rows are neighbours in the scene and differ by very
 * little. Candidates are the still widths, ascending. Returns 0 if nothing
 * scores like a picture. */
static uint32_t yh_planar_detect_stride(const uint8_t *y, uint32_t bytes, uint32_t limit)
{
    static const uint32_t cand[] = { 2400u, 2976u, 3984u, 6000u, 6560u };
    uint32_t best_s = 0, best = 0xFFFFFFFFu;
    unsigned k;

    for (k = 0; k < sizeof cand / sizeof cand[0]; k++)
    {
        uint32_t st = cand[k];
        long tot = 0, n = 0;
        int i, x;
        if (limit && st > limit) continue;
        if (bytes / st < 24u) continue;
        for (i = 0; i < 16; i++)
        {
            uint32_t r = (uint32_t)((long long)(i + 1) * (bytes / st - 2) / 17);
            const uint8_t *a = y + (size_t)r * st;
            const uint8_t *c = a + st;
            for (x = 0; x < 128; x++)
            {
                int d = (int)a[x] - (int)c[x];
                tot += (d < 0 ? -d : d);
                n++;
            }
        }
        if (n)
        {
            uint32_t sc = (uint32_t)(tot / n);
            if (sc < best) { best = sc; best_s = st; }
        }
    }
    return best <= 20u ? best_s : 0;
}

static int yh_uyvy_is_picture(const void *p, uint32_t bytes)
{
    int mc, md, sp;
    if (!p || bytes < 65536u) return 0;
    yh_uyvy_stats(p, bytes, &mc, &md, &sp);
    return mc <= 64 && md <= 60 && sp >= 8;
}

#endif /* YH_DETECT_H */
