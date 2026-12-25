/* cube_conv.h - on-camera .cube -> Canon "Lucky" cube converter (integer only).
 *
 * Pure C, no ML/DryOS dependency except malloc()/free() which the includer must
 * have declared (stdlib.h on the host test, dryos.h in the module).  No float or
 * double at run time: everything is Q16 fixed point (65536 = 1.0).
 *
 * What it does (mirrors scripts/lut_make.py so the two can be diffed):
 *
 *   parse  a text .cube (1D or 3D, DOMAIN_MIN/MAX honoured) into a u16 table
 *   then   for every one of the 15 625 grid points of a stock Lucky cube:
 *            stock word (Y10 | U10s | V10s) -> RGB -> clamp 0..1 -> user LUT
 *            (trilinear 3D / linear 1D) -> RGB -> (Y,U,V) -> 10-bit word
 *
 * Range checks: grid size, entry count, domain, value range (clamped + counted),
 * oversized text lines, and chroma saturation on output (clamped to +-511 rather
 * than wrapping the 10-bit two's complement field, which would flip the sign).
 *
 * Memory: 3D grids up to 33^3 are kept as is (33^3*3*2 = 215 622 bytes).  A 65^3
 * or 129^3 file is decimated on the fly (every 2nd / 4th node, which are exact
 * grid points of the 33^3 lattice) so it never needs more than that.  Other
 * sizes above 33 are refused: resample them on the PC.
 */
#ifndef CUBE_CONV_H
#define CUBE_CONV_H

#include <stdint.h>
#include <stddef.h>

#define CC_MAX_3D   33
#define CC_MAX_1D   4096
/* Arbitrary 3D grids (e.g. Dehancer's 64^3) above CC_MAX_3D and not on the exact
 * 65/129 lattice cannot be decimated: they are resampled to 33^3 trilinearly,
 * slice by slice, so only one source slice (n*n*3 u16) plus two 33*33*3 resampled
 * slices are ever in memory (~37 KB at n=64). */
#define CC_MAX_RESAMPLE 64
#define CC_LINE_MAX 160

#define CC_GRID     25
#define CC_WORDS    15625

/* Y'CbCr matrix, identical to lut_make.py (KR=0.2289 KB=0.0793), Q16. */
#define CC_KR   15001
#define CC_KB   5197
#define CC_KG   45338
#define CC_A    101070   /* 2*(1-KR)   */
#define CC_B    120678   /* 2*(1-KB)   */
#define CC_IKG  94733    /* 1/KG       */
#define CC_IA   42495    /* 1/(2(1-KR)) */
#define CC_IB   35590    /* 1/(2(1-KB)) */

enum {
    CC_OK = 0,
    CC_E_NOSIZE,      /* data before LUT_xD_SIZE                  */
    CC_E_SIZE,        /* grid size unsupported                    */
    CC_E_TWOSIZE,     /* both 1D and 3D size given / size twice   */
    CC_E_SYNTAX,      /* a number could not be parsed             */
    CC_E_LONGLINE,    /* non-comment line longer than CC_LINE_MAX */
    CC_E_DOMAIN,      /* DOMAIN_MAX <= DOMAIN_MIN                 */
    CC_E_TRUNC,       /* fewer entries than the size promises     */
    CC_E_EXTRA,       /* more entries than the size promises      */
    CC_E_MEM,         /* malloc failed                            */
    CC_E_EMPTY        /* no LUT_xD_SIZE at all                    */
};

static const char *cc_err_str(int e)
{
    switch (e)
    {
        case CC_OK:         return "ok";
        case CC_E_NOSIZE:   return "data before LUT size";
        case CC_E_SIZE:     return "grid size unsupported (3D 2..33, 65/129, or 34..64 resampled; 1D 2..4096)";
        case CC_E_TWOSIZE:  return "LUT size given twice";
        case CC_E_SYNTAX:   return "bad number";
        case CC_E_LONGLINE: return "line too long";
        case CC_E_DOMAIN:   return "bad DOMAIN_MIN/MAX";
        case CC_E_TRUNC:    return "fewer entries than LUT size";
        case CC_E_EXTRA:    return "more entries than LUT size";
        case CC_E_MEM:      return "out of memory";
        case CC_E_EMPTY:    return "no LUT_1D_SIZE/LUT_3D_SIZE";
    }
    return "?";
}

typedef struct {
    int       kind;            /* 0 = none yet, 1 = 1D, 3 = 3D                  */
    int       n;               /* size declared in the file                      */
    int       ne;              /* size actually stored (== n unless decimated)   */
    int       stride;          /* 1, or 2/4 when a 65^3/129^3 grid is decimated  */
    int       resample;        /* 1 = arbitrary grid trilinearly resampled to 33 */
    uint16_t *sl;              /* resample: current source slice, n*n*3          */
    uint16_t *rs_cur;          /* resample: current slice sampled at 33*33 nodes */
    uint16_t *rs_prev;         /* resample: previous slice, same layout          */
    uint16_t *v;               /* ne or ne^3 entries x 3 channels, (q+0.5)/2     */
    uint32_t  expect;          /* entries the file must contain                  */
    uint32_t  count;           /* entries seen                                   */
    int32_t   dmin[3], dmax[3];/* DOMAIN_MIN/MAX in Q16                          */
    int       err;
    uint32_t  clamped;         /* LUT values outside -0.5..1.5 that were clamped */
    char      line[CC_LINE_MAX];
    int       ll;
    int       toolong;
} cc_t;

typedef struct {
    uint32_t in_clamped;       /* stock RGB outside 0..1 that fed the user LUT */
    uint32_t y_sat;            /* output Y clamped to 0..1023                  */
    uint32_t uv_sat;           /* output U/V clamped to +-511                  */
    int      max_dy_vs_stock;  /* only meaningful for identity compose         */
} cc_stats_t;

/* ---- number parsing ------------------------------------------------------ */

static int cc_isspace(char c) { return c == ' ' || c == '\t' || c == '\r'; }

/* Parse one decimal float (optionally signed, with exponent) into Q16.
 * Rejects nan/inf/anything else.  Advances *pp. */
static int cc_num(const char **pp, int32_t *out)
{
    const char *s = *pp;
    int neg = 0, digits = 0, frac = 0, seen = 0, dot = 0, e = 0, p;
    int64_t m = 0, v;

    while (cc_isspace(*s)) s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while ((*s >= '0' && *s <= '9') || *s == '.')
    {
        if (*s == '.')
        {
            if (dot) return 0;
            dot = 1; s++; continue;
        }
        seen = 1;
        if (digits < 12) { m = m * 10 + (*s - '0'); digits++; if (dot) frac++; }
        else if (!dot) e++;                 /* dropped integer digit => x10 */
        s++;
    }
    if (!seen) return 0;
    if (*s == 'e' || *s == 'E')
    {
        int es = 1, ev = 0, any = 0;
        s++;
        if (*s == '-') { es = -1; s++; }
        else if (*s == '+') s++;
        while (*s >= '0' && *s <= '9')
        {
            if (ev < 1000) ev = ev * 10 + (*s - '0');
            s++; any = 1;
        }
        if (!any) return 0;
        e += es * ev;
    }
    if (*s && !cc_isspace(*s) && *s != '\n') return 0;

    p = e - frac;
    v = m * 65536;                          /* m < 1e12 -> < 6.6e16, no overflow */
    if (p > 0)
    {
        while (p-- > 0) { v *= 10; if (v > ((int64_t)1 << 40)) { v = (int64_t)1 << 40; break; } }
    }
    else if (p < 0)
    {
        int64_t d = 1;
        if (p < -17) v = 0;
        else { while (p++ < 0) d *= 10; v = (v + d / 2) / d; }
    }
    if (v > ((int64_t)1 << 30)) v = (int64_t)1 << 30;
    *out = neg ? -(int32_t)v : (int32_t)v;
    *pp = s;
    return 1;
}

/* case-insensitive keyword at start of line followed by space/end */
static const char *cc_kw(const char *s, const char *kw)
{
    while (*kw)
    {
        char a = *s, b = *kw;
        if (a >= 'a' && a <= 'z') a -= 32;
        if (a != b) return NULL;
        s++; kw++;
    }
    if (*s && !cc_isspace(*s)) return NULL;
    return s;
}

/* ---- parser -------------------------------------------------------------- */

static void cc_init(cc_t *c)
{
    int i;
    c->kind = 0; c->n = 0; c->ne = 0; c->stride = 1; c->resample = 0;
    c->v = NULL; c->sl = NULL; c->rs_cur = NULL; c->rs_prev = NULL;
    c->expect = 0; c->count = 0; c->err = CC_OK; c->clamped = 0;
    c->ll = 0; c->toolong = 0;
    for (i = 0; i < 3; i++) { c->dmin[i] = 0; c->dmax[i] = 65536; }
}

static void cc_free(cc_t *c)
{
    if (c->v) free(c->v);
    if (c->sl) free(c->sl);
    if (c->rs_cur) free(c->rs_cur);
    if (c->rs_prev) free(c->rs_prev);
    c->v = NULL; c->sl = NULL; c->rs_cur = NULL; c->rs_prev = NULL;
}

static int cc_set_size(cc_t *c, int kind, int n)
{
    uint32_t cnt;
    if (c->kind) return c->err = CC_E_TWOSIZE;
    c->kind = kind;
    c->n = n;
    c->stride = 1;
    if (kind == 1)
    {
        if (n < 2 || n > CC_MAX_1D) return c->err = CC_E_SIZE;
        c->ne = n;
        c->expect = (uint32_t)n;
        cnt = (uint32_t)n;
    }
    else
    {
        if (n < 2) return c->err = CC_E_SIZE;
        if (n <= CC_MAX_3D) c->ne = n;
        else if (n == 65 || n == 129) { c->stride = (n - 1) / 32; c->ne = 33; }
        else if (n > CC_MAX_3D && n <= CC_MAX_RESAMPLE) { c->resample = 1; c->ne = 33; }
        else return c->err = CC_E_SIZE;
        c->expect = (uint32_t)n * (uint32_t)n * (uint32_t)n;
        cnt = (uint32_t)c->ne * (uint32_t)c->ne * (uint32_t)c->ne;
    }
    c->v = (uint16_t *)malloc((size_t)cnt * 3u * sizeof(uint16_t));
    if (!c->v) return c->err = CC_E_MEM;
    if (c->resample)
    {
        size_t sn = (size_t)n * (size_t)n * 3u;
        size_t rn = 33u * 33u * 3u;
        c->sl     = (uint16_t *)malloc(sn * sizeof(uint16_t));
        c->rs_cur = (uint16_t *)malloc(rn * sizeof(uint16_t));
        c->rs_prev= (uint16_t *)malloc(rn * sizeof(uint16_t));
        if (!c->sl || !c->rs_cur || !c->rs_prev) return c->err = CC_E_MEM;
    }
    return CC_OK;
}

/* Stored as (q + 0.5) / 2 so values in -0.5..1.5 survive: a LUT that overshoots
 * 1.0 between nodes then interpolates like the unclamped float reference. */
static uint16_t cc_q16_to_u16(int32_t q, uint32_t *clamped)
{
    int32_t s = (q + 32768) >> 1;
    if (s < 0)      { (*clamped)++; return 0; }
    if (s > 65535)  { (*clamped)++; return 65535; }
    return (uint16_t)s;
}

/* Bilinear sample of the current source slice at one 33-lattice node, for all
 * three channels. Source position of node i is i*(n-1)/32 in 1/32 units: the
 * integer part selects the source pair, the remainder is the weight (0..31). */
static void cc_resample_slice(cc_t *c)
{
    uint32_t n = (uint32_t)c->n;
    int i, j, k;

    for (j = 0; j < 33; j++)
    {
        uint32_t gq = (uint32_t)j * (n - 1u);
        uint32_t gi = gq / 32u, gf = gq % 32u;
        uint32_t gj = (gi + 1u < n) ? gi + 1u : n - 1u;
        for (i = 0; i < 33; i++)
        {
            uint32_t rq = (uint32_t)i * (n - 1u);
            uint32_t ri = rq / 32u, rf = rq % 32u;
            uint32_t rj = (ri + 1u < n) ? ri + 1u : n - 1u;
            const uint16_t *a00 = c->sl + ((size_t)ri + (size_t)n * (size_t)gi) * 3u;
            const uint16_t *a01 = c->sl + ((size_t)rj + (size_t)n * (size_t)gi) * 3u;
            const uint16_t *a10 = c->sl + ((size_t)ri + (size_t)n * (size_t)gj) * 3u;
            const uint16_t *a11 = c->sl + ((size_t)rj + (size_t)n * (size_t)gj) * 3u;
            uint16_t *dst = c->rs_cur + ((size_t)i + 33u * (size_t)j) * 3u;
            for (k = 0; k < 3; k++)
            {
                uint32_t top = (uint32_t)a00[k] * (32u - rf) + (uint32_t)a01[k] * rf;
                uint32_t bot = (uint32_t)a10[k] * (32u - rf) + (uint32_t)a11[k] * rf;
                dst[k] = (uint16_t)((top * (32u - gf) + bot * gf + 512u) / 1024u);
            }
        }
    }
}

/* Combine the two resampled slices for every target b node that falls between
 * them (or exactly on one of them when the weight is zero). */
static void cc_resample_b(cc_t *c, uint32_t b)
{
    uint32_t n = (uint32_t)c->n;
    int kb, k;

    for (kb = 0; kb < 33; kb++)
    {
        uint32_t sq = (uint32_t)kb * (n - 1u);
        uint32_t fl = sq / 32u, fr = sq % 32u;
        const uint16_t *src;
        uint16_t *dst;

        if (fr == 0)
        {
            if (fl != b) continue;                  /* this slice is the value */
            src = c->rs_cur;
            dst = c->v + (size_t)33u * 33u * 3u * (size_t)kb;
            memcpy(dst, src, 33u * 33u * 3u * sizeof(uint16_t));
            continue;
        }
        if (fl + 1u != b) continue;                 /* not between prev and cur */
        dst = c->v + (size_t)33u * 33u * 3u * (size_t)kb;
        for (k = 0; k < (int)(33u * 33u * 3u); k++)
        {
            uint32_t p = c->rs_prev[k], qq = c->rs_cur[k];
            dst[k] = (uint16_t)((p * (32u - fr) + qq * fr + 16u) / 32u);
        }
    }
    memcpy(c->rs_prev, c->rs_cur, 33u * 33u * 3u * sizeof(uint16_t));
}

static int cc_store(cc_t *c, const int32_t q[3])
{
    uint32_t idx = c->count;
    uint32_t store;
    int k;

    if (idx >= c->expect) return c->err = CC_E_EXTRA;
    c->count++;
    if (c->resample)
    {
        uint32_t n = (uint32_t)c->n;
        uint32_t r = idx % n, g = (idx / n) % n, b = idx / (n * n);
        uint16_t *e = c->sl + ((size_t)r + (size_t)n * (size_t)g) * 3u;
        for (k = 0; k < 3; k++) e[k] = cc_q16_to_u16(q[k], &c->clamped);
        if (r == n - 1u && g == n - 1u) { cc_resample_slice(c); cc_resample_b(c, b); }
        return CC_OK;
    }
    if (c->kind == 1) store = idx;
    else
    {
        uint32_t n = (uint32_t)c->n, s = (uint32_t)c->stride;
        uint32_t r = idx % n, g = (idx / n) % n, b = idx / (n * n);
        if (s > 1 && ((r % s) || (g % s) || (b % s))) return CC_OK;   /* decimated */
        r /= s; g /= s; b /= s;
        store = r + (uint32_t)c->ne * (g + (uint32_t)c->ne * b);
    }
    for (k = 0; k < 3; k++)
        c->v[store * 3u + (uint32_t)k] = cc_q16_to_u16(q[k], &c->clamped);
    return CC_OK;
}

static int cc_line(cc_t *c, const char *s)
{
    const char *r;
    int32_t q[3];
    int k;

    while (cc_isspace(*s)) s++;
    if (!*s || *s == '#') return CC_OK;

    if ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'))
    {
        int32_t sz;
        if ((r = cc_kw(s, "LUT_3D_SIZE")) != NULL || (r = cc_kw(s, "LUT_1D_SIZE")) != NULL)
        {
            int kind = (s[4] == '3' || s[4] == 'D') ? 3 : 1;
            kind = ((s[4] == '1') ? 1 : 3);
            if (!cc_num(&r, &sz)) return c->err = CC_E_SYNTAX;
            return cc_set_size(c, kind, (int)(sz >> 16));
        }
        if ((r = cc_kw(s, "DOMAIN_MIN")) != NULL || (r = cc_kw(s, "DOMAIN_MAX")) != NULL)
        {
            int is_min = (s[7] == 'M' || s[7] == 'm') && (s[8] == 'I' || s[8] == 'i');
            for (k = 0; k < 3; k++)
                if (!cc_num(&r, &q[k])) return c->err = CC_E_SYNTAX;
            for (k = 0; k < 3; k++)
            {
                if (is_min) c->dmin[k] = q[k]; else c->dmax[k] = q[k];
            }
            return CC_OK;
        }
        return CC_OK;                       /* TITLE, LUT_*_INPUT_RANGE, ... */
    }

    if (!c->kind) return c->err = CC_E_NOSIZE;
    r = s;
    for (k = 0; k < 3; k++)
        if (!cc_num(&r, &q[k])) return c->err = CC_E_SYNTAX;
    return cc_store(c, q);
}

/* Feed raw file bytes (any chunking).  Returns CC_OK or the first error. */
static int cc_feed(cc_t *c, const char *buf, uint32_t len)
{
    uint32_t i;
    for (i = 0; i < len && !c->err; i++)
    {
        char ch = buf[i];
        if (ch == '\n')
        {
            c->line[c->ll] = '\0';
            if (c->toolong)
            {
                const char *t = c->line;
                while (cc_isspace(*t)) t++;
                if (*t != '#') c->err = CC_E_LONGLINE;
            }
            else cc_line(c, c->line);
            c->ll = 0; c->toolong = 0;
        }
        else if (c->ll < CC_LINE_MAX - 1) c->line[c->ll++] = ch;
        else c->toolong = 1;
    }
    return c->err;
}

/* Call once after the last chunk: flushes an unterminated last line and checks
 * the entry count and domain. */
static int cc_finish(cc_t *c)
{
    int k;
    if (!c->err && c->ll > 0) cc_feed(c, "\n", 1);
    if (c->err) return c->err;
    if (!c->kind) return c->err = CC_E_EMPTY;
    if (c->count < c->expect) return c->err = CC_E_TRUNC;
    for (k = 0; k < 3; k++)
        if (c->dmax[k] <= c->dmin[k]) return c->err = CC_E_DOMAIN;
    return CC_OK;
}

/* ---- sampling ------------------------------------------------------------ */

static int32_t cc_widen(uint16_t s) { return (int32_t)s * 2 - 32768; }

static int32_t cc_norm(const cc_t *c, int k, int32_t x)
{
    int64_t n;
    if (c->dmin[k] == 0 && c->dmax[k] == 65536) n = x;
    else n = ((int64_t)(x - c->dmin[k]) * 65536) / (int64_t)(c->dmax[k] - c->dmin[k]);
    if (n < 0) n = 0;
    if (n > 65536) n = 65536;
    return (int32_t)n;
}

static void cc_axis(int ne, int32_t x, int *i0, int *i1, int32_t *t)
{
    int64_t pos = (int64_t)x * (ne - 1);
    int a = (int)(pos >> 16);
    int32_t f = (int32_t)(pos & 0xFFFF);
    if (a >= ne - 1) { a = ne - 2; f = 65536; }
    *i0 = a; *i1 = a + 1; *t = f;
}

/* rgb in 0..65536 -> out in 0..65536 */
static void cc_sample(const cc_t *c, const int32_t in[3], int32_t out[3])
{
    int k;
    if (c->kind == 1)
    {
        for (k = 0; k < 3; k++)
        {
            int i0, i1; int32_t t, a, b;
            cc_axis(c->ne, cc_norm(c, k, in[k]), &i0, &i1, &t);
            a = cc_widen(c->v[i0 * 3 + k]);
            b = cc_widen(c->v[i1 * 3 + k]);
            out[k] = a + (int32_t)(((int64_t)(b - a) * t) >> 16);
            if (out[k] < 0) out[k] = 0;
            else if (out[k] > 65536) out[k] = 65536;
        }
        return;
    }
    {
        int ri, rj, gi, gj, bi, bj;
        int32_t rt, gt, bt;
        int64_t acc[3] = {0, 0, 0};
        int dr, dg, db, ne = c->ne;

        cc_axis(ne, cc_norm(c, 0, in[0]), &ri, &rj, &rt);
        cc_axis(ne, cc_norm(c, 1, in[1]), &gi, &gj, &gt);
        cc_axis(ne, cc_norm(c, 2, in[2]), &bi, &bj, &bt);
        for (db = 0; db < 2; db++)
        {
            int32_t wb = db ? bt : 65536 - bt;
            int bb = db ? bj : bi;
            if (!wb) continue;
            for (dg = 0; dg < 2; dg++)
            {
                int32_t wg = dg ? gt : 65536 - gt;
                int gg = dg ? gj : gi;
                if (!wg) continue;
                for (dr = 0; dr < 2; dr++)
                {
                    int32_t wr = dr ? rt : 65536 - rt;
                    int rr = dr ? rj : ri;
                    int64_t w;
                    const uint16_t *e;
                    if (!wr) continue;
                    w = (((int64_t)wr * wg) >> 16) * wb >> 16;
                    e = c->v + ((size_t)rr + (size_t)ne * ((size_t)gg + (size_t)ne * (size_t)bb)) * 3u;
                    acc[0] += w * cc_widen(e[0]);
                    acc[1] += w * cc_widen(e[1]);
                    acc[2] += w * cc_widen(e[2]);
                }
            }
        }
        for (k = 0; k < 3; k++)
        {
            int64_t o = acc[k] >> 16;
            out[k] = (int32_t)(o < 0 ? 0 : (o > 65536 ? 65536 : o));
        }
    }
}

/* ---- Canon word <-> RGB -------------------------------------------------- */

static int32_t cc_s10(uint32_t raw) { return (int32_t)(raw >= 512u ? (int32_t)raw - 1024 : (int32_t)raw); }

static int32_t cc_q10(int32_t v)            /* 10-bit signed -> Q16 (/1023) */
{
    return (int32_t)(((int64_t)v * 65536 + (v >= 0 ? 511 : -511)) / 1023);
}

static void cc_word_to_rgb(uint32_t w, int32_t rgb[3])
{
    int32_t y = (int32_t)((((w >> 20) & 0x3FFu) * 65536u + 511u) / 1023u);
    int32_t u = cc_q10(cc_s10((w >> 10) & 0x3FFu));
    int32_t v = cc_q10(cc_s10(w & 0x3FFu));
    int32_t r = y + (int32_t)(((int64_t)CC_A * v) >> 16);
    int32_t b = y + (int32_t)(((int64_t)CC_B * u) >> 16);
    int64_t gn = (int64_t)y - (((int64_t)CC_KR * r) >> 16) - (((int64_t)CC_KB * b) >> 16);
    int32_t g = (int32_t)((gn * CC_IKG) >> 16);
    rgb[0] = r; rgb[1] = g; rgb[2] = b;
}

static int32_t cc_round10(int64_t q16, int32_t lo, int32_t hi, int *sat)
{
    int64_t x = (q16 * 1023 + 32768) >> 16;
    if (x < lo) { *sat = 1; return lo; }
    if (x > hi) { *sat = 1; return hi; }
    return (int32_t)x;
}

static uint32_t cc_rgb_to_word(const int32_t rgb[3], cc_stats_t *st)
{
    int64_t y = (((int64_t)CC_KR * rgb[0]) + ((int64_t)CC_KG * rgb[1]) + ((int64_t)CC_KB * rgb[2])) >> 16;
    int64_t u = (((int64_t)(rgb[2] - y)) * CC_IB) >> 16;
    int64_t v = (((int64_t)(rgb[0] - y)) * CC_IA) >> 16;
    int sy = 0, su = 0, sv = 0;
    int32_t yq = cc_round10(y, 0, 1023, &sy);
    int32_t uq = cc_round10(u, -511, 511, &su);
    int32_t vq = cc_round10(v, -511, 511, &sv);
    if (st) { if (sy) st->y_sat++; if (su || sv) st->uv_sat++; }
    return ((uint32_t)yq << 20) | (((uint32_t)uq & 0x3FFu) << 10) | ((uint32_t)vq & 0x3FFu);
}

/* Compose the user LUT (or identity when c == NULL) on a stock cube.
 * `in` and `out` may be the same buffer. */
static void cc_compose(const uint32_t *in, uint32_t *out, uint32_t nwords,
                       const cc_t *c, cc_stats_t *st)
{
    uint32_t i;
    for (i = 0; i < nwords; i++)
    {
        int32_t rgb[3], res[3];
        uint32_t w = in[i];
        cc_word_to_rgb(w, rgb);
        if (c)
        {
            int k;
            for (k = 0; k < 3; k++)
            {
                if (rgb[k] < 0)      { rgb[k] = 0;     if (st) st->in_clamped++; }
                else if (rgb[k] > 65536) { rgb[k] = 65536; if (st) st->in_clamped++; }
            }
            cc_sample(c, rgb, res);
            out[i] = cc_rgb_to_word(res, st);
        }
        else out[i] = cc_rgb_to_word(rgb, st);
    }
}

#endif /* CUBE_CONV_H */
