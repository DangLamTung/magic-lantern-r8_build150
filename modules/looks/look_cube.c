/* look_cube.c - read an Adobe/Resolve .cube file of any size into a 17^3 cube.
 *
 * The file is read once and nothing but the 17^3 result is kept: every line of
 * the table is added to the few result nodes that lie next to it, with the
 * weights of tetrahedral interpolation. 17, 33 and 65 fit exactly.
 */
#include "look_read.h"

#ifdef LOOK_HOST_TEST
#include <stdlib.h>
#else
#include <dryos.h>
#endif
#include <string.h>

#define N LOOK_N
#define ONE 4096                    /* weights */
#define MICRO 1000000               /* numbers in the file, in millionths */

int look_src_get(look_src_t *s)
{
    if (s->pos >= s->len)
    {
        s->pos = 0;
        s->len = s->read(s->ctx, s->buf, (int)sizeof s->buf);
        if (s->len <= 0) { s->len = 0; return -1; }
        if (s->yield) s->yield();
    }
    return (unsigned char)s->buf[s->pos++];
}

const char *look_read_error(int code)
{
    switch (code)
    {
    case LOOK_OK:        return "ok";
    case LOOK_E_MEM:     return "not enough memory";
    case LOOK_E_FORMAT:  return "not a file I can read";
    case LOOK_E_SHORT:   return "the file is cut short";
    case LOOK_E_1D3D:    return "1D + 3D .cube is not supported";
    case LOOK_E_LOG:     return "made for Log video, not for this shelf";
    case LOOK_E_BIG:     return "profile table is larger than 64";
    case LOOK_E_TABLE:   return "profile table can't be read";
    case LOOK_E_PROFILE: return "needs a profile that is not in the file";
    case LOOK_E_EMPTY:   return "no colour or tone settings in it";
    default:                return "error";
    }
}

static char low(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* The place after `word` in `s`, or NULL. */
static const char *after_word(const char *s, const char *word)
{
    for (; *s; s++)
    {
        int i = 0;
        while (word[i] && low(s[i]) == word[i]) i++;
        if (!word[i]) return s + i;
    }
    return 0;
}

int look_log_name(const char *name)
{
    static const char *const words[] = {
        "clog", "c-log", "canon log", "slog", "s-log", "vlog", "v-log", "logc",
        "log-c", "flog", "f-log", "nlog", "n-log", "dlog", "d-log", "log to",
        "log_to", "log2", "log3",
    };
    int found = 0;
    unsigned i;
    for (i = 0; i < sizeof words / sizeof words[0]; i++)
    {
        const char *p = after_word(name, words[i]);
        if (!p) continue;
        found = 1;
        if (after_word(p, "_to_") || after_word(p, " to ") || after_word(p, "-to-")) return 2;
    }
    return found;
}

/* A whole number after a keyword, -1 if there is none. */
static int whole(const char *p)
{
    int v = -1;
    while (*p == ' ' || *p == '\t') p++;
    for (; *p >= '0' && *p <= '9'; p++) if (v < 100000) v = (v < 0 ? 0 : v * 10) + (*p - '0');
    return v;
}

/* A decimal number, in millionths. Returns the place after it, NULL if there is none. */
static const char *number(const char *p, int32_t *out)
{
    uint32_t v = 0;
    int neg = 0, any = 0, e = 6;        /* value = v * 10^e millionths */

    while (*p == ' ' || *p == '\t') p++;
    if (*p == '+' || *p == '-') neg = (*p++ == '-');
    for (; *p >= '0' && *p <= '9'; p++, any = 1)
    {
        if (v < 100000000u) v = v * 10u + (uint32_t)(*p - '0');
        else e++;
    }
    if (*p == '.')
        for (p++; *p >= '0' && *p <= '9'; p++, any = 1)
            if (v < 100000000u) { v = v * 10u + (uint32_t)(*p - '0'); e--; }
    if (!any) return 0;
    if (*p == 'e' || *p == 'E')
    {
        const char *q = p + 1;
        int en = 0, x = 0;
        if (*q == '+' || *q == '-') en = (*q++ == '-');
        if (*q >= '0' && *q <= '9')
        {
            for (; *q >= '0' && *q <= '9'; q++) if (x < 100) x = x * 10 + (*q - '0');
            e += en ? -x : x;
            p = q;
        }
    }
    for (; e < 0 && v; e++) v = (v + 5u) / 10u;
    for (; e > 0 && v; e--) v = (v > 200000000u) ? 2000000000u : v * 10u;
    if (v > 2000000000u) v = 2000000000u;
    *out = neg ? -(int32_t)v : (int32_t)v;
    return p;
}

/* One line without its end, cut at n - 1. Returns 0 at the end of the file. */
static int read_line(look_src_t *s, char *b, int n)
{
    int c, i = 0;
    c = look_src_get(s);
    if (c < 0) return 0;
    while (c >= 0 && c != '\n' && c != '\r')
    {
        if (i < n - 1) b[i++] = (char)c;
        c = look_src_get(s);
    }
    b[i] = 0;
    return 1;
}

/* Where the 17 nodes lie on one axis of the file's table. */
typedef struct { int lo[N]; short fr[N]; } axis_t;

static int make_axis(axis_t *a, int size, int32_t dmin, int32_t dmax)
{
    int i;
    float span = (float)dmax - (float)dmin;
    if (!(span > 0.0f)) return 0;
    for (i = 0; i < N; i++)
    {
        float v = (float)(i * (MICRO / (N - 1)));
        float p = (v - (float)dmin) * (float)(size - 1) / span;
        int lo;
        if (p < 0.0f) p = 0.0f;
        if (p > (float)(size - 1)) p = (float)(size - 1);
        lo = (int)p;
        if (lo > size - 2) lo = size - 2;
        a->lo[i] = lo;
        a->fr[i] = (short)((p - (float)lo) * (float)ONE + 0.5f);
    }
    return 1;
}

/* Tetrahedral weight of one corner of a cell: the smallest fraction of the axes
 * the corner is on, minus the largest of the others. */
static int corner(const int f[3], int r, int g, int b)
{
    int up = ONE, dn = 0;
    if (r) { if (f[0] < up) up = f[0]; } else if (f[0] > dn) dn = f[0];
    if (g) { if (f[1] < up) up = f[1]; } else if (f[1] > dn) dn = f[1];
    if (b) { if (f[2] < up) up = f[2]; } else if (f[2] > dn) dn = f[2];
    return up > dn ? up - dn : 0;
}

static void splat3(uint32_t *acc, const axis_t *ax, int r, int g, int b, const uint32_t v[3])
{
    int i, j, k;
    for (k = 0; k < N; k++)
    {
        int db = b - ax[2].lo[k];
        if (db != 0 && db != 1) continue;
        for (j = 0; j < N; j++)
        {
            int dg = g - ax[1].lo[j];
            if (dg != 0 && dg != 1) continue;
            for (i = 0; i < N; i++)
            {
                int dr = r - ax[0].lo[i];
                int f[3], w;
                uint32_t *q;
                if (dr != 0 && dr != 1) continue;
                f[0] = ax[0].fr[i]; f[1] = ax[1].fr[j]; f[2] = ax[2].fr[k];
                w = corner(f, dr, dg, db);
                if (!w) continue;
                q = acc + ((k * N + j) * N + i) * 3;
                q[0] += (uint32_t)w * v[0];
                q[1] += (uint32_t)w * v[1];
                q[2] += (uint32_t)w * v[2];
            }
        }
    }
}

static uint8_t to_byte(uint32_t acc)            /* ONE * 65535 -> 255 */
{
    uint32_t v = (acc + ONE / 2) / ONE;         /* 0..65535 */
    return (uint8_t)((v * 255u + 32767u) / 65535u);
}

int look_cube_read(look_src_t *src, int log_name, uint8_t *out)
{
    char line[256];
    int size3 = 0, size1 = 0, size, r = 0, g = 0, b = 0, rc = LOOK_E_SHORT, i, c;
    int32_t dmin[3] = { 0, 0, 0 }, dmax[3] = { MICRO, MICRO, MICRO };
    axis_t ax[3];
    uint32_t *acc = 0;

    while (read_line(src, line, (int)sizeof line))
    {
        const char *p = line;
        int32_t v[3];
        uint32_t q[3];

        if (p[0] == '\xEF' && p[1] == '\xBB' && p[2] == '\xBF') p += 3;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;

        if (!((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.'))
        {
            if (acc) continue;
            if (!strncmp(p, "TITLE", 5))
            {
                i = look_log_name(p + 5);
                if (i > log_name) log_name = i;
            }
            else if (!strncmp(p, "LUT_3D_SIZE", 11))
                size3 = whole(p + 11);
            else if (!strncmp(p, "LUT_1D_SIZE", 11))
                size1 = whole(p + 11);
            else if ((!strncmp(p, "DOMAIN_MIN", 10) || !strncmp(p, "DOMAIN_MAX", 10)) &&
                     (p[10] == ' ' || p[10] == '\t'))
            {
                int32_t *d = (p[8] == 'I') ? dmin : dmax;
                const char *t = p + 10;
                for (i = 0; i < 3 && t; i++) t = number(t, &d[i]);
                if (!t) { rc = LOOK_E_FORMAT; break; }
            }
            else if (!strncmp(p, "LUT_3D_INPUT_RANGE", 18) || !strncmp(p, "LUT_1D_INPUT_RANGE", 18))
            {
                const char *t = number(p + 18, &v[0]);
                if (!t || !number(t, &v[1])) { rc = LOOK_E_FORMAT; break; }
                for (i = 0; i < 3; i++) { dmin[i] = v[0]; dmax[i] = v[1]; }
            }
            continue;
        }

        size = size3 ? size3 : size1;
        if (!acc)                               /* first line of the table */
        {
            if (size3 && size1) { rc = LOOK_E_1D3D; break; }
            if (size < 2 || (size3 && size > 129) || size > 65536) { rc = LOOK_E_FORMAT; break; }
            for (i = 0; i < 3; i++)
            {
                if (dmax[i] <= dmin[i]) break;
                if (!make_axis(&ax[i], size, dmin[i], dmax[i])) break;
            }
            if (i < 3) { rc = LOOK_E_FORMAT; break; }
            acc = malloc(N * N * N * 3 * sizeof *acc);
            if (!acc) { rc = LOOK_E_MEM; break; }
            memset(acc, 0, N * N * N * 3 * sizeof *acc);
        }

        for (c = 0; c < 3 && p; c++)
        {
            p = number(p, &v[c]);
            if (!p) break;
            if (v[c] < 0) v[c] = 0;
            if (v[c] > MICRO) v[c] = MICRO;
            q[c] = (uint32_t)(((uint64_t)(uint32_t)v[c] * 17591918u) >> 28);    /* * 65535 / MICRO */
        }
        if (!p)                                 /* the last line may be half there */
        {
            if (src->len) rc = LOOK_E_FORMAT;
            break;
        }

        if (size3)
        {
            splat3(acc, ax, r, g, b, q);
            if (++r == size) { r = 0; if (++g == size) { g = 0; b++; } }
            if (b == size) { rc = LOOK_OK; break; }
        }
        else                                    /* three curves: keep them in the first rows */
        {
            for (c = 0; c < 3; c++)
                for (i = 0; i < N; i++)
                {
                    int d = r - ax[c].lo[i], w = ax[c].fr[i];
                    if (d == 0 || d == 1) acc[i * 3 + c] += (uint32_t)(d ? w : ONE - w) * q[c];
                }
            if (++r == size) { rc = LOOK_OK; break; }
        }
    }

    if (rc == LOOK_E_SHORT && !acc) rc = LOOK_E_FORMAT;   /* no table at all */
    if (rc == LOOK_OK)
    {
        uint8_t *o = out;
        for (b = 0; b < N; b++)
            for (g = 0; g < N; g++)
                for (r = 0; r < N; r++, o += 3)
                {
                    const uint32_t *t = acc + ((b * N + g) * N + r) * 3;
                    o[0] = to_byte(size3 ? t[0] : acc[r * 3]);
                    o[1] = to_byte(size3 ? t[1] : acc[g * 3 + 1]);
                    o[2] = to_byte(size3 ? t[2] : acc[b * 3 + 2]);
                }
        /* A Log conversion turns the darkest sixteenth, which Log never uses, into
         * plain black. The name alone is not enough: "vlog look" is a fair name. */
        o = out + ((N + 1) * N + 1) * 3;
        if (log_name == 2 || (log_name && o[0] <= 3 && o[1] <= 3 && o[2] <= 3)) rc = LOOK_E_LOG;
    }
    free(acc);
    return rc;
}
