/* Host test for modules/raw_video/mlv_lite/crx_size.h
 *
 *   cc -Wall -Wextra -o /tmp/t tools/host_tests/test_crx_size.c && /tmp/t
 *
 * Every CRX size in every sensor readout of the R8: alignment, fit, and position of the
 * crop window, with the margins of src/raw.c and the rounding of crop_x() / crop_y().
 */
#include <stdio.h>
#include "../../modules/raw_video/mlv_lite/crx_size.h"
#include "../../modules/raw_video/mlv_lite/f4k.h"

static const struct { const char * name; int w, h, left, right, top, bottom; float squeeze; int fits; } readouts[] = {
    { "3x6 2064x688",  2064,  688,  52,  0, 16, 4, 2.0f, 0x01 },
    { "3x3 2064x1168", 2064, 1168,  52,  0, 32, 0, 1.0f, 0x01 },
    { "1:1 6192x3496", 6192, 3496, 154, 12, 96, 0, 1.0f, 0x1FFF },
    { "1:1 6192x4120", 6192, 4120, 154, 12, 96, 0, 1.0f, 0x1FFF },
};

static int failed;
#define CHECK(c) do { if (!(c)) { printf("  FAILED line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

int main(void)
{
    static const char * labels[] =
        #define CHOICES(...) { __VA_ARGS__ }
        CRX_SIZE_CHOICES;
    CHECK((int) (sizeof(labels) / sizeof(labels[0])) == CRX_SIZE_COUNT);

    for (int i = 0; i < CRX_SIZE_COUNT; i++)
    {
        int w = 0, h = 0;
        CHECK(sscanf(labels[i], "%dx%d", &w, &h) == 2 && w == crx_sizes[i].w && h == crx_sizes[i].h);
        CHECK((crx_sizes[i].w % 32 == 0 || i == CRX_SIZE_4K_FULL) && crx_sizes[i].h % 2 == 0);
    }

    CHECK(crx_sizes[CRX_SIZE_4K_FULL].w == F4K_WIDTH && crx_sizes[CRX_SIZE_4K_FULL].h == F4K_HEIGHT);
    CHECK(crx_size_valid(-1) == 0 && crx_size_valid(CRX_SIZE_COUNT) == 0 && crx_size_valid(0x7FFFFFFF) == 0);
    CHECK(crx_size_valid(CRX_SIZE_COUNT - 1) == CRX_SIZE_COUNT - 1);

    for (int r = 0; r < (int) (sizeof(readouts) / sizeof(readouts[0])); r++)
    {
        int x1 = readouts[r].left, x2 = readouts[r].w - readouts[r].right;
        int y1 = readouts[r].top,  y2 = readouts[r].h - readouts[r].bottom;
        int left = (x1 + 31) & ~31, top = (y1 + 1) & ~1;
        int max_x = (x2 & ~31) - left, max_y = (y2 - y1) & ~1;

        for (int i = 0; i < CRX_SIZE_COUNT; i++)
        {
            if (i == CRX_SIZE_4K_FULL) continue;    /* not a crop, see f4k.h */
            int x, y;
            int fits = crx_size_fit(i, max_x, max_y, readouts[r].squeeze, &x, &y);
            int cx = (left + (max_x - x) / 2) & ~31, cy = (top + (max_y - y) / 2) & ~1;
            if (cx < left) cx = left;
            printf("%s max %dx%d: %-22s -> %dx%d at %d,%d %s\n", readouts[r].name, max_x, max_y,
                   labels[i], x, y, cx, cy, fits ? "" : "refused");

            CHECK(fits == ((readouts[r].fits >> i) & 1));
            CHECK(x > 0 && y > 0 && x % 32 == 0 && y % 2 == 0);
            CHECK(cx >= x1 && cx + x <= x2 && cy >= y1 && cy + y <= y2);
            for (int bpp = 10; bpp <= 14; bpp += 2)
            {
                CHECK(cx * bpp / 8 % 8 == 0);           /* start address */
                CHECK(x * y * bpp / 8 % 4 == 0);        /* ASSERT in update_resolution_params */
            }
            if (fits) CHECK(x == crx_sizes[i].w && y * readouts[r].squeeze == crx_sizes[i].h);
        }
    }

    puts(failed ? "FAILED" : "OK");
    return failed;
}
