/* fsg_xmp.c - read a Lightroom / Camera Raw .xmp and make a 17^3 cube of it.
 *
 * Two kinds of file come under that name:
 *
 *   a preset    slider values. Adobe does not publish what a slider does, so the
 *               tables in fsg_lr_data.h follow measured Camera Raw renders. Shadows
 *               and Highlights look at the whole photo in Lightroom and can only be
 *               an average here.
 *   a profile   a colour table (dng_rgb_table of Adobe's DNG SDK), packed with zlib
 *               and written in base 85. It is used as it is.
 *
 * What depends on the place in the picture (Clarity, grain, masks) cannot go into
 * a colour table; fsg_xmp_t.skipped says what was left out.
 *
 * All colour work is done in linear ProPhoto RGB, as in Camera Raw.
 */
#include "fsg_import.h"
#include "fsg_lr_data.h"

#ifdef FSG_HOST_TEST
#include <stdlib.h>
#else
#include <dryos.h>
#endif
#include <stddef.h>
#include <string.h>

#define N FSG_IMP_N
#define ARRAY_N(a) ((int)(sizeof (a) / sizeof (a)[0]))
#define TABLE_MAX 33

/* ----------------------------------------------------------------- maths */

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static float mix(float a, float b, float t) { return a + (b - a) * t; }

static float log2_(float x)
{
    union { float f; uint32_t u; } v;
    float t, t2;
    int e;
    v.f = x;
    e = (int)(v.u >> 23) - 127;
    v.u = (v.u & 0x7FFFFFu) | 0x3F800000u;
    if (v.f > 1.41421356f) { v.f *= 0.5f; e++; }
    t = (v.f - 1.0f) / (v.f + 1.0f);
    t2 = t * t;
    return (float)e + t * (2.8853901f + t2 * (0.9617967f + t2 * (0.5770780f + t2 * 0.4121986f)));
}

static float exp2_(float x)
{
    union { float f; uint32_t u; } v;
    int i;
    float f;
    if (x < -30.0f) return 0.0f;
    if (x > 30.0f) x = 30.0f;
    i = (int)(x + 64.5f) - 64;
    f = x - (float)i;
    v.u = (uint32_t)(i + 127) << 23;
    return v.f * (1.0f + f * (0.6931472f + f * (0.2402265f + f * (0.0555041f
               + f * (0.0096181f + f * 0.0013334f)))));
}

static float pow_(float x, float e) { return x <= 1e-9f ? 0.0f : exp2_(e * log2_(x)); }

static float enc(float v)               /* linear -> sRGB curve */
{
    v = clamp01(v);
    return v <= 0.0031308f ? 12.92f * v : 1.055f * pow_(v, 1.0f / 2.4f) - 0.055f;
}

static float dec(float v)
{
    v = clamp01(v);
    return v <= 0.04045f ? v / 12.92f : pow_((v + 0.055f) / 1.055f, 2.4f);
}

static void mul3(const float m[9], const float in[3], float out[3])
{
    int i;
    float a = in[0], b = in[1], c = in[2];
    for (i = 0; i < 3; i++) out[i] = m[i * 3] * a + m[i * 3 + 1] * b + m[i * 3 + 2] * c;
}

/* A table of n even steps at x = 0..1. */
static float at_f(const float *t, int n, float x)
{
    float p = clamp01(x) * (float)(n - 1);
    int i = (int)p;
    if (i > n - 2) i = n - 2;
    return mix(t[i], t[i + 1], p - (float)i);
}
static float at_u16(const uint16_t *t, int n, float x)
{
    float p = clamp01(x) * (float)(n - 1);
    int i = (int)p;
    if (i > n - 2) i = n - 2;
    return mix((float)t[i], (float)t[i + 1], p - (float)i) * (1.0f / 65535.0f);
}
static float at_s16(const int16_t *t, int n, float x)
{
    float p = clamp01(x) * (float)(n - 1);
    int i = (int)p;
    if (i > n - 2) i = n - 2;
    return mix((float)t[i], (float)t[i + 1], p - (float)i);
}

/* Text to a number: sign, digits, point. Good for every slider. */
static float text_num(const char *p)
{
    float v = 0.0f, s = 1.0f;
    int neg = 0;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p == '+' || *p == '-') neg = (*p++ == '-');
    for (; *p >= '0' && *p <= '9'; p++) if (v < 1e6f) v = v * 10.0f + (float)(*p - '0');
    if (*p == '.')
        for (p++; *p >= '0' && *p <= '9'; p++) if (s > 1e-6f) { s *= 0.1f; v += s * (float)(*p - '0'); }
    return neg ? -v : v;
}

/* -------------------------------------------------- the profile's table */

/* A value of Adobe's base 85, taken straight from the file. */
typedef struct
{
    fsg_src_t *src;
    int  end;               /* the quote or '<' that ends the text, 0 = seen */
    int  n, have;           /* bytes left of the current group */
    uint8_t b[4];
    /* bits for inflate */
    uint32_t bits;
    int  nbits;
    int  fail;
} b85_t;

static int b85_digit(int c)
{
    static const char tail[] = ".-:+=^!/*?`'|()[]{}@%$#";
    int i;
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 36;
    for (i = 0; tail[i]; i++) if (tail[i] == c) return 62 + i;
    return -1;
}

/* A character of the text, with &apos; &#39; and the like turned back. */
static int xml_char(fsg_src_t *s, int c)
{
    char e[8];
    int i = 0;
    if (c != '&') return c;
    while ((c = fsg_src_get(s)) >= 0 && c != ';' && i < 7) e[i++] = (char)c;
    e[i] = 0;
    if (!strcmp(e, "apos") || !strcmp(e, "#39") || !strcmp(e, "#x27")) return '\'';
    if (!strcmp(e, "quot") || !strcmp(e, "#34") || !strcmp(e, "#x22")) return '"';
    if (!strcmp(e, "amp")) return '&';
    if (!strcmp(e, "lt")) return '<';
    if (!strcmp(e, "gt")) return '>';
    return ' ';
}

static int b85_byte(b85_t *z)
{
    if (z->n >= z->have)
    {
        uint32_t v = 0, mul = 1;
        int k = 0, i;
        while (k < 5 && z->end)
        {
            int c = fsg_src_get(z->src), d;
            if (c < 0 || c == z->end) { z->end = 0; break; }
            d = b85_digit(xml_char(z->src, c));
            if (d < 0) continue;
            v += (uint32_t)d * mul;
            mul *= 85u;
            k++;
        }
        z->have = k > 1 ? k - 1 : 0;
        z->n = 0;
        for (i = 0; i < 4; i++) z->b[i] = (uint8_t)(v >> (8 * i));
        if (!z->have) return -1;
    }
    return z->b[z->n++];
}

static int bits(b85_t *z, int n)
{
    int v;
    while (z->nbits < n)
    {
        int c = b85_byte(z);
        if (c < 0) { z->fail = 1; return 0; }
        z->bits |= (uint32_t)c << z->nbits;
        z->nbits += 8;
    }
    v = (int)(z->bits & ((1u << n) - 1u));
    z->bits >>= n;
    z->nbits -= n;
    return v;
}

typedef struct { uint16_t count[16]; uint16_t sym[288]; } huff_t;

/* Code lengths to a canonical code. Returns 0 if the lengths are not possible. */
static int huff_make(huff_t *h, const uint8_t *len, int n)
{
    uint16_t off[16];
    int i, left = 1;
    memset(h->count, 0, sizeof h->count);
    for (i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    for (i = 1; i < 16; i++)
    {
        left = left * 2 - h->count[i];
        if (left < 0) return 0;
    }
    off[1] = 0;
    for (i = 1; i < 15; i++) off[i + 1] = (uint16_t)(off[i] + h->count[i]);
    for (i = 0; i < n; i++) if (len[i]) h->sym[off[len[i]]++] = (uint16_t)i;
    return 1;
}

static int huff_get(b85_t *z, const huff_t *h)
{
    int code = 0, first = 0, index = 0, i;
    for (i = 1; i < 16; i++)
    {
        code |= bits(z, 1);
        if (z->fail) return -1;
        if (code - first < h->count[i]) return h->sym[index + code - first];
        index += h->count[i];
        first = (first + h->count[i]) << 1;
        code <<= 1;
    }
    return -1;
}

/* zlib stream -> exactly `size` bytes. 0 = good. */
static int unzip(b85_t *z, uint8_t *out, int size)
{
    static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,
                                        99,115,131,163,195,227,258 };
    static const uint8_t  lext[29]  = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
                                        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const uint8_t  dext[30]  = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,
                                        12,12,13,13 };
    static const uint8_t  order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    struct { huff_t lit, dist; uint8_t len[320]; } *w;
    int pos = 0, last, i, rc = -1, hdr;
    uint32_t a = 1, b = 0, sum;

    hdr = bits(z, 8);
    hdr = hdr * 256 + bits(z, 8);
    if (z->fail || (hdr & 0x0F00) != 0x0800 || hdr % 31 || (hdr & 0x20)) return -1;
    w = malloc(sizeof *w);
    if (!w) return FSG_IMP_E_MEM;

    do
    {
        int type;
        last = bits(z, 1);
        type = bits(z, 2);
        if (z->fail || type == 3) goto done;
        if (type == 0)
        {
            int n;
            z->bits = 0;                        /* never more than 7 bits are waiting */
            z->nbits = 0;
            n = bits(z, 16);
            if (n != (bits(z, 16) ^ 0xFFFF) || z->fail || n > size - pos) goto done;
            while (n--) out[pos++] = (uint8_t)bits(z, 8);
            if (z->fail) goto done;
            continue;
        }
        if (type == 1)
        {
            for (i = 0; i < 288; i++) w->len[i] = (uint8_t)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
            huff_make(&w->lit, w->len, 288);
            memset(w->len, 5, 30);
            huff_make(&w->dist, w->len, 30);
        }
        else
        {
            int nlit = bits(z, 5) + 257, ndist = bits(z, 5) + 1, ncode = bits(z, 4) + 4;
            if (z->fail || nlit > 286 || ndist > 30) goto done;
            memset(w->len, 0, 19);
            for (i = 0; i < ncode; i++) w->len[order[i]] = (uint8_t)bits(z, 3);
            if (!huff_make(&w->lit, w->len, 19)) goto done;
            for (i = 0; i < nlit + ndist; )
            {
                int s = huff_get(z, &w->lit), n, v = 0;
                if (s < 0) goto done;
                if (s < 16) { w->len[i++] = (uint8_t)s; continue; }
                if (s == 16) { if (!i) goto done; v = w->len[i - 1]; n = 3 + bits(z, 2); }
                else n = (s == 17) ? 3 + bits(z, 3) : 11 + bits(z, 7);
                if (z->fail || i + n > nlit + ndist) goto done;
                while (n--) w->len[i++] = (uint8_t)v;
            }
            if (!huff_make(&w->dist, w->len + nlit, ndist)) goto done;
            if (!huff_make(&w->lit, w->len, nlit)) goto done;
        }
        for (;;)
        {
            int s = huff_get(z, &w->lit), n, d;
            if (s < 0) goto done;
            if (s < 256)
            {
                if (pos >= size) goto done;
                out[pos++] = (uint8_t)s;
                continue;
            }
            if (s == 256) break;
            s -= 257;
            if (s >= 29) goto done;
            n = lbase[s] + bits(z, lext[s]);
            s = huff_get(z, &w->dist);
            if (s < 0 || s >= 30) goto done;
            d = dbase[s] + bits(z, dext[s]);
            if (z->fail || d > pos || n > size - pos) goto done;
            for (; n--; pos++) out[pos] = out[pos - d];
        }
    } while (!last);

    if (pos != size) goto done;
    z->bits = 0;
    z->nbits = 0;
    for (sum = 0, i = 0; i < 4; i++) sum = (sum << 8) | (uint32_t)bits(z, 8);
    if (z->fail) goto done;
    for (i = 0; i < size; i++)
    {
        a += out[i]; if (a >= 65521u) a -= 65521u;
        b += a;      if (b >= 65521u) b -= 65521u;
    }
    if (sum == ((b << 16) | a)) rc = 0;
done:
    free(w);
    return rc;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Read a crs:Table_ value up to its end. Keeps it in `set` if it is an RGB table;
 * other kinds (Adobe's hue/saturation tables) are passed over and give OTHER_TABLE. */
#define OTHER_TABLE (-1)
static int read_table(fsg_src_t *src, int end, fsg_xmp_set_t *set, int keep)
{
    b85_t z;
    uint8_t head[4], *t;
    int i, c, rc = FSG_IMP_OK, dims, divs, n;
    uint32_t size;

    memset(&z, 0, sizeof z);
    z.src = src;
    z.end = end;
    for (i = 0; i < 4; i++)
    {
        c = b85_byte(&z);
        if (c < 0) return FSG_IMP_E_TABLE;
        head[i] = (uint8_t)c;
    }
    size = le32(head);
    if (!keep || size > 16u + 6u * TABLE_MAX * TABLE_MAX * TABLE_MAX + 32u)
        rc = keep ? FSG_IMP_E_BIG : FSG_IMP_OK;
    else if (size < 16u + 12u + 28u)
        rc = FSG_IMP_E_TABLE;
    else
    {
        t = malloc(size);
        if (!t) return FSG_IMP_E_MEM;
        i = unzip(&z, t, (int)size);
        if (i) rc = i > 0 ? i : FSG_IMP_E_TABLE;
        else if (le32(t) == 1u)                 /* btt_RGBTable */
        {
            dims = (int)le32(t + 8);
            divs = (int)le32(t + 12);
            n = dims == 3 ? divs * divs * divs : divs;
            if (le32(t + 4) != 1u || (dims != 1 && dims != 3) || divs < 2 ||
                divs > (dims == 3 ? TABLE_MAX : 4096) || size < 16u + 6u * (uint32_t)n + 28u ||
                le32(t + 16 + 6 * n) > 4u || le32(t + 20 + 6 * n) > 4u)
                rc = FSG_IMP_E_TABLE;
            else
            {
                free(set->table);
                set->table = t;
                set->dims = dims;
                set->divs = divs;
                set->primaries = (int)le32(t + 16 + 6 * n);
                set->gamma = (int)le32(t + 20 + 6 * n);
                set->used = 1;
                t = 0;
            }
        }
        else rc = OTHER_TABLE;
        free(t);
    }
    while (z.end) if ((c = fsg_src_get(src)) < 0 || c == z.end) z.end = 0;
    return rc;
}

/* ----------------------------------------------------------- the settings */

enum { K_PCT, K_ONE, K_HUE, K_SPLIT };   /* /100, as is, /360, /100 without `used` */

typedef struct { const char *name; uint16_t off; uint8_t kind; } field_t;

#define F(m) (uint16_t)offsetof(fsg_xmp_set_t, m)
static const field_t fields[] = {
    { "Exposure2012", F(exposure), K_ONE },
    { "Contrast2012", F(contrast), K_PCT },
    { "Highlights2012", F(highlights), K_PCT },
    { "Shadows2012", F(shadows), K_PCT },
    { "Whites2012", F(whites), K_PCT },
    { "Blacks2012", F(blacks), K_PCT },
    { "Vibrance", F(vibrance), K_PCT },
    { "Saturation", F(saturation), K_PCT },
    { "ParametricShadows", F(par[0]), K_PCT },
    { "ParametricDarks", F(par[1]), K_PCT },
    { "ParametricLights", F(par[2]), K_PCT },
    { "ParametricHighlights", F(par[3]), K_PCT },
    { "ParametricShadowSplit", F(split[0]), K_SPLIT },
    { "ParametricMidtoneSplit", F(split[1]), K_SPLIT },
    { "ParametricHighlightSplit", F(split[2]), K_SPLIT },
    { "SplitToningShadowHue", F(grade_hue[0]), K_HUE },
    { "ColorGradeMidtoneHue", F(grade_hue[1]), K_HUE },
    { "SplitToningHighlightHue", F(grade_hue[2]), K_HUE },
    { "ColorGradeGlobalHue", F(grade_hue[3]), K_HUE },
    { "SplitToningShadowSaturation", F(grade_sat[0]), K_PCT },
    { "ColorGradeMidtoneSat", F(grade_sat[1]), K_PCT },
    { "SplitToningHighlightSaturation", F(grade_sat[2]), K_PCT },
    { "ColorGradeGlobalSat", F(grade_sat[3]), K_PCT },
    { "ColorGradeShadowLum", F(grade_lum[0]), K_PCT },
    { "ColorGradeMidtoneLum", F(grade_lum[1]), K_PCT },
    { "ColorGradeHighlightLum", F(grade_lum[2]), K_PCT },
    { "ColorGradeGlobalLum", F(grade_lum[3]), K_PCT },
    { "ColorGradeBlending", F(blending), K_SPLIT },
    { "SplitToningBalance", F(balance), K_SPLIT },
    { "RedHue", F(cal[0][0]), K_PCT },
    { "RedSaturation", F(cal[0][1]), K_PCT },
    { "GreenHue", F(cal[1][0]), K_PCT },
    { "GreenSaturation", F(cal[1][1]), K_PCT },
    { "BlueHue", F(cal[2][0]), K_PCT },
    { "BlueSaturation", F(cal[2][1]), K_PCT },
};
static const field_t bands[] = {        /* followed by a colour name */
    { "HueAdjustment", F(hue), K_PCT },
    { "SaturationAdjustment", F(sat), K_PCT },
    { "LuminanceAdjustment", F(lum), K_PCT },
    { "GrayMixer", F(gray), K_PCT },
};
#undef F
static const char *const band_names[8] = {
    "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple", "Magenta"
};
static const struct { const char *name; int bit; } skips[] = {
    { "Clarity2012", FSG_XMP_NO_DETAIL }, { "Texture", FSG_XMP_NO_DETAIL },
    { "Dehaze", FSG_XMP_NO_DETAIL },      { "GrainAmount", FSG_XMP_NO_GRAIN },
    { "PostCropVignetteAmount", FSG_XMP_NO_VIGNETTE },
    /* Camera Raw 6 and older */
    { "Exposure", FSG_XMP_NO_OLD },       { "FillLight", FSG_XMP_NO_OLD },
    { "HighlightRecovery", FSG_XMP_NO_OLD }, { "Clarity", FSG_XMP_NO_DETAIL },
};
static const char *const local_tags[] = {
    "MaskGroupBasedCorrections", "PaintBasedCorrections", "GradientBasedCorrections",
    "CircularGradientBasedCorrections", "RetouchAreas", "RetouchInfo", "RedEyeInfo",
};

/* What the reader is inside of. */
typedef struct
{
    fsg_xmp_t *x;
    int look;                   /* depth of crs:Look, 0 = outside */
    int local;                  /* depth of a mask list, 0 = outside */
    int curve_depth, curve;     /* depth and number of a ToneCurve list */
    int new_curves;             /* bits: a 2012 curve was there */
    int custom_wb;
    float amount, table_amount;
    int depth;
} ctx_t;

static const char *local_name(const char *n)        /* "crs:Name" -> "Name" */
{
    const char *c = strchr(n, ':');
    return c ? c + 1 : n;
}

static int is_true(const char *v) { return *v == 'T' || *v == 't' || *v == '1'; }

static int curve_index(const char *n, int *is_new)
{
    static const char *const ch[4] = { "", "Red", "Green", "Blue" };
    int i;
    *is_new = !strncmp(n, "ToneCurvePV2012", 15);
    if (*is_new) n += 15;
    else if (!strncmp(n, "ToneCurve", 9)) n += 9;
    else return -1;
    for (i = 0; i < 4; i++) if (!strcmp(n, ch[i])) return i;
    return -1;
}

static void curve_point(fsg_xmp_curve_t *c, const char *v)
{
    float a = text_num(v), b;
    const char *q = strchr(v, ',');
    if (!q || c->n >= FSG_XMP_CURVE_PTS) return;
    b = text_num(q + 1);
    if (a < 0.0f) a = 0.0f;
    if (a > 255.0f) a = 255.0f;
    if (b < 0.0f) b = 0.0f;
    if (b > 255.0f) b = 255.0f;
    if (c->n && (uint8_t)(a + 0.5f) <= c->x[c->n - 1]) return;     /* not in order */
    c->x[c->n] = (uint8_t)(a + 0.5f);
    c->y[c->n++] = (uint8_t)(b + 0.5f);
}

/* One setting, from an attribute or from an element with text in it. */
static void setting(ctx_t *k, const char *full, const char *v)
{
    const char *n = local_name(full);
    fsg_xmp_set_t *s = &k->x->set[k->look ? 1 : 0];
    int i, j;

    if (k->local) return;
    if (k->look && !strcmp(n, "Name") && *v)
    {
        for (i = 0; v[i] && i < (int)sizeof k->x->look_name - 1; i++) k->x->look_name[i] = v[i];
        k->x->look_name[i] = 0;
        return;
    }
    if (k->look && !strcmp(n, "Amount")) { k->amount = text_num(v); return; }
    if (!strcmp(n, "RGBTableAmount")) { k->table_amount = text_num(v); return; }
    if (!strcmp(n, "ConvertToGrayscale"))
    {
        if (is_true(v)) { s->mono = 1.0f; s->used = 1; }
        return;
    }
    if (!strcmp(n, "CameraProfile"))
    {
        for (i = 0; v[i]; i++) if (!strncmp(v + i, "Linear", 6)) k->x->linear_profile = 1;
        return;
    }
    if (!k->look)
    {
        if (!strcmp(n, "WhiteBalance")) { k->custom_wb = !strcmp(v, "Custom"); return; }
        if (!strcmp(n, "Temperature")) { k->x->temperature = text_num(v); return; }
        if (!strcmp(n, "Tint")) { k->x->tint = text_num(v); return; }
    }
    if (!strcmp(n, "PointColors")) { k->x->skipped |= FSG_XMP_NO_POINT; return; }
    for (i = 0; i < ARRAY_N(skips); i++)
        if (!strcmp(n, skips[i].name))
        {
            if (text_num(v) != 0.0f) k->x->skipped |= skips[i].bit;
            return;
        }
    for (i = 0; i < ARRAY_N(fields); i++)
        if (!strcmp(n, fields[i].name))
        {
            float f = text_num(v);
            if (fields[i].kind == K_HUE) f *= 1.0f / 360.0f;
            else if (fields[i].kind != K_ONE) f *= 0.01f;
            *(float *)((char *)s + fields[i].off) = f;
            if (f != 0.0f && (fields[i].kind == K_PCT || fields[i].kind == K_ONE)) s->used = 1;
            return;
        }
    for (i = 0; i < ARRAY_N(bands); i++)
    {
        size_t l = strlen(bands[i].name);
        if (strncmp(n, bands[i].name, l)) continue;
        for (j = 0; j < 8; j++)
            if (!strcmp(n + l, band_names[j]))
            {
                float f = text_num(v) * 0.01f;
                ((float *)((char *)s + bands[i].off))[j] = f;
                if (f != 0.0f && i < 3) s->used = 1;   /* the grey mix needs mono */
            }
        return;
    }
}

static int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* Read text up to `end`, keep the first n - 1 characters. */
static int read_text(fsg_src_t *s, int end, char *b, int n)
{
    int c, i = 0;
    while ((c = fsg_src_get(s)) >= 0 && c != end)
    {
        c = xml_char(s, c);
        if (i < n - 1) b[i++] = (char)c;
    }
    b[i] = 0;
    return c;
}

int fsg_xmp_read(fsg_src_t *src, fsg_xmp_t *x)
{
    ctx_t k;
    struct { char name[64], attr[64], val[200], open[64]; } *w;
    int c, i, rc = FSG_IMP_OK, seen = 0;

    memset(x, 0, sizeof *x);
    x->pivot = 0.46f;           /* Camera Raw picks 0.41 to 0.51 by the photo */
    for (i = 0; i < 2; i++)
    {
        x->set[i].amount = 1.0f;
        x->set[i].split[0] = 0.25f;
        x->set[i].split[1] = 0.50f;
        x->set[i].split[2] = 0.75f;
        x->set[i].blending = -1.0f;     /* not given */
    }
    memset(&k, 0, sizeof k);
    k.x = x;
    k.amount = k.table_amount = 1.0f;
    w = malloc(sizeof *w);
    if (!w) return FSG_IMP_E_MEM;
    w->open[0] = 0;

    c = fsg_src_get(src);
    while (c >= 0 && rc == FSG_IMP_OK)
    {
        int closing = 0, empty = 0;
        if (c != '<')                           /* text of an element */
        {
            if (w->open[0] && !is_space(c))
            {
                i = 0;
                for (; c >= 0 && c != '<'; c = fsg_src_get(src))
                {
                    int v = xml_char(src, c);
                    if (i < (int)sizeof w->val - 1) w->val[i++] = (char)v;
                }
                w->val[i] = 0;
                if (k.curve_depth && !k.local && !strcmp(w->open, "rdf:li"))
                    curve_point(&x->set[k.look ? 1 : 0].curve[k.curve], w->val);
                else if (!strncmp(w->open, "crs:", 4))
                    setting(&k, w->open, w->val);
                w->open[0] = 0;
            }
            else c = fsg_src_get(src);
            continue;
        }

        c = fsg_src_get(src);
        w->open[0] = 0;
        if (c == '?' || c == '!')               /* <?xpacket ..?>, <!-- .. --> */
        {
            int dash = 0, comment = 0;
            c = fsg_src_get(src);
            if (c == '-') comment = 1;
            for (; c >= 0; c = fsg_src_get(src))
            {
                if (c == '>' && (!comment || dash >= 2)) break;
                dash = (c == '-') ? dash + 1 : 0;
            }
            c = fsg_src_get(src);
            continue;
        }
        if (c == '/') { closing = 1; c = fsg_src_get(src); }
        for (i = 0; c >= 0 && !is_space(c) && c != '>' && c != '/'; c = fsg_src_get(src))
            if (i < (int)sizeof w->name - 1) w->name[i++] = (char)c;
        w->name[i] = 0;

        if (closing)
        {
            while (c >= 0 && c != '>') c = fsg_src_get(src);
            if (k.look == k.depth) k.look = 0;
            if (k.local == k.depth) k.local = 0;
            if (k.curve_depth == k.depth) k.curve_depth = 0;
            if (k.depth > 0) k.depth--;
            c = fsg_src_get(src);
            continue;
        }

        k.depth++;
        if (!strcmp(w->name, "crs:Look") && !k.local && !k.look) k.look = k.depth;
        for (i = 0; i < ARRAY_N(local_tags); i++)
            if (!strncmp(w->name, "crs:", 4) && !strcmp(w->name + 4, local_tags[i]) && !k.local)
                k.local = k.depth;
        if (!strncmp(w->name, "crs:ToneCurve", 13) && !k.local)
        {
            int is_new, n = curve_index(w->name + 4, &is_new), bit;
            if (n >= 0)
            {
                bit = 1 << (n + (k.look ? 4 : 0));
                if (is_new || !(k.new_curves & bit))    /* the old curve only without a new one */
                {
                    if (is_new) k.new_curves |= bit;
                    k.curve_depth = k.depth;
                    k.curve = n;
                    x->set[k.look ? 1 : 0].curve[n].n = 0;
                }
            }
        }

        while (c >= 0 && rc == FSG_IMP_OK)      /* attributes */
        {
            while (is_space(c)) c = fsg_src_get(src);
            if (c == '/') { empty = 1; c = fsg_src_get(src); continue; }
            if (c == '>' || c < 0) break;
            for (i = 0; c >= 0 && c != '=' && c != '>' && !is_space(c); c = fsg_src_get(src))
                if (i < (int)sizeof w->attr - 1) w->attr[i++] = (char)c;
            w->attr[i] = 0;
            while (is_space(c)) c = fsg_src_get(src);
            if (c != '=') { if (c == '>') break; rc = FSG_IMP_E_FORMAT; break; }
            do c = fsg_src_get(src); while (is_space(c));
            if (c != '"' && c != '\'') { rc = FSG_IMP_E_FORMAT; break; }
            if (!strncmp(w->attr, "crs:Table_", 10))
            {
                rc = read_table(src, c, &x->set[k.look ? 1 : 0], !k.local);
                seen = 1;
                if (rc == OTHER_TABLE) { x->look_missing = 2; rc = FSG_IMP_OK; }
            }
            else
            {
                if (read_text(src, c, w->val, (int)sizeof w->val) < 0) { rc = FSG_IMP_E_SHORT; break; }
                if (!strncmp(w->attr, "crs:", 4)) { setting(&k, w->attr, w->val); seen = 1; }
                else if (!strncmp(w->attr, "xmlns:crs", 9)) seen = 1;
            }
            c = fsg_src_get(src);
        }
        if (rc != FSG_IMP_OK) break;
        if (c < 0) { rc = FSG_IMP_E_SHORT; break; }
        if (k.local && k.local == k.depth && !empty) x->skipped |= FSG_XMP_NO_LOCAL;
        if (empty)
        {
            if (k.look == k.depth) k.look = 0;
            if (k.local == k.depth) k.local = 0;
            if (k.curve_depth == k.depth) k.curve_depth = 0;
            k.depth--;
        }
        else if (!strncmp(w->name, "crs:Table_", 10))
        {
            rc = read_table(src, '<', &x->set[k.look ? 1 : 0], !k.local);
            seen = 1;
            if (rc == OTHER_TABLE) { x->look_missing = 2; rc = FSG_IMP_OK; }
            /* the '<' of the closing tag is gone; read the rest of that tag */
            while ((c = fsg_src_get(src)) >= 0 && c != '>') { }
            k.depth--;
        }
        else
            memcpy(w->open, w->name, sizeof w->open);
        if (c >= 0) c = fsg_src_get(src);
    }
    free(w);

    if (rc == FSG_IMP_OK && !seen) rc = FSG_IMP_E_FORMAT;
    if (rc == FSG_IMP_OK && k.depth > 0) rc = FSG_IMP_E_SHORT;
    if (rc == FSG_IMP_OK)
    {
        fsg_xmp_set_t *a = &x->set[0], *b = &x->set[1];

        for (i = 0; i < 2; i++)
        {
            fsg_xmp_set_t *s = &x->set[i];
            int j, p;
            for (j = 0; j < 4; j++)
                for (p = 0; p < s->curve[j].n; p++)
                    if (s->curve[j].x[p] != s->curve[j].y[p] ||
                        (p == 0 && s->curve[j].x[0] > 0)) s->used = 1;
            /* Split toning of old presets behaves like Blending 100. */
            if (s->blending < 0.0f) s->blending = 1.0f;
        }
        a->amount = k.table_amount;
        b->amount = k.table_amount * k.amount;
        if (b->amount < 0.0f) b->amount = 0.0f;
        if (b->amount > 2.0f) b->amount = 2.0f;
        if (!k.custom_wb || x->temperature < 2000.0f) x->temperature = 0.0f;
        if (!k.custom_wb) x->tint = 0.0f;
        if (x->tint != 0.0f) x->skipped |= FSG_XMP_NO_TINT;

        /* Adobe's own profiles are the starting point of a normal picture, which is
         * the camera's job here. Any other look is part of the preset. */
        if (!strncmp(x->look_name, "Adobe ", 6) || !strncmp(x->look_name, "Camera ", 7))
        {
            if (b->mono != 0.0f) a->mono = 1.0f, a->used = 1;
            free(b->table);
            memset(b, 0, sizeof *b);
            x->look_missing = 0;
            x->look_name[0] = 0;
        }
        if (x->look_name[0] && !b->used && !x->look_missing) x->look_missing = 1;
        if (!a->used && !b->used)
            rc = x->look_missing == 2 ? FSG_IMP_E_HUETABLE :
                 x->look_missing ? FSG_IMP_E_PROFILE : FSG_IMP_E_EMPTY;
    }
    if (rc != FSG_IMP_OK) fsg_xmp_free(x);
    return rc;
}

void fsg_xmp_free(fsg_xmp_t *x)
{
    int i;
    for (i = 0; i < 2; i++) { free(x->set[i].table); x->set[i].table = 0; }
}

/* ------------------------------------------------------- the colour work */

static const float srgb_to_pro[9] = {
    0.5293459f, 0.3300728f, 0.1405813f,
    0.0983743f, 0.8734611f, 0.0281646f,
    0.0168832f, 0.1176725f, 0.8654443f,
};
static const float pro_to_srgb[9] = {
    2.0340759f, -0.7273342f, -0.3067418f,
    -0.2288132f, 1.2317301f, -0.0029168f,
    -0.0085698f, -0.1532866f, 1.1618564f,
};
/* ProPhoto to the space of a table and back: Adobe RGB, Display P3, Rec. 2020. */
static const float table_space[3][2][9] = {
    { { 1.3896414f, -0.1694550f, -0.2201864f, -0.2288268f, 1.2317534f, -0.0029266f,
        -0.0176251f, -0.0962580f, 1.1138831f },
      { 0.7401223f, 0.1132767f, 0.1466010f, 0.1375510f, 0.8330699f, 0.0293791f,
        0.0235977f, 0.0737835f, 0.9026188f } },
    { { 1.6325645f, -0.3797686f, -0.2527959f, -0.1537019f, 1.1667131f, -0.0130112f,
        0.0103933f, -0.0628079f, 1.0524146f },
      { 0.6316912f, 0.2139282f, 0.1543806f, 0.0832043f, 0.8858575f, 0.0309382f,
        -0.0012727f, 0.0507551f, 0.9505176f } },
    { { 1.2006506f, -0.0575637f, -0.1430869f, -0.0699434f, 1.0806280f, -0.0106845f,
        0.0055415f, -0.0407826f, 1.0352410f },
      { 0.8351932f, 0.0488653f, 0.1159414f, 0.0540346f, 0.9289099f, 0.0170555f,
        -0.0023420f, 0.0363322f, 0.9660099f } },
};
static const float luma[3] = { 0.2880402f, 0.7118741f, 0.0000857f };

#define TONE_N  257
#define GRADE_N 65

/* The curves of one set, worked out once. */
typedef struct
{
    float tone[TONE_N];         /* sRGB-coded in and out */
    float chan[3][TONE_N];
    float grade[3][GRADE_N];    /* gain over channel^(1/2.2) */
    float cal[9];
    int   has_tone, has_chan, has_grade, has_cal, has_hsl;
} plan_t;

/* Exposure: along Camera Raw's own curve from scene light to picture. */
static float expose(float v, float ev)
{
    const int n = ARRAY_N(lr_base);
    float s = v * 65535.0f, p;
    int i;
    if (s < (float)lr_base[0])
        return clamp01(dec(v) * exp2_(ev)) <= 0.0f ? 0.0f : enc(dec(v) * exp2_(ev));
    for (i = 0; i < n - 2 && s > (float)lr_base[i + 1]; i++) { }
    p = (float)i + (s - (float)lr_base[i]) / (float)(lr_base[i + 1] - lr_base[i]) + ev * 2.0f;
    if (p < 0.0f) return enc(dec((float)lr_base[0] / 65535.0f) * exp2_(p * 0.5f));
    if (p >= (float)(n - 1)) return 1.0f;
    i = (int)p;
    return mix((float)lr_base[i], (float)lr_base[i + 1], p - (float)i) / 65535.0f;
}

/* The picture without that curve, as a linear profile shows it. A look made on such a
 * profile brings its own contrast, which would come on top of the camera's. */
static float flat(float v)
{
    const int n = ARRAY_N(lr_base);
    float s = v * 65535.0f, ev;
    int i;
    if (s <= (float)lr_base[0]) ev = 0.0f;
    else
    {
        for (i = 0; i < n - 2 && s > (float)lr_base[i + 1]; i++) { }
        ev = (float)i + (s - (float)lr_base[i]) / (float)(lr_base[i + 1] - lr_base[i]);
    }
    s = enc(0.18f * exp2_(ev * 0.5f - 8.0f));
    return ev > 0.0f ? s : s * v * 65535.0f / (float)lr_base[0];
}

/* A slider with measured curves at -100, -50, +50 and +100. */
static float slide(const uint16_t t[4][33], float v, float a)
{
    float b = (a < 0.0f ? -a : a) * 2.0f, y1, y2;
    if (a == 0.0f) return v;
    if (b > 2.0f) b = 2.0f;
    y1 = at_u16(t[a < 0.0f ? 1 : 2], 33, v);
    if (b <= 1.0f) return mix(v, y1, b);
    y2 = at_u16(t[a < 0.0f ? 0 : 3], 33, v);
    return mix(y1, y2, b - 1.0f);
}

/* A region of the parametric curve. The curves were measured with the splits at
 * 25, 50 and 75; `power` bends the axis so that a moved split lands there. */
static float region(const uint16_t t[4][33], float v, float a, float power)
{
    if (power != 1.0f) v = pow_(v, power);
    v = slide(t, v, a);
    return power != 1.0f ? pow_(v, 1.0f / power) : v;
}

static float split_power(float at)
{
    if (at > 0.499f && at < 0.501f) return 1.0f;
    return -1.0f / log2_(at < 0.05f ? 0.05f : at > 0.95f ? 0.95f : at);
}

/* Shadows and Highlights act on their side of the middle split only, Darks and
 * Lights everywhere. */
static float parametric(const fsg_xmp_set_t *s, float v)
{
    float m = s->split[1], t;
    if (m < 0.05f || m > 0.95f) m = 0.5f;
    if (s->par[0] != 0.0f && v < m)
    {
        float p = split_power(s->split[0] / m);
        t = pow_(v / m, p) * 0.5f;
        t = slide(lr_tone[3], t, s->par[0]) * 2.0f;
        v = m * pow_(clamp01(t), 1.0f / p);
    }
    else if (s->par[3] != 0.0f && v > m)
    {
        float p = split_power((s->split[2] - m) / (1.0f - m));
        t = 0.5f + 0.5f * pow_((v - m) / (1.0f - m), p);
        t = slide(lr_tone[6], t, s->par[3]) * 2.0f - 1.0f;
        v = m + (1.0f - m) * pow_(clamp01(t), 1.0f / p);
    }
    if (s->par[1] != 0.0f) v = region(lr_tone[4], v, s->par[1], split_power(m));
    if (s->par[2] != 0.0f) v = region(lr_tone[5], v, s->par[2], split_power(m));
    return v;
}

/* The natural cubic spline Lightroom draws through the points. */
static void curve_lut(const fsg_xmp_curve_t *c, float *out)
{
    float m[FSG_XMP_CURVE_PTS], u[FSG_XMP_CURVE_PTS];
    int n = c->n, i, k;
    m[0] = u[0] = 0.0f;
    for (i = 1; i < n - 1; i++)
    {
        float h0 = (float)(c->x[i] - c->x[i - 1]), h1 = (float)(c->x[i + 1] - c->x[i]);
        float s = h0 / (h0 + h1), p = s * m[i - 1] + 2.0f;
        float d = (float)(c->y[i + 1] - c->y[i]) / h1 - (float)(c->y[i] - c->y[i - 1]) / h0;
        m[i] = (s - 1.0f) / p;
        u[i] = (6.0f * d / (h0 + h1) - s * u[i - 1]) / p;
    }
    m[n - 1] = 0.0f;
    for (i = n - 2; i >= 0; i--) m[i] = m[i] * m[i + 1] + u[i];
    for (i = 0, k = 0; i < TONE_N; i++)
    {
        float x = (float)i * 255.0f / (float)(TONE_N - 1), h, a, b, y;
        while (k < n - 2 && x > (float)c->x[k + 1]) k++;
        if (x <= (float)c->x[0]) y = (float)c->y[0];
        else if (x >= (float)c->x[n - 1]) y = (float)c->y[n - 1];
        else
        {
            h = (float)(c->x[k + 1] - c->x[k]);
            a = ((float)c->x[k + 1] - x) / h;
            b = 1.0f - a;
            y = a * (float)c->y[k] + b * (float)c->y[k + 1]
              - (a * b * (1.0f + a) * m[k] + a * b * (1.0f + b) * m[k + 1]) * h * h * (1.0f / 6.0f);
        }
        out[i] = clamp01(y * (1.0f / 255.0f));
    }
}

/* log2 gain and tint of colour grading for a channel value given as value^(1/2.2). */
static float grade_lum(const fsg_xmp_set_t *s, float e)
{
    float g = 0.0f;
    int r;
    for (r = 0; r < 4; r++)
    {
        float a = s->grade_lum[r], b = (a < 0.0f ? -a : a) * 2.0f, y;
        if (a == 0.0f) continue;
        if (b > 2.0f) b = 2.0f;
        y = at_s16(lr_lum[r][a < 0.0f ? 1 : 2], 17, e);
        g += b <= 1.0f ? y * b : mix(y, at_s16(lr_lum[r][a < 0.0f ? 0 : 3], 17, e), b - 1.0f);
    }
    return exp2_(g * (1.0f / 2048.0f));
}

static float tint_at(const int16_t t[4][3], int c, float sat)
{
    float p = clamp01(sat) * 4.0f;
    int i = (int)p;
    if (i > 3) i = 3;
    return mix(i ? (float)t[i - 1][c] : 0.0f, (float)t[i][c], p - (float)i);
}

static float grade_tint(const fsg_xmp_set_t *s, int c, float e)
{
    float g = 1.0f, bl = clamp01(s->blending) * 2.0f, ba = (clamp01(s->balance * 0.5f + 0.5f)) * 4.0f;
    int r, i = bl >= 1.0f ? 1 : 0, j = ba >= 3.0f ? 3 : (int)ba;
    bl -= (float)i;
    ba -= (float)j;
    for (r = 0; r < 4; r++)
    {
        float h = s->grade_hue[r], a, p;
        int k;
        if (s->grade_sat[r] == 0.0f) continue;
        h = (h - (float)(int)h) * 12.0f;
        k = (int)h % 12;
        a = mix(tint_at(lr_tint[r][k], c, s->grade_sat[r]),
                tint_at(lr_tint[r][(k + 1) % 12], c, s->grade_sat[r]), h - (float)(int)h);
        if (r == 3) p = at_s16(lr_prof_global, 17, e);
        else p = mix(mix(at_s16(lr_prof[r][i][j], 17, e), at_s16(lr_prof[r][i][j + 1], 17, e), ba),
                     mix(at_s16(lr_prof[r][i + 1][j], 17, e), at_s16(lr_prof[r][i + 1][j + 1], 17, e), ba), bl);
        a = 1.0f + a * p * (1.0f / (8192.0f * 8192.0f));
        g *= a < 0.05f ? 0.05f : a;
    }
    return g;
}

static void make_plan(const fsg_xmp_set_t *s, float pivot, plan_t *p)
{
    float curve[TONE_N], warp = 1.0f, top = 0.0f;
    int i, j, k, r;

    memset(p, 0, sizeof *p);
    if (s->contrast != 0.0f && pivot > 0.0f)
    {
        /* where the measured curve crosses the diagonal */
        for (i = 12; i < 26 && (int)lr_tone[0][3][i] < i * 65535 / 32; i++) { }
        top = (float)i;
        {
            float d1 = (float)lr_tone[0][3][i] - top * 2047.97f;
            float d0 = (float)lr_tone[0][3][i - 1] - (top - 1.0f) * 2047.97f;
            top = (top - d1 / (d1 - d0)) / 32.0f;
        }
        warp = log2_(top) / log2_(pivot);
    }
    if (s->curve[0].n >= 2) curve_lut(&s->curve[0], curve);
    for (i = 0; i < TONE_N; i++)
    {
        float v = (float)i / (float)(TONE_N - 1), v0 = v;
        if (s->exposure != 0.0f) v = expose(v, s->exposure);
        v = slide(lr_tone[1], v, s->whites);
        v = slide(lr_tone[2], v, s->blacks);
        for (j = 0; j < 2; j++)
        {
            float a = j ? s->shadows : s->highlights, y;
            if (a == 0.0f) continue;
            y = at_u16(lr_local[j][a > 0.0f], 33, v);
            v = mix(v, y, a < 0.0f ? (a < -1.0f ? 1.0f : -a) : a > 1.0f ? 1.0f : a);
        }
        if (s->contrast != 0.0f)
            v = pow_(slide(lr_tone[0], pow_(v, warp), s->contrast), 1.0f / warp);
        v = parametric(s, v);
        if (s->curve[0].n >= 2) v = at_f(curve, TONE_N, v);
        p->tone[i] = v;
        if (v - v0 > 1e-4f || v0 - v > 1e-4f) p->has_tone = 1;
    }
    for (i = 1; i < TONE_N; i++) if (p->tone[i] < p->tone[i - 1] && s->curve[0].n < 2) p->tone[i] = p->tone[i - 1];

    for (j = 0; j < 3; j++)
    {
        if (s->curve[j + 1].n >= 2) { curve_lut(&s->curve[j + 1], p->chan[j]); p->has_chan = 1; }
        else for (i = 0; i < TONE_N; i++) p->chan[j][i] = (float)i / (float)(TONE_N - 1);
    }

    for (i = 0; i < 9; i++) p->cal[i] = (i % 4) ? 0.0f : 1.0f;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 2; j++)
        {
            float a = s->cal[i][j], b = (a < 0.0f ? -a : a) * 2.0f;
            int near_ = a < 0.0f ? 1 : 2, far_ = a < 0.0f ? 0 : 3;
            if (a == 0.0f) continue;
            if (b > 2.0f) b = 2.0f;
            p->has_cal = 1;
            for (r = 0; r < 3; r++)
            {
                float ab[2];
                for (k = 0; k < 2; k++)
                {
                    float n1 = (float)lr_cal[i][j][near_][k][r], n2 = (float)lr_cal[i][j][far_][k][r];
                    ab[k] = (b <= 1.0f ? n1 * b : mix(n1, n2, b - 1.0f)) * 1e-4f;
                }
                p->cal[r * 3] += ab[0];
                p->cal[r * 3 + 1] -= ab[0] + ab[1];
                p->cal[r * 3 + 2] += ab[1];
            }
        }

    for (r = 0; r < 4; r++) if (s->grade_sat[r] != 0.0f || s->grade_lum[r] != 0.0f) p->has_grade = 1;
    if (p->has_grade)
        for (i = 0; i < GRADE_N; i++)
        {
            float e = (float)i / (float)(GRADE_N - 1), g = grade_lum(s, e), e2;
            e2 = clamp01(e * pow_(g, 1.0f / 2.2f));
            for (j = 0; j < 3; j++) p->grade[j][i] = g * grade_tint(s, j, e2);
        }
    for (i = 0; i < 8; i++) if (s->hue[i] != 0.0f || s->sat[i] != 0.0f || s->lum[i] != 0.0f) p->has_hsl = 1;
}

/* A curve on the brightest and the darkest channel; the middle one keeps its place
 * between them, which keeps the hue. */
static void tone_rgb(const float *lut, float p[3])
{
    int hi = 0, lo = 0, md, i;
    float e[3], fh, fl;
    for (i = 0; i < 3; i++) e[i] = enc(p[i]);
    for (i = 1; i < 3; i++) { if (e[i] > e[hi]) hi = i; if (e[i] < e[lo]) lo = i; }
    fh = at_f(lut, TONE_N, e[hi]);
    fl = at_f(lut, TONE_N, e[lo]);
    if (hi == lo) { p[0] = p[1] = p[2] = dec(fh); return; }
    md = 3 - hi - lo;
    p[md] = dec(fl + (fh - fl) * (e[md] - e[lo]) / (e[hi] - e[lo]));
    p[hi] = dec(fh);
    p[lo] = dec(fl);
}

typedef struct { float h, s, v; } hsv_t;

static hsv_t to_hsv(const float p[3])
{
    hsv_t o;
    float mx = p[0], mn = p[0], c;
    int i;
    for (i = 1; i < 3; i++) { if (p[i] > mx) mx = p[i]; if (p[i] < mn) mn = p[i]; }
    c = mx - mn;
    o.v = mx;
    o.s = mx > 1e-6f ? c / mx : 0.0f;
    if (c < 1e-6f) o.h = 0.0f;
    else if (mx == p[0]) { o.h = (p[1] - p[2]) / c; if (o.h < 0.0f) o.h += 6.0f; }
    else if (mx == p[1]) o.h = (p[2] - p[0]) / c + 2.0f;
    else o.h = (p[0] - p[1]) / c + 4.0f;
    o.h *= 60.0f;
    return o;
}

/* The two colour bands a hue lies between: weight 1 - w of `i`, w of `i + 1`. */
static int band(float h, float *w)
{
    static const float centre[9] = { 0, 30, 55, 95, 160, 230, 275, 330, 360 };
    int i = 0;
    float u;
    while (i < 7 && h >= centre[i + 1]) i++;
    u = (h - centre[i]) / (centre[i + 1] - centre[i]);
    *w = clamp01(u * u * (3.0f - 2.0f * u));
    return i;
}
static float band_mix(const float t[8], int i, float w) { return mix(t[i], t[(i + 1) & 7], w); }

static void around(float p[3], float y, float k)
{
    int i;
    for (i = 0; i < 3; i++) p[i] = clamp01(y + (p[i] - y) * k);
}

/* The numbers below are fitted to the same Camera Raw renders as fsg_lr_data.h. */
static void saturate_vib(float p[3], float sat, float vib)
{
    static const float up[8] = { 0.757f, 0.772f, 1.298f, 1.267f, 1.172f, 1.228f, 1.303f, 0.940f };
    static const float dn[8] = { 0.844f, 0.849f, 0.791f, 0.857f, 0.873f, 0.950f, 0.921f, 0.863f };
    float y;
    if (vib != 0.0f)
    {
        hsv_t c = to_hsv(p);
        float w, k, a;
        int i = band(c.h, &w);
        y = p[0] * luma[0] + p[1] * luma[1] + p[2] * luma[2];
        if (vib > 0.0f) { a = 0.886f; k = band_mix(up, i, w) * pow_(1.0f - c.s, 0.903f); }
        else { a = 0.407f; k = band_mix(dn, i, w) + c.s * (0.037f - 0.417f * c.s); }
        around(p, mix(y, c.v, a), 1.0f + vib * k);
    }
    if (sat != 0.0f)
    {
        y = p[0] * luma[0] + p[1] * luma[1] + p[2] * luma[2];
        around(p, y, 1.0f + sat);
    }
}

static void mixer(const fsg_xmp_set_t *s, float p[3])
{
    hsv_t c = to_hsv(p);
    float w, dh, ds, dl, v = c.v, sa = c.s, ch, h, f, a, b, m;
    int i;
    if (c.s <= 0.0f) return;
    i = band(c.h, &w);
    dh = band_mix(s->hue, i, w);
    ds = band_mix(s->sat, i, w);
    dl = band_mix(s->lum, i, w);
    if (dl < 0.0f)
    {
        v *= exp2_(-3.812f * pow_(-dl, 1.6f) * pow_(c.s, 0.748f));
        sa *= exp2_(-dl * 4.542f * c.s * (1.0f - c.s));
    }
    else if (dl > 0.0f)
    {
        v *= exp2_(1.508f * pow_(dl, 0.79f) * pow_(c.s, 0.581f) * (1.0f - 0.551f * c.v));
        sa *= exp2_(-dl * 3.289f * c.s * (1.0f - c.s));
    }
    v = clamp01(v);
    ch = clamp01(sa) * v;
    if (ds < 0.0f) { v += 0.5f * ch * ds; ch *= 1.0f + (ds < -1.0f ? -1.0f : ds); }
    else if (ds > 0.0f) ch *= 1.0f + 1.166f * ds * pow_(1.0f - clamp01(sa), 0.935f);
    if (ch > v) ch = v;
    h = c.h + 39.582f * dh;
    if (h < 0.0f) h += 360.0f;
    if (h >= 360.0f) h -= 360.0f;
    h *= 1.0f / 60.0f;
    i = (int)h;
    f = h - (float)i;
    m = v - ch;
    a = v - ch * f;
    b = v - ch * (1.0f - f);
    switch (i)
    {
    case 0:  p[0] = v; p[1] = b; p[2] = m; break;
    case 1:  p[0] = a; p[1] = v; p[2] = m; break;
    case 2:  p[0] = m; p[1] = v; p[2] = b; break;
    case 3:  p[0] = m; p[1] = a; p[2] = v; break;
    case 4:  p[0] = b; p[1] = m; p[2] = v; break;
    default: p[0] = v; p[1] = m; p[2] = a; break;
    }
}

static void to_gray(const fsg_xmp_set_t *s, float p[3])
{
    hsv_t c = to_hsv(p);
    float w, m, s2 = c.s * c.s, s10 = s2 * s2 * s2 * s2 * s2, y;
    int i = band(c.h, &w);
    m = band_mix(s->gray, i, w);
    y = p[0] * luma[0] + p[1] * luma[1] + p[2] * luma[2];
    if (m != 0.0f)
        y *= exp2_(m * ((m < 0.0f ? 2.5f : 1.0f) * pow_(c.s, 1.2f) + (m < 0.0f ? 3.0f : 2.0f) * s10));
    p[0] = p[1] = p[2] = clamp01(y);
}

/* ---- the profile's table */

static float table_gamma(int g, float v)
{
    v = clamp01(v);
    switch (g)
    {
    case 0:  return v;
    case 1:  return enc(v);
    case 2:  return pow_(v, 1.0f / 1.8f);
    case 3:  return pow_(v, 1.0f / 2.2f);
    default: return v < 0.01805397f ? 4.5f * v : 1.0992968f * pow_(v, 0.45f) - 0.0992968f;
    }
}
static float table_ungamma(int g, float v)
{
    v = clamp01(v);
    switch (g)
    {
    case 0:  return v;
    case 1:  return dec(v);
    case 2:  return pow_(v, 1.8f);
    case 3:  return pow_(v, 2.2f);
    default: return v < 0.0812429f ? v / 4.5f : pow_((v + 0.0992968f) / 1.0992968f, 1.0f / 0.45f);
    }
}

/* One stored value: the difference from "no change", modulo 65536. */
static float table_at(const fsg_xmp_set_t *s, int index, int c, int axis)
{
    const uint8_t *q = s->table + 16 + (index * 3 + c) * 2;
    uint32_t same = ((uint32_t)axis * 0xFFFFu + ((uint32_t)s->divs >> 1)) / (uint32_t)(s->divs - 1);
    return (float)(uint16_t)((uint32_t)(q[0] | (q[1] << 8)) + same) * (1.0f / 65535.0f);
}

static void apply_table(const fsg_xmp_set_t *s, float p[3])
{
    float t[3], f[3], o[3];
    int i[3], c, k, d = s->divs;

    if (s->primaries == 0) mul3(pro_to_srgb, p, t);
    else if (s->primaries == 2) memcpy(t, p, sizeof t);
    else mul3(table_space[s->primaries == 1 ? 0 : s->primaries - 2][0], p, t);
    for (c = 0; c < 3; c++)
    {
        float v;
        t[c] = table_gamma(s->gamma, t[c]);
        v = t[c] * (float)(d - 1);
        i[c] = (int)v;
        if (i[c] > d - 2) i[c] = d - 2;
        f[c] = v - (float)i[c];
        o[c] = 0.0f;
    }
    if (s->dims == 1)
        for (c = 0; c < 3; c++)
            o[c] = mix(table_at(s, i[c], c, i[c]), table_at(s, i[c] + 1, c, i[c] + 1), f[c]);
    else
        for (k = 0; k < 8; k++)                 /* trilinear; red is the slowest index */
        {
            int a[3];
            float w = 1.0f;
            for (c = 0; c < 3; c++)
            {
                int up = (k >> c) & 1;
                a[c] = i[c] + up;
                w *= up ? f[c] : 1.0f - f[c];
            }
            if (w <= 0.0f) continue;
            for (c = 0; c < 3; c++) o[c] += w * table_at(s, (a[0] * d + a[1]) * d + a[2], c, a[c]);
        }
    for (c = 0; c < 3; c++) o[c] = table_ungamma(s->gamma, mix(t[c], o[c], s->amount));
    if (s->primaries == 0) mul3(srgb_to_pro, o, p);
    else if (s->primaries == 2) memcpy(p, o, sizeof o);
    else mul3(table_space[s->primaries == 1 ? 0 : s->primaries - 2][1], o, p);
    for (c = 0; c < 3; c++) p[c] = clamp01(p[c]);
}

static void apply_set(const fsg_xmp_set_t *s, const plan_t *q, float p[3])
{
    int c;
    if (q->has_cal)
    {
        mul3(q->cal, p, p);
        for (c = 0; c < 3; c++) p[c] = clamp01(p[c]);
    }
    if (q->has_tone) tone_rgb(q->tone, p);
    if (q->has_chan)
        for (c = 0; c < 3; c++) p[c] = dec(at_f(q->chan[c], TONE_N, enc(p[c])));
    if (s->mono != 0.0f) to_gray(s, p);
    else
    {
        saturate_vib(p, s->saturation, s->vibrance);
        if (q->has_hsl) mixer(s, p);
    }
    if (s->table) apply_table(s, p);
    if (q->has_grade)
        for (c = 0; c < 3; c++)
            p[c] = clamp01(p[c] * at_f(q->grade[c], GRADE_N, pow_(p[c], 1.0f / 2.2f)));
}

int fsg_xmp_bake(const fsg_xmp_t *x, uint8_t *out, void (*yield)(void))
{
    struct { plan_t set[2]; float flat[TONE_N]; } *q = malloc(sizeof *q);
    int r, g, b, c, i;
    if (!q) return FSG_IMP_E_MEM;
    for (i = 0; i < 2; i++) make_plan(&x->set[i], x->pivot, &q->set[i]);
    if (x->linear_profile)
        for (i = 0; i < TONE_N; i++) q->flat[i] = flat((float)i / (float)(TONE_N - 1));
    for (b = 0; b < N; b++)
    {
        for (g = 0; g < N; g++)
            for (r = 0; r < N; r++)
            {
                float v[3], p[3];
                v[0] = dec((float)r * (1.0f / 16.0f));
                v[1] = dec((float)g * (1.0f / 16.0f));
                v[2] = dec((float)b * (1.0f / 16.0f));
                mul3(srgb_to_pro, v, p);
                if (x->linear_profile) tone_rgb(q->flat, p);
                for (i = 0; i < 2; i++) if (x->set[i].used) apply_set(&x->set[i], &q->set[i], p);
                mul3(pro_to_srgb, p, v);
                for (c = 0; c < 3; c++) *out++ = (uint8_t)(enc(v[c]) * 255.0f + 0.5f);
            }
        if (yield) yield();
    }
    free(q);
    return FSG_IMP_OK;
}
