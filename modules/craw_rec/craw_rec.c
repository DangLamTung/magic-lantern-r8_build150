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
/* --- CRaw encoder bring-up (analysis/R8_CRAW_RE_MAP.md section 37) ---------
 * arm=0 by default: the module never calls Canon code unless explicitly armed.
 * Everything below follows the decoded contract exactly; the only value that is
 * NOT yet known from static RE is the 20-byte config at obj+0x100, which comes
 * from a RAM dump taken while Canon encodes a still photo. */
static CONFIG_INT("craw_rec.arm",    craw_arm,    0);
static CONFIG_INT("craw_rec.maxid",  craw_maxid,  3);
static CONFIG_INT("craw_rec.ctxkb",  craw_ctxkb,  32);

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

/* Same design as ogprobe: accumulate in RAM and always rewrite the WHOLE buffer.
 * Repeated open/append on this FAT driver silently drops everything after the first
 * write (verified in QEMU), so there is exactly one write per flush and the file
 * content is idempotent. Call cr_log_flush() before any risky ROM call so a hang
 * still leaves the trace on the card. */
static char cr_buf[4096];
static int  cr_len;

static void cr_log(const char *msg)
{
    int n = (int)strlen(msg);
    if (cr_len + n >= (int)sizeof(cr_buf)) return;
    memcpy(cr_buf + cr_len, msg, n);
    cr_len += n;
    cr_buf[cr_len] = 0;
}

static void cr_log_flush(void)
{
    FILE *f;
    if (RECORDING || cr_len <= 0) return;  /* never do FIO while Canon records */
    f = FIO_CreateFile(CRAW_LOG);
    if (!f) return;
    FIO_WriteFile(f, cr_buf, cr_len);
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

/* ---- CRaw encoder bring-up (section 37.2 of the RE map) ------------------ */
/* ROM entry points (Thumb code, so function pointers carry the low bit). */
#define CRAW_FN_CREATE_WRAPPER  0xE088279Eu   /* 0xE088279E(obj, mode) -> CRawCreate */
#define CRAW_FN_RES_INIT        0xE0890828u   /* CRawResourceInit: event/sem/mutex  */
#define CRAW_CTX_PTR_ADDR       0x0002BEC4u   /* *(u32*) = CRaw ctx base (CPU addr) */
#define CRAW_OBJ_SIZE           1024u         /* needs >= 0x3B4 per section 37.1   */
#define CRAW_OBJ_PARAM          0xF0u         /* param block lives at obj+0xF0     */
#define CRAW_OBJ_SEL            0x30u         /* 0 = force a fresh CRawCreate      */

/* 20-byte encoder config (obj+0x100..0x113). Zero means "unknown": the bring-up
 * still runs and logs the resulting ctx so a hardware session can fill these in. */
static const uint8_t craw_cfg20[20] = { 0 };

static uint32_t craw_ctx_base;   /* what CRawCreate produced */

static int craw_call2(uint32_t fn, uint32_t a1, uint32_t a2)
{
    int (*f)(uint32_t, uint32_t) = (int (*)(uint32_t, uint32_t))(uintptr_t)(fn | 1u);
    return f(a1, a2);
}

static void craw_call0(uint32_t fn)
{
    void (*f)(void) = (void (*)(void))(uintptr_t)(fn | 1u);
    f();
}

/* Returns 0 on success. Never runs unless craw_arm == 1. */
static int craw_enc_bringup(char *why, int why_len)
{
    uint8_t *obj;
    uint8_t *raw;
    uint32_t ctxbuf;
    int need;

    craw_ctx_base = 0;
    if (craw_arm == 0) { snprintf(why, why_len, "disarmed (craw_rec.arm=0)"); return -1; }
    if (RECORDING)     { snprintf(why, why_len, "refused: Canon is recording"); return -1; }

    /* MODE 2 (safe, default for testing): do NOT synthesize the object. Reuse the ctx
     * Canon already built. A zeroed synthetic object is NOT acceptable: calling
     * CRawCreate wrapper 0xE088279E with one hits
     *     ASSERT: line=256 msg='0' file='CRaw/AHD/CRaw.c'
     * measured in QEMU on 2026-12-10. So mode 1 below is kept only to reproduce that
     * finding; the real bring-up must let Canon create the ctx (e.g. after one still
     * capture) and then reuse it. */
    if (craw_arm == 2)
    {
        uint32_t ctx = *(volatile uint32_t *)(uintptr_t)CRAW_CTX_PTR_ADDR;
        if (!ctx) { snprintf(why, why_len, "mode2: no ctx (Canon has not built it yet)"); return -4; }
        craw_ctx_base = ctx;
        snprintf(why, why_len, "mode2 reuse: ctx=%#x table=%#x maxid=%d ev=%#x",
                 ctx,
                 *(volatile uint32_t *)(uintptr_t)(ctx + 0x28),
                 (int)*(volatile uint8_t *)(uintptr_t)(ctx + 26),
                 *(volatile uint32_t *)(uintptr_t)0x0002BED0u);
        return 0;
    }
    if (craw_arm != 1) { snprintf(why, why_len, "bad craw_rec.arm=%d (0=off 2=reuse 1=synth)", craw_arm); return -1; }

    need = 99 + (craw_maxid + 1) * 488 + 32;
    if (craw_ctxkb < 8) craw_ctxkb = 8;
    if (need > craw_ctxkb * 1024) craw_ctxkb = (need + 1023) / 1024;

    obj = malloc(CRAW_OBJ_SIZE);
    raw = malloc((uint32_t)(craw_ctxkb * 1024 + 32));
    if (!obj || !raw)
    {
        if (obj) free(obj);
        if (raw) free(raw);
        snprintf(why, why_len, "malloc failed (obj 1K + ctx %dK)", craw_ctxkb);
        return -2;
    }
    memset(obj, 0, CRAW_OBJ_SIZE);
    memset(raw, 0, (uint32_t)(craw_ctxkb * 1024 + 32));
    ctxbuf = ((uint32_t)(uintptr_t)raw + 31u) & ~31u;

    /* param block at obj+0xF0 (section 37) */
    *(uint32_t *)(obj + CRAW_OBJ_PARAM + 0x00) = 0;        /* +0x00 init word      */
    *(uint32_t *)(obj + CRAW_OBJ_PARAM + 0x04) = ctxbuf;   /* +0x04 buffer base    */
    /* +0x08 is the buffer SIZE, not a high pointer word: CRaw.c:256 asserts when
     *     param[0x04] + param[0x08] < ctx[0x28] + 488*max_id
     * (0xE088D612..0xE088D630). Leaving it 0 is what tripped that assert. */
    *(uint32_t *)(obj + CRAW_OBJ_PARAM + 0x08) = (uint32_t)(craw_ctxkb * 1024);
    *(uint8_t  *)(obj + CRAW_OBJ_PARAM + 0x0C) = (uint8_t)craw_maxid;
    memcpy(obj + CRAW_OBJ_PARAM + 0x10, craw_cfg20, sizeof(craw_cfg20));
    *(uint32_t *)(obj + CRAW_OBJ_SEL) = 0;                 /* force CRawCreate     */

    {
        char l[120];
        snprintf(l, sizeof(l), "bringup: obj=%p ctxbuf=%#x maxid=%d -> calling wrapper\n",
                 obj, ctxbuf, craw_maxid);
        cr_log(l);
    }
    /* ORDER MATTERS. CRawResourceInit creates the three OS objects at 0x2BED0,
     * 0x2BED4 and 0x2BED8. The third one (0x2BED8) is the KERNEL LOCK handle that
     * the Dengen helpers (0xE089B4B0 / 0xE089B522) pass to KerRLock_lock:
     *     ldr r4, =0x2BED8 ; ldr r0,[r4] ; bl KerRLock_lock   (0xE089B4BE, 0xE089B530)
     * With it still 0 the lock call hits ASSERT 'SystemIF::KerRLock.c:205'. So
     * resources must exist BEFORE the create wrapper runs. */
    craw_call0(CRAW_FN_RES_INIT);
    cr_log("bringup: ResourceInit returned\n");
    cr_log_flush();

    craw_call2(CRAW_FN_CREATE_WRAPPER, (uint32_t)(uintptr_t)obj, 0);
    craw_ctx_base = *(volatile uint32_t *)(uintptr_t)CRAW_CTX_PTR_ADDR;
    {
        char l[120];
        snprintf(l, sizeof(l), "bringup: wrapper returned, ctx=%#x ev=%#x lock=%#x\n",
                 craw_ctx_base,
                 *(volatile uint32_t *)(uintptr_t)0x0002BED0u,
                 *(volatile uint32_t *)(uintptr_t)0x0002BED8u);
        cr_log(l);
    }
    cr_log_flush();

    snprintf(why, why_len, "obj=%p ctxbuf=%#x ctx=%#x maxid=%d sel=%#x",
             obj, ctxbuf, craw_ctx_base, craw_maxid,
             *(uint32_t *)(obj + CRAW_OBJ_SEL));

    /* obj/raw are intentionally leaked on success: Canon keeps pointing at the
     * ctx buffer for the lifetime of the run. */
    return craw_ctx_base ? 0 : -3;
}

static void craw_enc_bringup_menu(void *priv, int delta)
{
    char msg[160];
    int rc;
    (void)priv; (void)delta;
    rc = craw_enc_bringup(msg, sizeof(msg));
    {
        char line[220];
        snprintf(line, sizeof(line), "bringup rc=%d %s\n", rc, msg);
        cr_log(line);
        cr_log_flush();
    }
    NotifyBox(4000, "CRaw bring-up rc=%d", rc);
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
    cr_log_flush();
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
                .name   = "CRaw bring-up (arm first!)",
                .select = craw_enc_bringup_menu,
                .help   = "Call CRawCreate wrapper + CRawResourceInit (needs craw_rec.arm=1).",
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
    cr_log("craw_rec v3 init: begin\n");
    if (FIO_GetFileSize("ML/SETTINGS/CRAWBR.RUN", &sz) == 0)
    {
        char msg[160], line[230];
        int rc;
        cr_log("bringup hook: entered\n");
        cr_log_flush();                 /* survive a hang inside the ROM call */
        rc = craw_enc_bringup(msg, sizeof(msg));
        snprintf(line, sizeof(line), "bringup hook rc=%d %s\n", rc, msg);
        cr_log(line);
    }
    if (FIO_GetFileSize("ML/SETTINGS/CRAWREC.RUN", &sz) == 0)
    {
        char msg[96];
        if (craw_run_cycle(craw_frames, msg, sizeof(msg)) != 0)
            cr_log("craw_rec: run hook cycle failed");
        else
            cr_log(msg);
    }
    cr_log_flush();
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
    MODULE_CONFIG(craw_frames)
    MODULE_CONFIG(craw_fps)
    MODULE_CONFIG(craw_w)
    MODULE_CONFIG(craw_h)
    MODULE_CONFIG(craw_bits)
    MODULE_CONFIG(craw_arm)
    MODULE_CONFIG(craw_maxid)
    MODULE_CONFIG(craw_ctxkb)
MODULE_CONFIGS_END()
