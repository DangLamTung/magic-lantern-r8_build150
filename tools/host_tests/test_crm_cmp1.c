/* Host test for variable-length CMP1 support in crm_writer.h (codec 13: 64 B, codec 16: 96 B). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CRM_INCBIN_H
static uint8_t crm_head[27045];
static uint8_t crm_ctmd[34836];
static uint8_t crm_preview_jpeg[10827];
static uint8_t crm_xmp[2048];
#define CRM_INCBIN(name, size, file)

#include "../../modules/raw_video/mlv_lite/crm/crm_writer.h"

static void load_file(const char *path, uint8_t *dst, size_t expected)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    size_t n = fread(dst, 1, expected, f);
    assert(n == expected);
    fclose(f);
}

static int found_cmp1;
static uint32_t cmp1_payload_len;
static uint8_t cmp1_payload[CRM_CFG_MAX_BYTES];
static int found_ctbo;
static uint64_t ctbo_xmp_off, ctbo_xmp_sz, ctbo_prvw_off, ctbo_prvw_sz, ctbo_mdat_off, ctbo_mdat_sz;
static int trak_count;

static int is_container(const char *t)
{
    return !memcmp(t, "moov", 4) || !memcmp(t, "trak", 4) || !memcmp(t, "mdia", 4) ||
           !memcmp(t, "minf", 4) || !memcmp(t, "stbl", 4);
}

static void walk_boxes(const uint8_t *buf, uint32_t start, uint32_t end, int depth)
{
    uint32_t p = start;
    while (p < end)
    {
        assert(end - p >= 8);
        uint32_t sz = crm_rd_be32(buf + p);
        const char *typ = (const char *)(buf + p + 4);
        if (!(sz >= 8 && sz <= end - p))
        {
            fprintf(stderr, "BAD BOX depth=%d p=%u end=%u sz=%u type='%.4s'\n", depth, p, end, sz, typ);
            assert(0);
        }

        if (!memcmp(typ, "trak", 4)) trak_count++;

        if (!memcmp(typ, "uuid", 4) && sz >= 24)
        {
            /* First uuid inside moov contains CTBO */
            for (uint32_t c = p + 24; c + 8 <= p + sz; )
            {
                uint32_t csz = crm_rd_be32(buf + c);
                if (csz < 8 || c + csz > p + sz) break;
                if (!memcmp(buf + c + 4, "CTBO", 4) && csz >= 8 + 4 + 3 * 20)
                {
                    const uint8_t *cb = buf + c + 8;
                    uint32_t cnt = crm_rd_be32(cb);
                    assert(cnt >= 3);
                    for (uint32_t i = 0; i < cnt; i++)
                    {
                        const uint8_t *e = cb + 4 + i * 20;
                        uint32_t idx = crm_rd_be32(e);
                        uint64_t off = ((uint64_t)crm_rd_be32(e + 4) << 32) | crm_rd_be32(e + 8);
                        uint64_t esz = ((uint64_t)crm_rd_be32(e + 12) << 32) | crm_rd_be32(e + 16);
                        if (idx == 1) { ctbo_xmp_off = off; ctbo_xmp_sz = esz; }
                        if (idx == 2) { ctbo_prvw_off = off; ctbo_prvw_sz = esz; }
                        if (idx == 3) { ctbo_mdat_off = off; ctbo_mdat_sz = esz; }
                    }
                    found_ctbo = 1;
                }
                c += csz;
            }
        }
        else if (!memcmp(typ, "stsd", 4))
        {
            assert(sz >= 16);
            walk_boxes(buf, p + 16, p + sz, depth + 1);
        }
        else if (!memcmp(typ, "CRAW", 4))
        {
            /* Canon CRAW sample entry: 8 (box) + 78 (VideoSampleEntry) + 4 (u32 version/flags) = 90 bytes */
            assert(sz >= 90);
            walk_boxes(buf, p + 90, p + sz, depth + 1);
        }
        else if (!memcmp(typ, "CMP1", 4))
        {
            found_cmp1++;
            cmp1_payload_len = sz - 8;
            assert(cmp1_payload_len <= sizeof(cmp1_payload));
            memcpy(cmp1_payload, buf + p + 8, cmp1_payload_len);
        }
        else if (is_container(typ))
        {
            walk_boxes(buf, p + 8, p + sz, depth + 1);
        }
        p += sz;
    }
    assert(p == end);
}

static void run_case(const char *name, uint32_t cfg_bytes, uint32_t sounds, int with_shot)
{
    uint32_t cap = 512 * 1024;
    uint8_t *out = calloc(1, cap);
    assert(out != NULL);

    uint8_t cfg[CRM_CFG_MAX_BYTES];
    for (uint32_t i = 0; i < sizeof(cfg); i++)
        cfg[i] = (uint8_t)((i * 7 + 0x31) & 0xFF);
    cfg[0] = 0xFF;
    cfg[1] = 0x10;

    struct crm_frame frames[4];
    for (int i = 0; i < 4; i++)
    {
        frames[i].bytes = 1200000u + (uint32_t)i * 1000u;
        frames[i].sector = (CRM_REGION / 512u) + (uint32_t)i * 3000u;
    }
    struct crm_sound snd[2];
    snd[0].samples = 24000;
    snd[0].sector = (CRM_REGION / 512u) + 12000u;
    snd[1].samples = 20000;
    snd[1].sector = (CRM_REGION / 512u) + 12200u;

    struct crm_tables tbl = {
        .frame = frames,
        .sound = sounds ? snd : NULL,
        .frames = 4,
        .sounds = sounds,
    };
    struct crm_shot shot = {
        .exp_num = 1, .exp_den = 50, .tv8 = 45, .av8 = 24,
        .fnumber10 = 28, .focal = 40, .lens_type = 4144,
        .lens = "EF40mm f/2.8 STM",
    };
    struct crm_movie mv = {
        .width = 4016,
        .height = 2256,
        .cfg = cfg,
        .cfg_bytes = cfg_bytes,
        .rate = { 25000u, 1000u, 25u },
        .qt_time = 3880000000u,
        .iso = 800,
        .date19 = "2026:12:30 15:00:00",
        .shot = with_shot ? &shot : NULL,
    };

    uint64_t file_bytes = (uint64_t)CRM_REGION + 12200ull * 512ull + 20000ull * 4ull;
    uint32_t len = crm_header(out, cap, &tbl, &mv, file_bytes);
    assert(len > 0 && len < cap);

    /* crm_header() stops right after the 8-byte 'free' box header (or check top-level boxes before 'free'). */
    assert(len >= 8 && !memcmp(out + len - 4, "free", 4));
    uint32_t boxes_end = len - 8;

    found_cmp1 = 0;
    found_ctbo = 0;
    trak_count = 0;
    ctbo_xmp_off = ctbo_xmp_sz = ctbo_prvw_off = ctbo_prvw_sz = ctbo_mdat_off = ctbo_mdat_sz = 0;
    memset(cmp1_payload, 0, sizeof(cmp1_payload));

    walk_boxes(out, 0, boxes_end, 0);

    uint32_t expect_cfg = cfg_bytes ? cfg_bytes : CRM_CFG_BYTES;
    assert(found_cmp1 == 1);
    assert(cmp1_payload_len == expect_cfg);
    assert(memcmp(cmp1_payload, cfg, expect_cfg) == 0);
    assert(trak_count == (sounds ? 4 : 3));

    assert(found_ctbo == 1);
    assert(ctbo_xmp_off + ctbo_xmp_sz <= boxes_end);
    assert(!memcmp(out + ctbo_xmp_off + 4, "uuid", 4));
    assert(crm_rd_be32(out + ctbo_xmp_off) == ctbo_xmp_sz);
    assert(ctbo_prvw_off == ctbo_xmp_off + ctbo_xmp_sz);
    assert(ctbo_prvw_off + ctbo_prvw_sz == boxes_end);
    assert(!memcmp(out + ctbo_prvw_off + 4, "uuid", 4));
    assert(crm_rd_be32(out + ctbo_prvw_off) == ctbo_prvw_sz);
    assert(ctbo_mdat_off == CRM_REGION - 16u);
    assert(ctbo_mdat_sz == file_bytes - (CRM_REGION - 16u));

    printf("PASS %-26s cfg=%3uB snd=%u shot=%d header=%uB\n", name, expect_cfg, sounds, with_shot, len);
    free(out);
}

int main(void)
{
    load_file("modules/raw_video/mlv_lite/crm/crm_head.dat", crm_head, sizeof(crm_head));
    load_file("modules/raw_video/mlv_lite/crm/crm_ctmd.dat", crm_ctmd, sizeof(crm_ctmd));
    load_file("modules/raw_video/mlv_lite/crm/crm_preview.jpg", crm_preview_jpeg, sizeof(crm_preview_jpeg));
    load_file("modules/raw_video/mlv_lite/crm/crm_xmp.dat", crm_xmp, sizeof(crm_xmp));

    run_case("codec13_default_nosound", 0, 0, 0);
    run_case("codec13_64B_sound_shot", 64, 2, 1);
    run_case("codec16_96B_nosound", 96, 0, 0);
    run_case("codec16_96B_sound_shot", 96, 2, 1);
    run_case("codec16_128B_sound_shot", 128, 2, 1);

    /* Reject unaligned or out-of-range cfg_bytes */
    uint8_t out[64];
    struct crm_frame fr = { .bytes = 1024, .sector = CRM_REGION / 512u };
    struct crm_tables tbl = { .frame = &fr, .sound = NULL, .frames = 1, .sounds = 0 };
    uint8_t cfg[128] = { 0xFF, 0x10 };
    struct crm_movie bad = {
        .width = 4016, .height = 2256, .cfg = cfg, .cfg_bytes = 95,
        .rate = { 25000u, 1000u, 25u }
    };
    assert(crm_header(out, sizeof(out), &tbl, &bad, CRM_REGION + 100000) == 0);
    bad.cfg_bytes = 132;
    assert(crm_header(out, sizeof(out), &tbl, &bad, CRM_REGION + 100000) == 0);
    bad.cfg_bytes = 60;
    assert(crm_header(out, sizeof(out), &tbl, &bad, CRM_REGION + 100000) == 0);
    printf("PASS invalid cfg_bytes rejected\n");
    return 0;
}
