/* Host test: the main header of a movie CRM frame (96 bytes, codec 13: 64, with 10-bit data 52) in the header of a .CRM file
 * (modules/raw_video/mlv_lite/crm/crm_writer.h). All boxes around it and all offsets after it move.
 *
 *   gcc -O1 -Wall -fsanitize=address,undefined -o /tmp/t tools/host_tests/test_crm_cmp1.c && /tmp/t */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CRM_DATA_DIR "modules/raw_video/mlv_lite/crm/"
#include "../../modules/raw_video/mlv_lite/crm/crm_writer.h"

static uint8_t out[512 * 1024], cfg[CRM_CFG_MAX_BYTES];
static uint32_t offset[4], size[4];     /* table of contents: 1 XMP, 2 preview, 3 mdat */
static int tracks, configs;

static int is(const uint8_t *box, const char *type) { return !memcmp(box + 4, type, 4); }

/* every box must end where the one around it ends */
static void walk(uint32_t p, uint32_t end, uint32_t cfg_bytes)
{
    while (p < end)
    {
        const uint8_t *b = out + p;
        uint32_t n = crm_rd_be32(b), inside = 0;
        assert(end - p >= 8 && n >= 8 && n <= end - p);
        if (is(b, "trak")) tracks++;
        if (is(b, "moov") || is(b, "trak") || is(b, "mdia") || is(b, "minf") || is(b, "stbl")) inside = 8;
        if (is(b, "stsd")) inside = 16;
        if (is(b, "CRAW")) inside = 90;
        if (is(b, "uuid") && !tracks) inside = 24;     /* the first one in moov */
        if (is(b, "CTBO"))
        {
            for (uint32_t i = 0; i < crm_rd_be32(b + 8); i++)
            {
                const uint8_t *e = b + 12 + i * 20;
                uint32_t id = crm_rd_be32(e);
                if (id < 1 || id > 3) continue;
                offset[id] = crm_rd_be32(e + 8);
                size[id] = crm_rd_be32(e + 16);
            }
        }
        if (is(b, "CMP1"))
        {
            configs++;
            assert(n == 8 + cfg_bytes && !memcmp(b + 8, cfg, cfg_bytes));
        }
        if (inside) walk(p + inside, p + n, cfg_bytes);
        p += n;
    }
    assert(p == end);
}

static uint32_t header(uint32_t cfg_bytes, int sounds, int with_shot)
{
    static struct crm_frame frames[2] = { { 1200000, CRM_REGION / 512 }, { 1201000, CRM_REGION / 512 + 3000 } };
    static struct crm_sound sound[1] = { { 3840, CRM_REGION / 512 + 6000 } };
    static struct crm_shot shot = { .exp_num = 1, .exp_den = 50, .tv8 = 45, .av8 = 24, .fnumber10 = 28,
                                    .focal = 40, .lens_type = 4144, .lens = "EF40mm f/2.8 STM" };
    struct crm_tables t = { frames, sounds ? sound : 0, 2, sounds };
    struct crm_movie m = { .width = 6016, .height = 3400, .cfg = cfg, .cfg_bytes = cfg_bytes, .rate = { 25000, 1000, 25 },
                           .qt_time = 3880000000u, .iso = 800, .date19 = "2026:12:30 15:00:00", .shot = with_shot ? &shot : 0 };
    return crm_header(out, sizeof(out), &t, &m, CRM_REGION + 4000000);
}

int main(void)
{
    for (int i = 0; i < CRM_CFG_MAX_BYTES; i++) cfg[i] = i * 7 + 0x31;

    static const uint32_t sizes[] = { 52, 64, 96, 128 };
    for (int i = 0; i < 4 * 4; i++)
    {
        uint32_t end = header(sizes[i / 4], i & 1, i & 2);
        assert(end > 8 && !memcmp(out + end - 4, "free", 4));
        end -= 8;
        tracks = configs = 0;
        memset(offset, 0, sizeof(offset));
        walk(0, end, sizes[i / 4]);
        assert(configs == 1 && tracks == ((i & 1) ? 4 : 3));
        for (int k = 1; k <= 2; k++) assert(is(out + offset[k], "uuid") && crm_rd_be32(out + offset[k]) == size[k]);
        assert(offset[2] == offset[1] + size[1] && offset[2] + size[2] == end);
        assert(offset[3] == CRM_REGION - 16 && size[3] == 4000000 + 16);
    }
    assert(!header(48, 0, 0) && !header(54, 0, 0) && !header(95, 0, 0) && !header(132, 0, 0));
    printf("PASS\n");
    return 0;
}
