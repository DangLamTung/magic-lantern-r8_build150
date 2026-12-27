/* look_xmp.c - read a Lightroom / Camera Raw .xmp and make a 17^3 cube of it.
 *
 * Two kinds of file come under that name:
 *
 *   a preset    slider values. Adobe does not publish what a slider does, so the
 *               tables in look_lr_data.h follow measured Camera Raw renders. Shadows
 *               and Highlights look at the whole photo in Lightroom and can only be
 *               an average here.
 *   a profile   a colour table (dng_rgb_table or the older dng_look_table of Adobe's
 *               DNG SDK), packed with zlib and written in base 85. It is used as it is.
 *
 * What depends on the place in the picture (Clarity, grain, masks) cannot go into
 * a colour table; look_xmp_t.skipped says what was left out.
 *
 * All colour work is done in linear ProPhoto RGB, as in Camera Raw.
 */
#include "look_read.h"
#include "look_lr_data.h"

#ifdef LOOK_HOST_TEST
#include <stdlib.h>
#else
#include <dryos.h>
#endif
#include <stddef.h>
#include <string.h>

#define N LOOK_N
#define ARRAY_N(a) ((int)(sizeof (a) / sizeof (a)[0]))
#define TABLE_MAX 64                /* Camera Raw itself passes over larger ones */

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

#define HUE_MAX (36 * 32 * 16)      /* the SDK's own limit for a look table */

/* A value of Adobe's base 85, taken straight from the file. */
typedef struct
{
    look_src_t *src;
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
static int xml_char(look_src_t *s, int c)
{
    char e[8];
    int i = 0;
    if (c != '&') return c;
    while ((c = look_src_get(s)) >= 0 && c != ';' && i < 7) e[i++] = (char)c;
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
            int c = look_src_get(z->src), d;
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
    if (!w) return LOOK_E_MEM;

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

/* A double between 0 and 2, taken apart by hand: the camera has no double maths. */
static float stored_amount(const uint8_t *p)
{
    uint32_t hi = le32(p + 4);
    int e = (int)(hi >> 20) - 1023;             /* over 1000 when negative */
    if (e > 1000 || e < -20) return 0.0f;
    if (e > 0) return 2.0f;
    return exp2_((float)e) * (1.0f + (float)(hi & 0xFFFFFu) * (1.0f / 1048576.0f));
}

/* Check an unpacked record and give it to `set`. Returns 0 if it is not good. */
static int take_table(look_xmp_set_t *set, uint8_t *t, uint32_t size)
{
    uint32_t type = le32(t), version = le32(t + 4), d[3], n;
    int i;

    for (i = 0; i < 3; i++) d[i] = le32(t + 8 + 4 * i);
    if (type == 1)                              /* RGB table: 16-bit differences */
    {
        const uint8_t *e;
        if (version != 1 || (d[0] != 1 && d[0] != 3) || d[1] < 2 || d[1] > (d[0] == 3 ? TABLE_MAX : 4096))
            return 0;
        n = 16 + 6 * (d[0] == 3 ? d[1] * d[1] * d[1] : d[1]);
        e = t + n;
        if (size < n + 28 || le32(e) > 4 || le32(e + 4) > 4) return 0;
        free(set->table);
        set->table = t;
        set->dims = (int)d[0];
        set->divs = (int)d[1];
        set->primaries = (int)le32(e);
        set->gamma = (int)le32(e + 4);
        set->table_min = stored_amount(e + 12);
        set->table_max = stored_amount(e + 20);
    }
    else if (type == 0)                         /* look table: hue, saturation and value */
    {
        if ((version != 1 && version != 2) || !d[0] || !d[1] || !d[2] ||
            d[0] > 360 || d[1] > 256 || d[2] > 256 || d[0] * d[1] * d[2] > HUE_MAX)
            return 0;
        n = 20 + 12 * d[0] * d[1] * d[2];
        if (size < n + (version == 2 ? 20 : 4) || le32(t + n) > 1) return 0;
        free(set->hue_table);
        set->hue_table = t;
        for (i = 0; i < 3; i++) set->hue_dims[i] = (int)d[i];
        set->hue_srgb = (int)le32(t + n);
        set->hue_min = version == 2 ? stored_amount(t + n + 4) : 1.0f;
        set->hue_max = version == 2 ? stored_amount(t + n + 12) : 1.0f;
    }
    else return 0;
    set->used = 1;
    return 1;
}

/* Read a crs:Table_ value up to its end and keep it in `set`. */
static int read_table(look_src_t *src, int end, look_xmp_set_t *set, int keep)
{
    b85_t z;
    uint8_t head[4], *t;
    int i, c, rc = LOOK_OK;
    uint32_t size;

    memset(&z, 0, sizeof z);
    z.src = src;
    z.end = end;
    for (i = 0; i < 4; i++)
    {
        c = b85_byte(&z);
        if (c < 0) return LOOK_E_TABLE;
        head[i] = (uint8_t)c;
    }
    size = le32(head);
    if (keep && size > 16u + 6u * TABLE_MAX * TABLE_MAX * TABLE_MAX + 32u)
        rc = LOOK_E_BIG;
    else if (keep && size < 36u)
        rc = LOOK_E_TABLE;
    else if (keep)
    {
        t = malloc(size);
        if (!t) return LOOK_E_MEM;
        i = unzip(&z, t, (int)size);
        if (i > 0) rc = i;
        else if (i < 0 || !take_table(set, t, size)) rc = LOOK_E_TABLE;
        if (rc != LOOK_OK) free(t);
    }
    while (z.end) if ((c = look_src_get(src)) < 0 || c == z.end) z.end = 0;
    return rc;
}

/* ----------------------------------------------------------- the settings */

enum { K_PCT, K_ONE, K_HUE, K_SPLIT };   /* /100, as is, /360, /100 without `used` */

typedef struct { const char *name; uint16_t off; uint8_t kind; } field_t;

#define F(m) (uint16_t)offsetof(look_xmp_set_t, m)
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
    { "Clarity2012", LOOK_XMP_NO_DETAIL }, { "Texture", LOOK_XMP_NO_DETAIL },
    { "Dehaze", LOOK_XMP_NO_DETAIL },      { "GrainAmount", LOOK_XMP_NO_GRAIN },
    { "PostCropVignetteAmount", LOOK_XMP_NO_VIGNETTE },
    { "Clarity", LOOK_XMP_NO_DETAIL },     { "ShadowTint", LOOK_XMP_NO_TINT },
    { "IncrementalTemperature", LOOK_XMP_NO_TINT }, { "IncrementalTint", LOOK_XMP_NO_TINT },
};
/* The tone sliders of Lightroom 3 and older, and where they stood at first. */
enum { OLD_EXPOSURE, OLD_BRIGHTNESS, OLD_CONTRAST, OLD_BLACKS, OLD_FILL, OLD_RECOVERY, OLD_N };
static const struct { const char *name; float start; } olds[OLD_N] = {
    { "Exposure", 0.0f }, { "Brightness", 50.0f }, { "Contrast", 25.0f },
    { "Shadows", 5.0f }, { "FillLight", 0.0f }, { "HighlightRecovery", 0.0f },
};
static const char *const local_tags[] = {
    "MaskGroupBasedCorrections", "PaintBasedCorrections", "GradientBasedCorrections",
    "CircularGradientBasedCorrections", "RetouchAreas", "RetouchInfo", "RedEyeInfo",
};

/* What the reader is inside of. */
typedef struct
{
    look_xmp_t *x;
    int look;                   /* depth of crs:Look, 0 = outside */
    int local;                  /* depth of a mask list, 0 = outside */
    int curve_depth, curve;     /* depth and number of a ToneCurve list */
    int new_curves;             /* bits: a 2012 curve was there */
    int old_curves;             /* bits: the curve that is kept is an old one */
    int points;                 /* depth of crs:PointColors, 0 = outside */
    int custom_wb;
    int is_look;                /* the file is a profile */
    int look_mono;              /* the look has its settings with it: 1 colour, 2 grey */
    int new_tone;               /* a tone slider of 2012 was there */
    int old_tone;               /* an older one was */
    float old[OLD_N];
    float process;              /* the process version, 0 = not given */
    float amount;               /* of the look */
    int   has_amount;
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

static void curve_point(look_xmp_curve_t *c, const char *v)
{
    float a = text_num(v), b;
    const char *q = strchr(v, ',');
    if (!q || c->n >= LOOK_XMP_CURVE_PTS) return;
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
    look_xmp_set_t *s = &k->x->set[k->look ? 1 : 0];
    int i, j;

    if (k->local) return;
    if (k->look && !strcmp(n, "Name") && *v)
    {
        for (i = 0; v[i] && i < (int)sizeof k->x->look_name - 1; i++) k->x->look_name[i] = v[i];
        k->x->look_name[i] = 0;
        return;
    }
    if (k->look && !strcmp(n, "Amount")) { k->amount = text_num(v); return; }
    if (k->look && !strcmp(n, "SupportsAmount")) { k->has_amount = is_true(v); return; }
    if (!strcmp(n, "RGBTableAmount")) { s->amount = text_num(v); return; }
    if (!strcmp(n, "ConvertToGrayscale"))
    {
        if (is_true(v)) { s->mono = 1.0f; s->used = 1; }
        if (k->look) k->look_mono = is_true(v) ? 2 : 1;
        return;
    }
    if (!strcmp(n, "CameraProfile"))
    {
        for (i = 0; v[i]; i++) if (!strncmp(v + i, "Linear", 6)) k->x->linear_profile = 1;
        return;
    }
    if (!k->look)
    {
        /* "Daylight" and the like come with their Kelvin number too. */
        if (!strcmp(n, "WhiteBalance")) { k->custom_wb = strcmp(v, "As Shot") && strcmp(v, "Auto"); return; }
        if (!strcmp(n, "AutoTone") || !strcmp(n, "AutoGrayscaleMix"))
        {
            if (is_true(v)) k->x->skipped |= LOOK_XMP_NO_AUTO;
            return;
        }
        if (!strcmp(n, "PresetType")) { k->is_look = !strcmp(v, "Look"); return; }
        if (!strcmp(n, "ProcessVersion")) { k->process = text_num(v); return; }
        for (i = 0; i < OLD_N; i++)
            if (!strcmp(n, olds[i].name))
            {
                k->old[i] = text_num(v);
                k->old_tone = 1;
                return;
            }
        if (!strcmp(n, "Temperature")) { k->x->temperature = text_num(v); return; }
        if (!strcmp(n, "Tint")) { k->x->tint = text_num(v); return; }
    }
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
            if (i < 6 && !k->look) k->new_tone = 1;    /* the first six are the tone sliders */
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
static int read_text(look_src_t *s, int end, char *b, int n)
{
    int c, i = 0;
    while ((c = look_src_get(s)) >= 0 && c != end)
    {
        c = xml_char(s, c);
        if (i < n - 1) b[i++] = (char)c;
    }
    b[i] = 0;
    return c;
}

/* Lightroom 5 wrote these when a photo of process version 2003 or 2010 was brought
 * to 2012; the rules are RAWmakase's, from catalogs updated that way. */
static void old_tone(look_xmp_set_t *s, const float *o)
{
    float fill = o[OLD_FILL], b = o[OLD_BLACKS];
    float ev = 0.02f * (fill < 25.0f ? fill : 25.0f)
             + (fill > 25.0f ? 0.01f * ((fill < 50.0f ? fill : 50.0f) - 25.0f) : 0.0f)
             + (fill > 50.0f ? 0.005f * (fill - 50.0f) : 0.0f);
    s->exposure = o[OLD_EXPOSURE] + (o[OLD_BRIGHTNESS] - 50.0f) / 50.0f + ev;
    s->contrast = (o[OLD_CONTRAST] - 25.0f) * (4.0f / 300.0f);
    s->highlights = fill * -0.005f;
    s->shadows = fill * 0.005f;
    s->whites = o[OLD_RECOVERY] * -0.01f;
    s->blacks = (5.0f - b) * (b <= 5.0f ? 0.05f : 0.0025f);
    if (s->exposure != 0.0f || s->contrast != 0.0f || fill != 0.0f || s->whites != 0.0f || s->blacks != 0.0f)
        s->used = 1;
}

/* "Medium Contrast" was the point curve every raw photo had from the start then, so
 * it is part of the picture the camera makes already. */
static int medium_contrast(const look_xmp_curve_t *c)
{
    static const uint8_t x[6] = { 0, 32, 64, 128, 192, 255 }, y[6] = { 0, 22, 56, 128, 196, 255 };
    return c->n == 6 && !memcmp(c->x, x, 6) && !memcmp(c->y, y, 6);
}

int look_xmp_read(look_src_t *src, look_xmp_t *x)
{
    ctx_t k;
    struct { char name[64], attr[64], val[200], open[64]; } *w;
    int c, i, rc = LOOK_OK, seen = 0;

    memset(x, 0, sizeof *x);
    x->pivot = 0.46f;           /* Camera Raw picks 0.41 to 0.51 by the photo */
    for (i = 0; i < 2; i++)
    {
        x->set[i].amount = 1.0f;
        x->set[i].split[0] = 0.25f;
        x->set[i].split[1] = 0.50f;
        x->set[i].split[2] = 0.75f;
        x->set[i].blending = 1.0f;      /* what split toning of old presets does */
    }
    memset(&k, 0, sizeof k);
    k.x = x;
    k.amount = 1.0f;
    k.has_amount = 1;
    for (i = 0; i < OLD_N; i++) k.old[i] = olds[i].start;
    w = malloc(sizeof *w);
    if (!w) return LOOK_E_MEM;
    w->open[0] = 0;

    c = look_src_get(src);
    while (c >= 0 && rc == LOOK_OK)
    {
        int closing = 0, empty = 0;
        if (c != '<')                           /* text of an element */
        {
            if (w->open[0] && !is_space(c))
            {
                i = 0;
                for (; c >= 0 && c != '<'; c = look_src_get(src))
                {
                    int v = xml_char(src, c);
                    if (i < (int)sizeof w->val - 1) w->val[i++] = (char)v;
                }
                w->val[i] = 0;
                if (k.curve_depth && !k.local && !strcmp(w->open, "rdf:li"))
                    curve_point(&x->set[k.look ? 1 : 0].curve[k.curve], w->val);
                else if (k.points && !k.local && w->val[0] != '-')      /* -1 = none chosen */
                    x->skipped |= LOOK_XMP_NO_POINT;
                else if (!strncmp(w->open, "crs:", 4))
                    setting(&k, w->open, w->val);
                w->open[0] = 0;
            }
            else c = look_src_get(src);
            continue;
        }

        c = look_src_get(src);
        w->open[0] = 0;
        if (c == '?' || c == '!')               /* <?xpacket ..?>, <!-- .. --> */
        {
            int dash = 0, comment = 0;
            c = look_src_get(src);
            if (c == '-') comment = 1;
            for (; c >= 0; c = look_src_get(src))
            {
                if (c == '>' && (!comment || dash >= 2)) break;
                dash = (c == '-') ? dash + 1 : 0;
            }
            c = look_src_get(src);
            continue;
        }
        if (c == '/') { closing = 1; c = look_src_get(src); }
        for (i = 0; c >= 0 && !is_space(c) && c != '>' && c != '/'; c = look_src_get(src))
            if (i < (int)sizeof w->name - 1) w->name[i++] = (char)c;
        w->name[i] = 0;

        if (closing)
        {
            while (c >= 0 && c != '>') c = look_src_get(src);
            if (k.look == k.depth) k.look = 0;
            if (k.local == k.depth) k.local = 0;
            if (k.curve_depth == k.depth) k.curve_depth = 0;
            if (k.points == k.depth) k.points = 0;
            if (k.depth > 0) k.depth--;
            c = look_src_get(src);
            continue;
        }

        k.depth++;
        if (!strcmp(w->name, "crs:Look") && !k.local && !k.look) k.look = k.depth;
        for (i = 0; i < ARRAY_N(local_tags); i++)
            if (!strncmp(w->name, "crs:", 4) && !strcmp(w->name + 4, local_tags[i]) && !k.local)
                k.local = k.depth;
        if (!strcmp(w->name, "crs:PointColors") && !k.points) k.points = k.depth;
        if (!strncmp(w->name, "crs:ToneCurve", 13) && !k.local)
        {
            int is_new, n = curve_index(w->name + 4, &is_new), bit;
            if (n >= 0)
            {
                bit = 1 << (n + (k.look ? 4 : 0));
                if (is_new || !(k.new_curves & bit))    /* the old curve only without a new one */
                {
                    if (is_new) { k.new_curves |= bit; k.old_curves &= ~bit; }
                    else k.old_curves |= bit;
                    k.curve_depth = k.depth;
                    k.curve = n;
                    x->set[k.look ? 1 : 0].curve[n].n = 0;
                }
            }
        }

        while (c >= 0 && rc == LOOK_OK)      /* attributes */
        {
            while (is_space(c)) c = look_src_get(src);
            if (c == '/') { empty = 1; c = look_src_get(src); continue; }
            if (c == '>' || c < 0) break;
            for (i = 0; c >= 0 && c != '=' && c != '>' && !is_space(c); c = look_src_get(src))
                if (i < (int)sizeof w->attr - 1) w->attr[i++] = (char)c;
            w->attr[i] = 0;
            while (is_space(c)) c = look_src_get(src);
            if (c != '=') { if (c == '>') break; rc = LOOK_E_FORMAT; break; }
            do c = look_src_get(src); while (is_space(c));
            if (c != '"' && c != '\'') { rc = LOOK_E_FORMAT; break; }
            if (!strncmp(w->attr, "crs:Table_", 10))
            {
                rc = read_table(src, c, &x->set[k.look ? 1 : 0], !k.local);
                seen = 1;
            }
            else
            {
                if (read_text(src, c, w->val, (int)sizeof w->val) < 0) { rc = LOOK_E_SHORT; break; }
                if (!strncmp(w->attr, "crs:", 4)) { setting(&k, w->attr, w->val); seen = 1; }
                else if (!strncmp(w->attr, "xmlns:crs", 9)) seen = 1;
            }
            c = look_src_get(src);
        }
        if (rc != LOOK_OK) break;
        if (c < 0) { rc = LOOK_E_SHORT; break; }
        if (k.local && k.local == k.depth && !empty) x->skipped |= LOOK_XMP_NO_LOCAL;
        if (empty)
        {
            if (k.look == k.depth) k.look = 0;
            if (k.local == k.depth) k.local = 0;
            if (k.curve_depth == k.depth) k.curve_depth = 0;
            if (k.points == k.depth) k.points = 0;
            k.depth--;
        }
        else if (!strncmp(w->name, "crs:Table_", 10))
        {
            rc = read_table(src, '<', &x->set[k.look ? 1 : 0], !k.local);
            seen = 1;
            /* the '<' of the closing tag is gone; read the rest of that tag */
            while ((c = look_src_get(src)) >= 0 && c != '>') { }
            k.depth--;
        }
        else
            memcpy(w->open, w->name, sizeof w->open);
        if (c >= 0) c = look_src_get(src);
    }
    free(w);

    if (rc == LOOK_OK && !seen) rc = LOOK_E_FORMAT;
    if (rc == LOOK_OK && k.depth > 0) rc = LOOK_E_SHORT;
    if (rc == LOOK_OK)
    {
        look_xmp_set_t *a = &x->set[0], *b = &x->set[1];
        int old = k.process > 0.0f ? k.process < 6.7f : k.old_tone && !k.new_tone;

        if (old) old_tone(a, k.old);
        for (i = 0; i < 8; i++)
        {
            look_xmp_set_t *s = &x->set[i >> 2];
            look_xmp_curve_t *c = &s->curve[i & 3];
            int p;
            if (k.old_curves & (1 << i))        /* 6.7 and later look at the new curve only */
                if ((k.process >= 6.7f) || medium_contrast(c)) c->n = 0;
            for (p = 0; p < c->n; p++)
                if (c->x[p] != c->y[p] || (p == 0 && c->x[0] > 0)) s->used = 1;
        }

        if (!k.custom_wb || x->temperature < 2000.0f) x->temperature = 0.0f;
        if (!k.custom_wb) x->tint = 0.0f;
        if (x->tint != 0.0f) x->skipped |= LOOK_XMP_NO_TINT;

        /* Adobe's own profiles are the starting point of a normal picture, which is
         * the camera's job here. Any other look is part of the preset. */
        if (!b->table && (!strncmp(x->look_name, "Adobe ", 6) || !strncmp(x->look_name, "Camera ", 7)))
        {
            free(b->hue_table);
            memset(b, 0, sizeof *b);
            x->look_name[0] = 0;
        }
        /* A look that has its settings with it decides between colour and grey. */
        if (k.look_mono == 1) a->mono = 0.0f;
        else if (k.look_mono) a->mono = 1.0f, a->used = 1;
        x->look_missing = x->look_name[0] && !b->used;
        if (x->look_missing && !strncmp(x->look_name, "B&W ", 4))     /* at least be grey */
            a->mono = 1.0f, a->used = 1;
        x->look_amount = !k.has_amount ? 1.0f : k.amount < 0.0f ? 0.0f : k.amount > 2.0f ? 2.0f : k.amount;
        if (k.is_look && !b->used)              /* the file is the look */
        {
            memcpy(b, a, sizeof *b);
            memset(a, 0, sizeof *a);
            a->mono = b->mono;
            x->look_amount = 1.0f;
        }
        if (!a->used && !b->used)
            rc = x->look_missing ? LOOK_E_PROFILE : LOOK_E_EMPTY;
    }
    if (rc != LOOK_OK) look_xmp_free(x);
    return rc;
}

void look_xmp_free(look_xmp_t *x)
{
    int i;
    for (i = 0; i < 2; i++)
    {
        free(x->set[i].table);
        free(x->set[i].hue_table);
        x->set[i].table = x->set[i].hue_table = 0;
    }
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

/* What a preset does, worked out once. */
typedef struct
{
    look_xmp_set_t sum;          /* the preset, with the sliders of its look added */
    look_xmp_set_t look;         /* the look at its amount, for what comes after the preset's */
    float flat[TONE_N];         /* sRGB-coded in and out, like the next ones */
    float scene[TONE_N];        /* Exposure to Shadows */
    float tone[TONE_N];         /* Contrast and the curves */
    float chan[3][TONE_N];
    float curve[TONE_N];        /* room to work */
    float grade[3][GRADE_N];    /* gain over channel^(1/2.2) */
    float cal[9];
    int   has_scene, has_tone, has_chan, has_grade, has_cal, has_hsl;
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
static float parametric(const look_xmp_set_t *s, float v)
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
static void curve_lut(const look_xmp_curve_t *c, float *out)
{
    float m[LOOK_XMP_CURVE_PTS], u[LOOK_XMP_CURVE_PTS];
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
static float grade_lum(const look_xmp_set_t *s, float e)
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

static float grade_tint(const look_xmp_set_t *s, int c, float e)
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
        if (!(h > -1e6f && h < 1e6f)) h = 0.0f;
        h = h - (float)(int)h;
        if (h < 0.0f) h += 1.0f;
        h *= 12.0f;
        k = (int)h % 12;
        if (k < 0) k = 0;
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

/* A slider of a look at an amount other than 100 %. */
static float at_amount(float v, float a)
{
    if (a <= 1.0f) return v * a;
    v = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
    return a * v / (1.0f + (a - 1.0f) * (v < 0.0f ? -v : v));
}

static void add_look(float *to, const float *look, int n, float a)
{
    float v;
    for (; n--; to++, look++)
    {
        v = *to + at_amount(*look, a);
        *to = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
    }
}

/* A point curve, or a straight line. At an amount over 1 it is used a second time
 * for what is over. */
static void point_curve(const look_xmp_curve_t *c, float a, float *out)
{
    int i;
    float y;
    if (c->n < 2 || a == 0.0f)
    {
        for (i = 0; i < TONE_N; i++) out[i] = (float)i / (float)(TONE_N - 1);
        return;
    }
    curve_lut(c, out);
    if (a < 1.0f)
        for (i = 0; i < TONE_N; i++) out[i] = mix((float)i / (float)(TONE_N - 1), out[i], a);
    else if (a > 1.0f)
    {
        float *once = malloc(TONE_N * sizeof *once);
        if (!once) return;
        memcpy(once, out, TONE_N * sizeof *once);
        for (i = 0; i < TONE_N; i++)
        {
            y = once[i];
            out[i] = clamp01(y + (at_f(once, TONE_N, y) - y) * (a - 1.0f));
        }
        free(once);
    }
}

static int is_line(const float *c)
{
    int i;
    for (i = 0; i < TONE_N; i++)
    {
        float d = c[i] - (float)i / (float)(TONE_N - 1);
        if (d > 1e-4f || d < -1e-4f) return 0;
    }
    return 1;
}

static void rising(float *c)
{
    int i;
    for (i = 1; i < TONE_N; i++) if (c[i] < c[i - 1]) c[i] = c[i - 1];
}

/* Contrast is measured with one middle; this bends the axis to put it at `pivot`. */
static float contrast_warp(float pivot)
{
    const uint16_t *t = lr_tone[0][3];
    float top, d0, d1;
    int i;
    for (i = 12; i < 26 && (int)t[i] < i * 65535 / 32; i++) { }
    top = (float)i;                             /* where it crosses the diagonal */
    d1 = (float)t[i] - top * 2047.97f;
    d0 = (float)t[i - 1] - (top - 1.0f) * 2047.97f;
    return log2_((top - d1 / (d1 - d0)) / 32.0f) / log2_(pivot);
}

static void calibration(const look_xmp_set_t *s, float m[9])
{
    int i, j, k, r;
    for (i = 0; i < 9; i++) m[i] = (i % 4) ? 0.0f : 1.0f;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 2; j++)
        {
            float a = s->cal[i][j], b = (a < 0.0f ? -a : a) * 2.0f;
            int near_ = a < 0.0f ? 1 : 2, far_ = a < 0.0f ? 0 : 3;
            if (a == 0.0f) continue;
            if (b > 2.0f) b = 2.0f;
            for (r = 0; r < 3; r++)
            {
                float ab[2];
                for (k = 0; k < 2; k++)
                {
                    float n1 = (float)lr_cal[i][j][near_][k][r], n2 = (float)lr_cal[i][j][far_][k][r];
                    ab[k] = (b <= 1.0f ? n1 * b : mix(n1, n2, b - 1.0f)) * 1e-4f;
                }
                m[r * 3] += ab[0];
                m[r * 3 + 1] -= ab[0] + ab[1];
                m[r * 3 + 2] += ab[1];
            }
        }
}

/* The order is Camera Raw's: the look's older table and point curve belong to the profile
 * and come before Contrast; its parametric and channel curves and its split toning
 * are a second round after the preset's own; its other sliders add up with them. */
static void make_plan(const look_xmp_t *x, plan_t *p)
{
    look_xmp_set_t *s = &p->sum, *l = &p->look;
    float a = x->look_amount, warp;
    int i, j, r;

    memset(p, 0, sizeof *p);
    *s = x->set[0];
    *l = x->set[1];
    s->exposure += 5.0f * at_amount(l->exposure * 0.2f, a);
    add_look(&s->contrast, &l->contrast, 1, a);
    add_look(&s->highlights, &l->highlights, 1, a);
    add_look(&s->shadows, &l->shadows, 1, a);
    add_look(&s->whites, &l->whites, 1, a);
    add_look(&s->blacks, &l->blacks, 1, a);
    add_look(&s->vibrance, &l->vibrance, 1, a);
    add_look(&s->saturation, &l->saturation, 1, a);
    add_look(s->hue, l->hue, 8, a);
    add_look(s->sat, l->sat, 8, a);
    add_look(s->lum, l->lum, 8, a);
    add_look(s->gray, l->gray, 8, a);
    add_look(s->cal[0], l->cal[0], 6, a);
    for (i = 0; i < 4; i++)
    {
        l->par[i] = at_amount(l->par[i], a);
        l->grade_sat[i] = at_amount(l->grade_sat[i], a);
        l->grade_lum[i] = at_amount(l->grade_lum[i], a);
    }

    if (x->linear_profile)
        for (i = 0; i < TONE_N; i++) p->flat[i] = flat((float)i / (float)(TONE_N - 1));

    for (i = 0; i < TONE_N; i++)
    {
        float v = (float)i / (float)(TONE_N - 1);
        if (s->exposure != 0.0f) v = expose(v, s->exposure);
        v = slide(lr_tone[1], v, s->whites);
        v = slide(lr_tone[2], v, s->blacks);
        for (j = 0; j < 2; j++)
        {
            float b = j ? s->shadows : s->highlights;
            if (b != 0.0f) v = mix(v, at_u16(lr_local[j][b > 0.0f], 33, v), b < 0.0f ? -b : b);
        }
        p->scene[i] = v;
    }
    rising(p->scene);
    p->has_scene = !is_line(p->scene);

    warp = s->contrast != 0.0f && x->pivot > 0.0f ? contrast_warp(x->pivot) : 1.0f;
    point_curve(&l->curve[0], a, p->tone);
    point_curve(&s->curve[0], 1.0f, p->curve);
    for (i = 0; i < TONE_N; i++)
    {
        float v = p->tone[i];
        if (s->contrast != 0.0f)
            v = pow_(slide(lr_tone[0], pow_(v, warp), s->contrast), 1.0f / warp);
        v = parametric(l, parametric(s, v));
        p->tone[i] = at_f(p->curve, TONE_N, v);
    }
    p->has_tone = !is_line(p->tone);

    for (j = 0; j < 3; j++)
    {
        point_curve(&s->curve[j + 1], 1.0f, p->chan[j]);
        point_curve(&l->curve[j + 1], a, p->curve);
        for (i = 0; i < TONE_N; i++) p->chan[j][i] = at_f(p->curve, TONE_N, p->chan[j][i]);
        if (!is_line(p->chan[j])) p->has_chan = 1;
    }

    for (i = 0; i < 3; i++) for (j = 0; j < 2; j++) if (s->cal[i][j] != 0.0f) p->has_cal = 1;
    calibration(s, p->cal);
    for (i = 0; i < 8; i++) if (s->hue[i] != 0.0f || s->sat[i] != 0.0f || s->lum[i] != 0.0f) p->has_hsl = 1;

    for (j = 0; j < 3; j++) for (i = 0; i < GRADE_N; i++) p->grade[j][i] = 1.0f;
    for (r = 0; r < 2; r++)
    {
        const look_xmp_set_t *t = r ? l : s;
        for (i = 0; i < 4 && t->grade_sat[i] == 0.0f && t->grade_lum[i] == 0.0f; i++) { }
        if (i == 4) continue;
        p->has_grade = 1;
        for (i = 0; i < GRADE_N; i++)
            for (j = 0; j < 3; j++)
            {
                float was = p->grade[j][i];
                float e = clamp01((float)i / (float)(GRADE_N - 1) * pow_(was, 1.0f / 2.2f));
                float g = grade_lum(t, e);
                p->grade[j][i] = was * g * grade_tint(t, j, clamp01(e * pow_(g, 1.0f / 2.2f)));
            }
    }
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

static void from_hsv(hsv_t c, float p[3])
{
    float h = c.h * (1.0f / 60.0f), ch = c.v * c.s, f, a, b, m;
    int i = (int)h;
    f = h - (float)i;
    m = c.v - ch;
    a = c.v - ch * f;
    b = c.v - ch * (1.0f - f);
    switch (i)
    {
    case 0:  p[0] = c.v; p[1] = b; p[2] = m; break;
    case 1:  p[0] = a; p[1] = c.v; p[2] = m; break;
    case 2:  p[0] = m; p[1] = c.v; p[2] = b; break;
    case 3:  p[0] = m; p[1] = a; p[2] = c.v; break;
    case 4:  p[0] = b; p[1] = m; p[2] = c.v; break;
    default: p[0] = c.v; p[1] = m; p[2] = a; break;
    }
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

static float bright(const float p[3]) { return p[0] * luma[0] + p[1] * luma[1] + p[2] * luma[2]; }

/* The numbers below are fitted to the same Camera Raw renders as look_lr_data.h. */
static void vibrance(float p[3], float vib)
{
    static const float up[8] = { 0.757f, 0.772f, 1.298f, 1.267f, 1.172f, 1.228f, 1.303f, 0.940f };
    static const float dn[8] = { 0.844f, 0.849f, 0.791f, 0.857f, 0.873f, 0.950f, 0.921f, 0.863f };
    hsv_t c = to_hsv(p);
    float w, k, a;
    int i = band(c.h, &w);
    if (vib > 0.0f) { a = 0.886f; k = band_mix(up, i, w) * pow_(1.0f - c.s, 0.903f); }
    else { a = 0.407f; k = band_mix(dn, i, w) + c.s * (0.037f - 0.417f * c.s); }
    around(p, mix(bright(p), c.v, a), 1.0f + vib * k);
}

/* A look table of Adobe's DNG SDK: hue shift in degrees, scales of saturation and
 * value, over hue (a ring), saturation and value. */
static void apply_hue_table(const look_xmp_set_t *s, float amount, float p[3])
{
    const int *d = s->hue_dims;
    hsv_t c = to_hsv(p);
    float at[3], o[3] = { 0.0f, 0.0f, 0.0f }, f;
    int i[3], k, n, srgb = s->hue_srgb && d[2] > 1;

    if (amount < s->hue_min) amount = s->hue_min;
    if (amount > s->hue_max) amount = s->hue_max;
    if (srgb) c.v = enc(c.v);
    at[0] = c.h * (float)d[0] * (1.0f / 360.0f);
    at[1] = clamp01(c.s) * (float)(d[1] - 1);
    at[2] = clamp01(c.v) * (float)(d[2] - 1);
    for (n = 0; n < 3; n++) { i[n] = (int)at[n]; at[n] -= (float)i[n]; }
    for (k = 0; k < 8; k++)
    {
        const uint8_t *q;
        int h = i[0] + (k & 1), sa = i[1] + ((k >> 1) & 1), v = i[2] + (k >> 2);
        float e[3];
        f = ((k & 1) ? at[0] : 1.0f - at[0]) * ((k & 2) ? at[1] : 1.0f - at[1]) * ((k & 4) ? at[2] : 1.0f - at[2]);
        if (f <= 0.0f) continue;
        q = s->hue_table + 20 + 12 * ((v * d[0] + h % d[0]) * d[1] + sa);
        memcpy(e, q, sizeof e);
        for (n = 0; n < 3; n++)
        {
            uint32_t u;
            memcpy(&u, &e[n], 4);
            if ((u & 0x7F800000u) == 0x7F800000u)
                e[n] = (n == 0) ? 0.0f : 1.0f;
            o[n] += f * e[n];
        }
    }
    {
        float dh = o[0] * amount;
        if (!(dh >= -720.0f && dh <= 720.0f))
            dh = (dh > 720.0f) ? 720.0f : (dh < -720.0f) ? -720.0f : 0.0f;
        c.h += dh;
        for (n = 0; n < 4 && c.h < 0.0f; n++) c.h += 360.0f;
        for (n = 0; n < 4 && c.h >= 360.0f; n++) c.h -= 360.0f;
        if (!(c.h >= 0.0f && c.h < 360.0f)) c.h = 0.0f;
    }
    c.s = clamp01(c.s * (1.0f + (o[1] - 1.0f) * amount));
    c.v = clamp01(c.v * (1.0f + (o[2] - 1.0f) * amount));
    if (srgb) c.v = dec(c.v);
    from_hsv(c, p);
}

static void mixer(const look_xmp_set_t *s, float p[3])
{
    hsv_t c = to_hsv(p);
    float w, dh, ds, dl, v = c.v, sa = c.s, ch, h;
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
    c.h = h;
    c.s = v > 0.0f ? ch / v : 0.0f;
    c.v = v;
    from_hsv(c, p);
}

static void to_gray(const look_xmp_set_t *s, float p[3])
{
    hsv_t c = to_hsv(p);
    float w, m, s2 = c.s * c.s, s10 = s2 * s2 * s2 * s2 * s2, y;
    int i = band(c.h, &w);
    m = band_mix(s->gray, i, w);
    y = bright(p);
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
static float table_at(const look_xmp_set_t *s, int index, int c, int axis)
{
    const uint8_t *q = s->table + 16 + (index * 3 + c) * 2;
    uint32_t same = ((uint32_t)axis * 0xFFFFu + ((uint32_t)s->divs >> 1)) / (uint32_t)(s->divs - 1);
    return (float)(uint16_t)((uint32_t)(q[0] | (q[1] << 8)) + same) * (1.0f / 65535.0f);
}

static void apply_table(const look_xmp_set_t *s, float amount, float p[3])
{
    float t[3], f[3], o[3];
    int i[3], c, k, d = s->divs;

    amount *= s->amount;
    if (amount < s->table_min) amount = s->table_min;
    if (amount > s->table_max) amount = s->table_max;
    if (amount == 0.0f) return;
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
    for (c = 0; c < 3; c++) o[c] = table_ungamma(s->gamma, mix(t[c], o[c], amount));
    if (s->primaries == 0) mul3(srgb_to_pro, o, p);
    else if (s->primaries == 2) memcpy(p, o, sizeof o);
    else mul3(table_space[s->primaries == 1 ? 0 : s->primaries - 2][1], o, p);
    for (c = 0; c < 3; c++) p[c] = clamp01(p[c]);
}

/* One colour, linear ProPhoto RGB in and out. */
static void apply(const look_xmp_t *x, const plan_t *q, float p[3])
{
    const look_xmp_set_t *s = &q->sum;
    int c;
    if (x->linear_profile) tone_rgb(q->flat, p);
    if (q->has_cal)
    {
        mul3(q->cal, p, p);
        for (c = 0; c < 3; c++) p[c] = clamp01(p[c]);
    }
    if (q->has_scene) tone_rgb(q->scene, p);
    if (s->saturation != 0.0f && s->mono == 0.0f) around(p, bright(p), 1.0f + s->saturation);
    for (c = 0; c < 2; c++)
        if (x->set[c].hue_table) apply_hue_table(&x->set[c], c ? x->look_amount : 1.0f, p);
    if (q->has_tone) tone_rgb(q->tone, p);
    if (q->has_chan)
        for (c = 0; c < 3; c++) p[c] = dec(at_f(q->chan[c], TONE_N, enc(p[c])));
    if (s->mono != 0.0f) to_gray(s, p);
    else
    {
        if (s->vibrance != 0.0f) vibrance(p, s->vibrance);
        if (q->has_hsl) mixer(s, p);
    }
    for (c = 0; c < 2; c++)
        if (x->set[c].table) apply_table(&x->set[c], c ? x->look_amount : 1.0f, p);
    if (q->has_grade)
        for (c = 0; c < 3; c++)
            p[c] = clamp01(p[c] * at_f(q->grade[c], GRADE_N, pow_(p[c], 1.0f / 2.2f)));
}

int look_xmp_bake(const look_xmp_t *x, uint8_t *out, void (*yield)(void))
{
    plan_t *q = malloc(sizeof *q);
    int r, g, b, c;
    if (!q) return LOOK_E_MEM;
    make_plan(x, q);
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
                apply(x, q, p);
                mul3(pro_to_srgb, p, v);
                for (c = 0; c < 3; c++) *out++ = (uint8_t)(enc(v[c]) * 255.0f + 0.5f);
            }
        if (yield) yield();
    }
    free(q);
    return LOOK_OK;
}
