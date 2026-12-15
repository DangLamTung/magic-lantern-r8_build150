/* Host harness for cube_conv.h: reads the stock Lucky cubes straight out of the
 * ROM image, converts a .cube with the SAME integer code the camera runs, and
 * writes a .lut so it can be diffed against scripts/lut_make.py.
 *
 *   cube_conv_host ROM.bin in.cube|- out.lut [cubes=3|1] [index]
 * "-" as the cube = identity compose.  Exit 2 on a parse error. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../cube_conv.h"

#define LUT_AREA_OFS 0x1477880u   /* 0xE1477880 - 0xE0000000 */

int main(int argc, char **argv)
{
    FILE *f; uint8_t *rom; long rl; cc_t c; cc_stats_t st; int ncubes, first, i;
    uint32_t *out;
    if (argc < 4) { fprintf(stderr, "usage\n"); return 1; }
    ncubes = argc > 4 ? atoi(argv[4]) : 3;
    first = argc > 5 ? atoi(argv[5]) : 0;
    f = fopen(argv[1], "rb"); if (!f) return 1;
    fseek(f, 0, SEEK_END); rl = ftell(f); fseek(f, 0, SEEK_SET);
    rom = malloc(rl); if (fread(rom, 1, rl, f) != (size_t)rl) return 1; fclose(f);

    memset(&st, 0, sizeof st);
    cc_init(&c);
    if (strcmp(argv[2], "-"))
    {
        char buf[4096]; size_t n; /* odd chunk size on purpose: lines span reads */
        f = fopen(argv[2], "rb"); if (!f) return 1;
        while ((n = fread(buf, 1, 997, f)) > 0) cc_feed(&c, buf, (uint32_t)n);
        fclose(f);
        if (cc_finish(&c)) { fprintf(stderr, "PARSE ERROR: %s (line has %d chars, entries %u/%u)\n",
                                     cc_err_str(c.err), c.ll, (unsigned)c.count, (unsigned)c.expect); return 2; }
        fprintf(stderr, "cube: kind=%dD n=%d stored=%d stride=%d clamped_values=%u\n",
                c.kind, c.n, c.ne, c.stride, (unsigned)c.clamped);
    }
    out = malloc((size_t)ncubes * CC_WORDS * 4);
    for (i = 0; i < ncubes; i++)
    {
        const uint32_t *stock = (const uint32_t *)(rom + LUT_AREA_OFS + (size_t)(first + i) * CC_WORDS * 4);
        cc_compose(stock, out + (size_t)i * CC_WORDS, CC_WORDS, strcmp(argv[2], "-") ? &c : NULL, &st);
    }
    f = fopen(argv[3], "wb"); fwrite(out, 4, (size_t)ncubes * CC_WORDS, f); fclose(f);
    fprintf(stderr, "stats: in_clamped=%u y_sat=%u uv_sat=%u\n",
            (unsigned)st.in_clamped, (unsigned)st.y_sat, (unsigned)st.uv_sat);
    cc_free(&c);
    return 0;
}
