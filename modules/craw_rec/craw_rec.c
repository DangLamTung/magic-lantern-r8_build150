/** craw_rec — CRX / C-RAW RAW-video recorder for Canon EOS R8 1.5.0.
 *
 * Step 3 of analysis/R8_CRAW_VIDEO_PLAN.md: the on-camera integration target.
 *
 * This module owns the *container* half of the CRAW pipeline: it streams frames
 * into a Magic Lantern Video file whose videoClass is
 *
 *     MLV_VIDEO_CLASS_RAW (1) | CRX extension flag (0x10)
 *
 * and whose VIDF payloads are self-contained CRX units:
 *
 *     MainHeader 0x80 B + SubHeader 0x600 B + tile bitstream
 *
 * (header layout proven in analysis/R8_CRAW_RE_MAP.md sections 15, 19, 20, 22, 24,
 * 27 — CRX version 0x100 for codec mode 1, 0x200 for mode 2, and the LibRaw
 * `crx.cpp` decoder confirms the tile/component/subband markers.)
 *
 * The frame *source* is pluggable: `craw_frame_source()` is the single place where
 * a frame enters the writer. Today only the synthetic source is implemented, so a
 * record cycle can be exercised end-to-end in QEMU and cross-checked on the host by
 * `tools/crx_pack.py`. Step 2 of the plan replaces that source body with the CRaw
 * hardware encoder call — the container path itself will not change.
 *
 * Nothing here touches Canon memory: the module writes exactly one file under
 * ML/LOGS when explicitly triggered, and never runs while Canon is recording.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>
#include <mem.h>
#include <config.h>
#include <lens.h>
#include <property.h>

static CONFIG_INT("craw_rec.frames", craw_frames, 24);
static CONFIG_INT("craw_rec.fps",    craw_fps,    25);
static CONFIG_INT("craw_rec.w",      craw_w,      3840);
static CONFIG_INT("craw_rec.h",      craw_h,      2560);
static CONFIG_INT("craw_rec.bits",   craw_bits,   14);

#define CRAWL_PATH      "ML/LOGS/CRAW_TEST.MLV"
#define CRAW_LOG        "ML/LOGS/CRAWREC.LOG"

/* ---- MLV block layout (mlv.h, packed little endian) ---------------------- */
#define MLV_CLASS_RAW   0x01
#define MLV_CLASS_CRX   0x10
#define MLV_BLK_HDR     16
#define MLV_FILE_HDR    60
#define MLV_VIDF_HDR    32
#define CRX_MAIN        0x80
#define CRX_SUB         0x600
#define CRAW_TILE       1024
#define CRAW_UNIT       (CRX_MAIN + CRX_SUB + CRAW_TILE)
#define CRAW_FRAME_SZ   (MLV_VIDF_HDR + CRAW_UNIT)

static FILE *cr_f;
static int   cr_frames;
static uint32_t cr_fps;
static uint8_t cr_hdr[MLV_FILE_HDR];

static void cr_le32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void cr_le64(uint8_t *p, uint64_t v) { cr_le32(p,(uint32_t)v); cr_le32(p+4,(uint32_t)(v>>32)); }
static void cr_le16(uint8_t *p, uint16_t v) { p[0]=v; p[1]=v>>8; }

static void cr_log(const char *msg)
{
    FILE *f;
    if (RECORDING) return;                 /* never do FIO while Canon records */
    f = FIO_CreateFile(CRAW_LOG);
    if (!f) return;
    FIO_WriteFile(f, msg, (int)strlen(msg));
    FIO_CloseFile(f);
}

static int cr_write(const void *buf, int len)
{
    if (!cr_f) return 0;
    return FIO_WriteFile(cr_f, buf, len);
}

/* ---- writer ------------------------------------------------------------- */
static int craw_mlv_begin(uint32_t fps_num)
{
    uint8_t h[MLV_FILE_HDR];

    memset(h, 0, sizeof(h));
    memcpy(h, "MLVI", 4);
    cr_le32(h + 4, MLV_FILE_HDR);
    cr_le64(h + 8, 0);
    memcpy(h + 16, "v2.0\0\0\0\0", 8);
    cr_le64(h + 24, 0x4352583030313031ULL);   /* fileGuid marks a CRAW packer */
    cr_le16(h + 32, 0);                       /* fileNum */
    cr_le16(h + 34, 1);                       /* fileCount */
    cr_le32(h + 36, 0);                       /* fileFlags */
    cr_le16(h + 40, MLV_CLASS_RAW | MLV_CLASS_CRX);
    cr_le16(h + 42, 0);                       /* audioClass */
    cr_le32(h + 44, 0);                       /* videoFrameCount, patched at close */
    cr_le32(h + 48, 0);                       /* audioFrameCount */
    cr_le32(h + 52, fps_num);
    cr_le32(h + 56, 1);

    memcpy(cr_hdr, h, MLV_FILE_HDR);
    cr_f = FIO_CreateFile(CRAWL_PATH);
    cr_frames = 0;
    cr_fps = fps_num ? fps_num : 25;
    if (!cr_f) return -1;
    if (cr_write(h, MLV_FILE_HDR) != MLV_FILE_HDR) { FIO_CloseFile(cr_f); cr_f = 0; return -2; }
    return 0;
}

static int craw_mlv_add(const uint8_t *unit, int len)
{
    uint8_t h[MLV_VIDF_HDR];

    if (!cr_f || len <= 0) return -1;
    memset(h, 0, sizeof(h));
    memcpy(h, "VIDF", 4);
    cr_le32(h + 4, (uint32_t)(MLV_VIDF_HDR + len));      /* TOTAL size, header included */
    cr_le64(h + 8, (uint64_t)cr_frames * 1000000ULL / cr_fps);
    cr_le32(h + 16, (uint32_t)cr_frames);                /* frameNumber */
    cr_le16(h + 20, 0); cr_le16(h + 22, 0);              /* cropPos */
    cr_le16(h + 24, 0); cr_le16(h + 26, 0);              /* panPos */
    cr_le32(h + 28, 0);                                  /* frameSpace */
    if (cr_write(h, MLV_VIDF_HDR) != MLV_VIDF_HDR) return -2;
    if (cr_write(unit, len) != len) return -3;
    cr_frames++;
    return 0;
}

static void craw_mlv_end(void)
{
    if (!cr_f) return;
    cr_le32(cr_hdr + 44, (uint32_t)cr_frames);
    if (FIO_SeekSkipFile(cr_f, 0, SEEK_SET) == 0)
        FIO_WriteFile(cr_f, cr_hdr, MLV_FILE_HDR);
    FIO_CloseFile(cr_f);
    cr_f = 0;
}

/* ---- frame source ------------------------------------------------------- */
/* Returns the number of bytes written into `unit`, or <0 on error.
 * This is the SINGLE seam where plan step 2 (the CRaw hardware encoder) plugs in:
 * it will fill `unit` with the real MainHeader/SubHeader/bitstream instead of the
 * synthetic pattern below. */
static int craw_frame_source(void *ctx, uint8_t *unit, int unit_max, int idx)
{
    uint8_t *main_h = unit;
    uint8_t *sub_h  = unit + CRX_MAIN;
    uint8_t *tile   = sub_h + CRX_SUB;
    uint16_t w = (uint16_t)craw_w, h = (uint16_t)craw_h;
    int k;

    (void)ctx;
    if (unit_max < CRAW_UNIT) return -1;
    memset(unit, 0, CRAW_UNIT);

    cr_le16(main_h + 0x00, w);
    cr_le16(main_h + 0x02, h);
    cr_le16(main_h + 0x04, 64);          /* tile width  */
    cr_le16(main_h + 0x06, 64);          /* tile height */
    cr_le16(main_h + 0x38, 9);
    cr_le16(main_h + 0x3A, 0x10);
    cr_le16(main_h + 0x3C, 9);
    cr_le16(main_h + 0x3E, 0x80);
    main_h[8] = (uint8_t)(craw_bits & 0xFF);   /* bit depth */

    cr_le16(sub_h + 0x1C8, 2);
    cr_le32(sub_h + 0x1CC, w);
    cr_le32(sub_h + 0x1D0, h);

    for (k = 0; k < CRAW_TILE; k++)
        tile[k] = (uint8_t)((idx * 37 + k) & 0xFF);
    return CRAW_UNIT;
}

/* ---- record cycle ------------------------------------------------------- */
static int craw_run_cycle(int frames, char *why, int why_len)
{
    static uint8_t unit[CRAW_UNIT];
    int i, rc;

    if (RECORDING)             { snprintf(why, why_len, "refused: Canon is recording"); return -1; }
    if (frames < 1 || frames > 600) { snprintf(why, why_len, "refused: frames %d out of range", frames); return -1; }

    rc = craw_mlv_begin((uint32_t)craw_fps);
    if (rc) { snprintf(why, why_len, "begin failed rc=%d", rc); return -2; }

    for (i = 0; i < frames; i++)
    {
        int n = craw_frame_source(0, unit, CRAW_UNIT, i);
        if (n < 0)                     { snprintf(why, why_len, "frame source failed at %d", i); craw_mlv_end(); return -3; }
        rc = craw_mlv_add(unit, n);
        if (rc)                        { snprintf(why, why_len, "write failed at frame %d rc=%d", i, rc); craw_mlv_end(); return -4; }
    }
    craw_mlv_end();
    snprintf(why, why_len, "ok %d frames, %d bytes each, total %d",
             cr_frames, CRAW_FRAME_SZ, MLV_FILE_HDR + cr_frames * CRAW_FRAME_SZ);
    return 0;
}

/* ---- menu / hooks ------------------------------------------------------- */
static void craw_run_menu(void *priv, int delta)
{
    char msg[96];
    int rc;
    (void)priv; (void)delta;
    rc = craw_run_cycle(craw_frames, msg, sizeof(msg));
    cr_log(msg);
    NotifyBox(3000, "CRAW rc=%d %s", rc, msg);
}

static struct menu_entry craw_menu[] = {
    {
        .name   = "CRAW recorder",
        .select = menu_open_submenu,
        .help   = "CRX / C-RAW RAW video recorder (MLV with CRX-class frames).",
        .children = (struct menu_entry[]) {
            {
                .name   = "Run synthetic record cycle",
                .select = craw_run_menu,
                .help   = "Write ML/LOGS/CRAW_TEST.MLV through the real streaming path.",
            },
            {
                .name   = "Frames per cycle",
                .priv   = &craw_frames,
                .min    = 1, .max = 600,
                .help   = "How many frames the synthetic cycle writes.",
            },
            {
                .name   = "Target fps",
                .priv   = &craw_fps,
                .min    = 1, .max = 120,
                .help   = "Nominal fps recorded in the MLV header.",
            },
            MENU_EOL,
        },
    },
};

static unsigned int craw_init(void)
{
    uint32_t sz = 0;
    menu_add("Movie", craw_menu, COUNT(craw_menu));
    if (FIO_GetFileSize("ML/SETTINGS/CRAWREC.RUN", &sz) == 0)
    {
        char msg[96];
        if (craw_run_cycle(craw_frames, msg, sizeof(msg)) != 0)
            cr_log("craw_rec: run hook cycle failed");
        else
            cr_log(msg);
    }
    return 0;
}

static unsigned int craw_deinit(void)
{
    craw_mlv_end();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(craw_init)
    MODULE_DEINIT(craw_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
MODULE_CONFIGS_END()
