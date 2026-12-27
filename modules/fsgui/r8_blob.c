#include "r8_blob.h"

#include <dryos.h>
#include <string.h>

/* ROM keystream: ColorAlgor.c decrypts with two 512/513-byte tables. */
#define ROM_BASE       0xE0000000u
#define ROM_KEY1_ADDR  0xE13E184Cu
#define ROM_KEY2_ADDR  0xE13E1A4Cu

#define T_SLOTS 4
#define T_LEN   0x4CC4u
#define TAIL_OFF 0x1345Cu
#define TAIL_LEN 0x1000u
#define TAIL_SEED 0x00B8EDu

static const uint32_t t_off[T_SLOTS]  = { 0x014Cu, 0x4E10u, 0x9AD4u, 0xE798u };
static const uint32_t t_seed[T_SLOTS] = { 0x00B8EDu, 0x033137u, 0x00B8EDu, 0x033137u };

static const uint8_t *s_k1;
static const uint8_t *s_k2;

void r8_blob_keys_from_rom(void)
{
    s_k1 = (const uint8_t *)(uintptr_t)ROM_KEY1_ADDR;
    s_k2 = (const uint8_t *)(uintptr_t)ROM_KEY2_ADDR;
}

void r8_blob_keys_set(const uint8_t *k1, const uint8_t *k2)
{
    s_k1 = k1;
    s_k2 = k2;
}

/* Same stream as the Python builder: k1[i % 512] ^ k2[i % 513] ^ 0x37. */
static void xor_crypt(uint8_t *buf, uint32_t len, uint32_t seed)
{
    uint32_t i;
    for (i = 0; i < len; i++)
    {
        uint32_t idx = seed + i;
        buf[i] ^= (uint8_t)(s_k1[idx % 512u] ^ s_k2[idx % 513u] ^ 0x37u);
    }
}

/* RGB(0..255) -> Y/Cb/Cr at 10 bits. The matrix is the exact inverse of the
 * Yuv2Rgb matrix in the ROM (0xE13E1FAC), in 20-bit fixed point: the round trip
 * is off by at most 0.12 of a 10-bit level, which is well under the rounding. */
static void rgb_to_ycc(int r, int g, int b, int *y, int *cb, int *cr)
{
    static const int32_t my[3]  = { 313757, 615513, 119306 };
    static const int32_t mcb[3] = { -176920, -347073, 523993 };
    static const int32_t mcr[3] = { 523993, -438917, -85076 };
    const int64_t one = (int64_t)1 << 20;
    const int64_t den = 255 * one;
    int64_t ny  = (int64_t)my[0] * r + (int64_t)my[1] * g + (int64_t)my[2] * b;
    int64_t ncb = (int64_t)mcb[0] * r + (int64_t)mcb[1] * g + (int64_t)mcb[2] * b;
    int64_t ncr = (int64_t)mcr[0] * r + (int64_t)mcr[1] * g + (int64_t)mcr[2] * b;
    int64_t yv  = (ny  * 1023 + den / 2) / den;
    int64_t cbv = (ncb * 1023);
    int64_t crv = (ncr * 1023);

    /* Round half away from zero on the SCALED value (the first version tested
     * the remainder of the unscaled numerator, which put half of all chroma
     * nodes one level off the host builder). */
    if (cbv >= 0) cbv = (2 * cbv + den) / (2 * den);
    else          cbv = -((-2 * cbv + den) / (2 * den));
    if (crv >= 0) crv = (2 * crv + den) / (2 * den);
    else          crv = -((-2 * crv + den) / (2 * den));

    if (yv < 0) yv = 0; else if (yv > 1023) yv = 1023;
    if (cbv < -511) cbv = -511; else if (cbv > 511) cbv = 511;
    if (crv < -511) crv = -511; else if (crv > 511) crv = 511;

    *y = (int)yv; *cb = (int)cbv; *cr = (int)crv;
}

static uint32_t pack_node(int y, int cb, int cr)
{
    return ((uint32_t)(cr & 0x3FF)) | ((uint32_t)(cb & 0x3FF) << 10) |
           ((uint32_t)(y & 0x3FF) << 20);
}

/* value/2 rounded half-to-even (np.rint), for the half-scale tail table.
 * Handles negative odd values symmetrically (-3 -> -2, -1 -> 0, -5 -> -4, +3 -> +4). */
static int r8_tail_round(int v)
{
    int neg = (v < 0);
    int av = neg ? -v : v;
    int q = av / 2;
    int r = av & 1;
    if (r != 0 && (q & 1)) q++;
    return neg ? -q : q;
}

/* Half-scale, eight-octant 5^3 table derived from the full node table. */
static void tail_from_nodes(const int y[17][17][17], const int cb[17][17][17],
                            const int cr[17][17][17], uint32_t out[1024])
{
    int o;
    for (o = 0; o < 8; o++)
    {
        int br = o & 1, bg = (o >> 1) & 1, bb = (o >> 2) & 1;
        int base = o * 128 + br + bg + bb;
        int ib, ig, ir;
        for (ib = 0; ib < 5; ib++)
        {
            int b = (bb ? 10 : 0) + 2 * ib; if (b > 16) b = 16;
            for (ig = 0; ig < 5; ig++)
            {
                int g = (bg ? 10 : 0) + 2 * ig; if (g > 16) g = 16;
                for (ir = 0; ir < 5; ir++)
                {
                    int r = (br ? 10 : 0) + 2 * ir; if (r > 16) r = 16;
                    /* half-to-even, like numpy's rint in the host builder */
                    int yv  = r8_tail_round(y[b][g][r]);
                    int cbv = r8_tail_round(cb[b][g][r]);
                    int crv = r8_tail_round(cr[b][g][r]);
                    if (yv > 512) yv = 512;
                    if (cbv > 256) cbv = 256;
                    if (cbv < -256) cbv = -256;
                    if (crv > 256) crv = 256;
                    if (crv < -256) crv = -256;
                    out[base + ib * 25 + ig * 5 + ir] = pack_node(yv, cbv, crv);
                }
            }
        }
    }
}

/* The keystream lives in ROM, so a different firmware would silently encrypt
 * the tables with the wrong bytes and install a corrupt (persistent) Picture
 * Style. The first 16 bytes of each table are pinned from the 1.5.0 dump. */
static int keystream_ok(void)
{
    static const uint8_t k1e[16] = { 0xF1,0x77,0x9E,0x97,0x19,0x71,0x7D,0xEF,
                                     0xD7,0x2C,0x58,0xA4,0x82,0x22,0x37,0x24 };
    static const uint8_t k2e[16] = { 0x5B,0x02,0xB7,0x07,0x5B,0x5E,0x8B,0xB5,
                                     0xE6,0xF9,0x7F,0x98,0x07,0xD7,0xD7,0x9C };
    int i;
    if (!s_k1 || !s_k2) return 0;
    for (i = 0; i < 16; i++)
        if (s_k1[i] != k1e[i] || s_k2[i] != k2e[i]) return 0;
    return 1;
}

/* Verify a finished blob the way scripts/r8_bin_builder.py's check() does, before
 * anything is allowed to install it: node bit 31:30 clear, T3==T1, black and
 * white sane. Runs on the blob, so it also covers a wrong keystream. */
static int blob_ok(const uint8_t *blob)
{
    uint32_t *t1 = 0, *t3 = 0;
    const size_t tsz = 17u * 17u * 17u * sizeof(uint32_t);
    int i, bad = 0, ok = 0;

    if (!keystream_ok()) return 0;
    t1 = malloc(tsz);
    t3 = malloc(tsz);
    if (!t1 || !t3) { free(t1); free(t3); return 0; }

    memcpy(t1, blob + t_off[0], tsz);
    memset(t3, 0, tsz);
    memcpy(t3, blob + t_off[2], tsz);
    xor_crypt((uint8_t *)t1, T_LEN, t_seed[0]);
    xor_crypt((uint8_t *)t3, T_LEN, t_seed[2]);

    for (i = 0; i < 17 * 17 * 17; i++)
    {
        if (t1[i] >> 30) bad++;
        if (t1[i] != t3[i]) bad++;
    }
    if (!bad)
    {
        uint32_t black = t1[0];
        uint32_t white = t1[16 * 289 + 16 * 17 + 16];
        int yb = (int)((black >> 20) & 0x3FF), yw = (int)((white >> 20) & 0x3FF);
        int cbb = (int)((black >> 10) & 0x3FF), cwb = (int)((white >> 10) & 0x3FF);
        int crb = (int)(black & 0x3FF), crw = (int)(white & 0x3FF);
        if (cbb >= 512) cbb -= 1024;
        if (cwb >= 512) cwb -= 1024;
        if (crb >= 512) crb -= 1024;
        if (crw >= 512) crw -= 1024;
        /* Wide limits: a faded look lifts black and dims white, a warm one tints it.
         * This only has to catch a table that is not a picture at all. */
        if (!(yb > 400 || yw < 500 || yw <= yb || cwb < -250 || cwb > 250 || crw < -250 || crw > 250))
            ok = 1;
    }
    free(t1);
    free(t3);
    return ok;
}

int r8_blob_validate(const uint8_t *blob)
{
    return blob_ok(blob) ? 0 : -1;
}

int r8_blob_build(uint8_t *out, const uint8_t *tpl, const char *name,
                  const uint8_t *cube)
{
    /* Heap-allocated only during bake (saves 122 KB of permanent BSS at boot
     * so ogate has enough heap for its 62+ MMU/RAM patches). */
    typedef int lut17_t[17][17];
    lut17_t *y = 0, *cb = 0, *cr = 0;
    uint32_t *nodes = 0, *tail = 0;
    const size_t nsz = 17u * 17u * 17u * sizeof(uint32_t);
    uint8_t *slot;
    int r, g, b, i, n;

    if (!out || !tpl || !cube) return -1;
    if (!s_k1 || !s_k2) r8_blob_keys_from_rom();

    /* Header sanity: the review pointed out that checking only two bytes lets
     * any file starting with "5C 44" through, and its opaque tone block would be
     * installed into a persistent Canon property. Check the whole known header. */
    if (tpl[0] != 0x5C || tpl[1] != 0x44 || tpl[2] != 0x01 || tpl[3] != 0x00)
        return -2;                                    /* u32[0] == 0x1445C */
    if (tpl[0x48] != 0x4C || tpl[0x49] != 0x00 ||
        tpl[0x4A] != 0xFC || tpl[0x4B] != 0x00)
        return -2;                                    /* u16[0x48], u16[0x4A] */
    if (tpl[0x38] != 0xEF || tpl[0x39] != 0xBE || tpl[0x3A] != 0xAD ||
        tpl[0x3B] != 0xDE || tpl[0x3C] != 0xEF || tpl[0x3D] != 0xBE ||
        tpl[0x3E] != 0xAD || tpl[0x3F] != 0xDE)
        return -2;                                    /* DEADBEEF x2 */

    y     = malloc(17u * sizeof(lut17_t));
    cb    = malloc(17u * sizeof(lut17_t));
    cr    = malloc(17u * sizeof(lut17_t));
    nodes = malloc(nsz);
    tail  = malloc(1024u * sizeof(uint32_t));
    if (!y || !cb || !cr || !nodes || !tail)
    {
        free(y); free(cb); free(cr); free(nodes); free(tail);
        return -4;
    }

    /* out == tpl is allowed: the camera builds the blob straight over the
     * template buffer, because holding two 83 KB copies is a lot of heap. */
    if (out != tpl) memcpy(out, tpl, R8_BLOB_SIZE);

    /* name: 32 bytes at +6 */
    for (i = 0; i < 32; i++) out[6 + i] = 0;
    if (name)
    {
        n = (int)strlen(name);
        if (n > 31) n = 31;
        for (i = 0; i < n; i++)
        {
            char c = name[i];
            out[6 + i] = (uint8_t)((c >= 32 && c < 127) ? c : '?');
        }
    }

    /* sliders are zero: the LUT carries the whole look, and a non-zero slider
     * would be applied on top of it */
    for (i = 0; i < 16; i++) out[0x28 + i] = 0;

    /* own-LUT flag */
    out[0x148] = 1; out[0x149] = 0;

    /* base style id: ColorAlgor rejects 0x86/0x87 */
    {
        uint16_t id = (uint16_t)(out[4] | (out[5] << 8));
        if (id == 0x86 || id == 0x87) { out[4] = 0x81; out[5] = 0; }
    }

    /* cube -> node tables */
    for (b = 0; b < 17; b++)
        for (g = 0; g < 17; g++)
            for (r = 0; r < 17; r++)
            {
                const uint8_t *p = cube + (((size_t)b * 17u + (size_t)g) * 17u + (size_t)r) * 3u;
                int yy, cbb, crr;
                rgb_to_ycc(p[0], p[1], p[2], &yy, &cbb, &crr);
                y[b][g][r] = yy; cb[b][g][r] = cbb; cr[b][g][r] = crr;
                nodes[((size_t)b * 17u + (size_t)g) * 17u + (size_t)r] = pack_node(yy, cbb, crr);
            }

    for (i = 0; i < T_SLOTS; i++)
    {
        slot = out + t_off[i];
        memcpy(slot, nodes, nsz);
        xor_crypt(slot, T_LEN, t_seed[i]);
    }

    memset(tail, 0, 1024u * sizeof(uint32_t));
    tail_from_nodes(y, cb, cr, tail);
    slot = out + TAIL_OFF;
    memcpy(slot, tail, 1024u * sizeof(uint32_t));
    xor_crypt(slot, TAIL_LEN, TAIL_SEED);

    free(y); free(cb); free(cr); free(nodes); free(tail);
    (void)T_LEN;
    if (!blob_ok(out)) return -3;      /* never hand out a blob we cannot verify */
    return 0;
}
