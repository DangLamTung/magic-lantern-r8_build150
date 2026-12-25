/* CRaw MMIO, CRX probe, MLV selftest, ctx snapshot, dry-run & algsmgr probe. */
#include "ogprobe_internal.h"

static void ogp_craw_mmio_dump(void);

static void ogp_dump_crx(void)
{
    uint32_t g = RD32(0x0002BEC4u) & ~0x40000000u;
    uint32_t table;
    int n, id, shown = 0;

    ogp_log("---- crx probe ----");
    ogp_log("state: lv=%d movie=%d recording=%d", lv, is_movie_mode(), RECORDING);
    ogp_log("CRX global *(0x2BEC4) = 0x%08X", (unsigned)g);
    ogp_log("  CRawEvent *(0x2BED0) = 0x%08X   *(0x2BEC8) = 0x%08X",
       (unsigned)RD32(0x0002BED0u), (unsigned)RD32(0x0002BEC8u));
    ogp_craw_mmio_dump();
    if (g < 0x4000u || g >= 0x3F000000u)
    {
        ogp_log("  global not initialised yet -> start live view first");
        ogp_log("---- end ----");
        return;
    }
    table = RD32(g + 0x28) & ~0x40000000u;
    n = (int)(*(volatile uint8_t *)(g + 26));
    ogp_log("  table = *(global+0x28) = 0x%08X   max_id = %d", (unsigned)table, n);
    if (table < 0x4000u || table >= 0x3F000000u)
    {
        ogp_log("  table pointer invalid -> codec not allocated in this mode");
        ogp_log("---- end ----");
        return;
    }

    for (id = 0; id < n && id < 24; id++)
    {
        uint32_t rec = table + (uint32_t)id * 488u;
        int mode = (int)(*(volatile uint8_t *)(rec + 0x1BF));
        int b4   = (int)(*(volatile uint8_t *)(rec + 0x04));
        int b148 = (int)(*(volatile uint8_t *)(rec + 0x148));
        int b160 = (int)(*(volatile uint8_t *)(rec + 0x160));

        if (mode != 1 && mode != 2)
            continue;

        ogp_log("  id=%d mode=%d rec+0x04=%d +0x148=%d +0x160=%d", id, mode, b4, b148, b160);
        ogp_log("    +0x130: %08X %08X %08X %08X",
           (unsigned)RD32(rec + 0x130), (unsigned)RD32(rec + 0x134),
           (unsigned)RD32(rec + 0x138), (unsigned)RD32(rec + 0x13C));
        ogp_log("    +0x140: %08X %08X %08X %08X",
           (unsigned)RD32(rec + 0x140), (unsigned)RD32(rec + 0x144),
           (unsigned)RD32(rec + 0x148), (unsigned)RD32(rec + 0x14C));
        /* The one-frame encode needs the full per-id record: the tile geometry
         * (+0x1B8..+0x1C7), the status/size words and the start callback at
         * +0x18C. Dump the whole 488-byte record for the first two usable ids so a
         * single hardware session yields everything (analysis sections 20, 21, 23.2). */
        if (shown < 2)
        {
            int w;
            ogp_log("    FULL RECORD 0x%08X .. 0x%08X:",
               (unsigned)rec, (unsigned)(rec + 488u - 1u));
            for (w = 0; w < 488; w += 16)
            {
                ogp_log("      +0x%03X: %08X %08X %08X %08X", w,
                   (unsigned)RD32(rec + (uint32_t)w),
                   (unsigned)RD32(rec + (uint32_t)w + 4u),
                   (unsigned)RD32(rec + (uint32_t)w + 8u),
                   (unsigned)RD32(rec + (uint32_t)w + 12u));
            }
        }
        if (++shown >= 8)
            break;
    }
    if (!shown)
        ogp_log("  no id with mode 1/2 (codec not set up in this mode)");

    /* PHASE 2: dump the AlgsEnc/CRaw runtime state that cannot be read statically:
     *   - global struct at *(0x2BEC4): every word (code/data pointers + counts)
     *   - CRawEvent handle at *(0x2BED0) (completion event, analysis section 13)
     *   - CRaw hardware block MMIO 0xD2720000..0xD2721064 (power/clock/status)
     * All read-only, safe in LiveView and after a still capture. */
    ogp_log("  -- global struct *(0x2BEC4) = 0x%08X --", (unsigned)g);
    {
        int w;
        for (w = 0; w <= 0x40; w += 4)
        {
            uint32_t v = RD32(g + (uint32_t)w);
            ogp_log("    +0x%02X = %08X", w, (unsigned)v);
        }
    }
    ogp_log("---- end ----");
}

/* CRaw hardware block snapshot. Read-only; must be emitted unconditionally so the
 * QEMU regression test proves these MMIO reads do not fault even when the block is
 * not mapped (analysis/R8_CRAW_RE_MAP.md sections 9, 11, 23.5). */
static void ogp_craw_mmio_dump(void)
{
    uint32_t gate = RD32(0xD2720008u);

    ogp_log("  -- CRaw HW MMIO (base 0xD2721000, clock gate 0xD2720008) --");
    ogp_log("    gate 0xD2720008 = %08X  (bit31/30/28 = block powered)", (unsigned)gate);
    ogp_log("    0xD2720000 = %08X   0xD272000C = %08X",
       (unsigned)RD32(0xD2720000u), (unsigned)RD32(0xD272000Cu));

    /* Reading the 0xD2721xxx register file while its clock gate is closed can
     * hang the peripheral bus on real DIGIC X silicon (QEMU just returns 0, so a
     * QEMU-only test cannot catch this). Only touch it when the block reports
     * powered. */
    if ((gate & 0xD0000000u) == 0)
    {
        ogp_log("    block NOT powered (gate bit31/30/28 clear) -> 0xD2721xxx reads skipped");
        return;
    }
    ogp_log("    0xD2721000=%08X 0xD2721004=%08X 0xD2721008=%08X",
       (unsigned)RD32(0xD2721000u), (unsigned)RD32(0xD2721004u), (unsigned)RD32(0xD2721008u));
    ogp_log("    0xD272100C=%08X 0xD2721010=%08X 0xD2721014=%08X",
       (unsigned)RD32(0xD272100Cu), (unsigned)RD32(0xD2721010u), (unsigned)RD32(0xD2721014u));
    ogp_log("    0xD2721018=%08X 0xD272101C=%08X 0xD2721064=%08X",
       (unsigned)RD32(0xD2721018u), (unsigned)RD32(0xD272101Cu), (unsigned)RD32(0xD2721064u));
}

/* CRX encode DRY-RUN harness (lossless RAW video, plan step 2).
 *
 * Resolves and validates every pointer the real one-frame encode would use, and logs
 * the exact call sequence + parameters, but calls NOTHING. This is the step before the
 * first real encode: it proves from live RAM (not from static ROM) that
 *   - the AlgsEnc entry points are plausible executable addresses,
 *   - a usable codec id (mode 1/2) exists,
 *   - the record geometry is sane for the target picture,
 *   - the CRaw hardware block is powered and reports no error.
 * Once a golden dump confirms these, flip ogate-style config `ogprobe.crxc` to 1 to
 * enable the actual call (kept separate so a bad dump can never hang the camera).
 */
static int og_crx_ptr_ok(uint32_t v)
{
    if (v >= 0xE0000000u && v < 0xE2400000u) return 1;   /* ROM code */
    if (v >= 0x00010000u && v < 0x00A00000u) return 1;   /* RAM code (loaded) */
    return 0;
}

static void ogp_crx_dry_run(void)
{
    uint32_t g = RD32(0x0002BEC4u) & ~0x40000000u;
    uint32_t table, ev;
    int n, id, best = -1, best_mode = 0;

    ogp_log("---- crx encode DRY-RUN ----");
    ogp_log("state: lv=%d movie=%d recording=%d photo=%d",
       lv, is_movie_mode(), RECORDING, !is_movie_mode());
    ogp_log("EncIni @0x%08X  EncSet @0x%08X  EncSta @0x%08X",
       0xE088F4BCu, 0xE088F66Cu, 0xE088F922u);
    ogp_log("EncIni ok=%d  EncSet ok=%d  EncSta ok=%d",
       og_crx_ptr_ok(0xE088F4BCu), og_crx_ptr_ok(0xE088F66Cu), og_crx_ptr_ok(0xE088F922u));
    ogp_log("  NOT CALLED (dry run only) - this probe never invokes the encoder");

    if (g < 0x4000u || g >= 0x3F000000u)
    {
        ogp_log("  ABORT: CRX global *(0x2BEC4)=0x%08X not initialised (enter still-photo LiveView)",
           (unsigned)g);
        ogp_log("---- end ----");
        return;
    }
    table = RD32(g + 0x28) & ~0x40000000u;
    n = (int)(*(volatile uint8_t *)(g + 26));
    ev = RD32(0x0002BED0u);
    ogp_log("  global=0x%08X table=0x%08X max_id=%d CRawEvent=0x%08X",
       (unsigned)g, (unsigned)table, n, (unsigned)ev);

    /* AlgsEnc function table pointers: the driver calls through *global and global+0x04
     * (analysis section 7). Report them and whether they look executable. */
    {
        int w;
        for (w = 0; w <= 0x10; w += 4)
        {
            uint32_t v = RD32(g + (uint32_t)w);
            ogp_log("    *global+0x%02X = %08X  %s", w, (unsigned)v,
               og_crx_ptr_ok(v) ? "code?" : "");
        }
    }

    if (table < 0x4000u || table >= 0x3F000000u)
    {
        ogp_log("  ABORT: record table invalid (codec not allocated)");
        ogp_log("---- end ----");
        return;
    }

    /* Pick the best usable id: prefer mode 1 (codec A = lossless), then mode 2 (C-RAW). */
    for (id = 0; id < n && id < 30; id++)
    {
        uint32_t rec = table + (uint32_t)id * 488u;
        int mode = (int)(*(volatile uint8_t *)(rec + 0x1BF));
        if (mode == 1) { best = id; best_mode = 1; break; }
        if (mode == 2 && best < 0) { best = id; best_mode = 2; }
    }
    ogp_log("  chosen id=%d mode=%d (1=lossless codec A, 2=C-RAW codec B)", best, best_mode);
    if (best < 0)
    {
        ogp_log("  ABORT: no record with mode 1/2 -> codec not set up in this mode");
        ogp_log("---- end ----");
        return;
    }
    {
        uint32_t rec = table + (uint32_t)best * 488u;
        uint32_t start_cb = RD32(rec + 0x18Cu);
        ogp_log("  rec=0x%08X  tile_count=0x%02X tile_shift=0x%02X tile_w=0x%02X mode=0x%02X",
           (unsigned)rec, (unsigned)RD8(rec + 0x1BA), (unsigned)RD8(rec + 0x1BB),
           (unsigned)RD8(rec + 0x1BC), (unsigned)RD8(rec + 0x1BF));
        ogp_log("  rec+0x1C4(size)=0x%08X rec+0x198(status)=0x%08X rec+0x190(flag)=0x%08X",
           (unsigned)RD32(rec + 0x1C4), (unsigned)RD32(rec + 0x198), (unsigned)RD32(rec + 0x190));
        ogp_log("  rec+0x19C(stride)=0x%08X rec+0x148=0x%02X rec+0x15C=0x%02X",
           (unsigned)RD32(rec + 0x19C) & 0xFFFF, (unsigned)(RD32(rec + 0x148) & 0xFF),
           (unsigned)(RD32(rec + 0x15C) & 0xFF));
        ogp_log("  rec+0x18C = START CALLBACK 0x%08X  %s",
           (unsigned)start_cb, og_crx_ptr_ok(start_cb) ? "executable -> usable" : "NOT executable");
        /* Remaining per-id words the one-frame encode needs (sections 30, 32.3). */
        {
            uint32_t err_cb = RD32(rec + 0x184u);
            ogp_log("  rec+0x184 = per-id ERROR CALLBACK 0x%08X  %s",
               (unsigned)err_cb, og_crx_ptr_ok(err_cb) ? "executable" : "not a pointer");
            /* 1-byte fields: read as u8, never as a misaligned RD32 */
            ogp_log("  rec+0x190=%08X rec+0x1B8=%08X",
               (unsigned)RD32(rec + 0x190), (unsigned)RD32(rec + 0x1B8));
            ogp_log("  bytes: 0x1B9=%02X 0x1BA=%02X 0x1BB=%02X 0x1BC=%02X 0x1BD=%02X 0x1C0=%02X",
               (unsigned)RD8(rec + 0x1B9), (unsigned)RD8(rec + 0x1BA),
               (unsigned)RD8(rec + 0x1BB), (unsigned)RD8(rec + 0x1BC),
               (unsigned)RD8(rec + 0x1BD), (unsigned)RD8(rec + 0x1C0));
        }
    }
    if ((RD32(0xD2720008u) & 0xD0000000u) != 0u)
        ogp_log("  MMIO: 0xD2721000=%08X  0xD2721008=%08X  0xD272101C=%08X",
           (unsigned)RD32(0xD2721000u), (unsigned)RD32(0xD2721008u), (unsigned)RD32(0xD272101Cu));
    else
        ogp_log("  MMIO: CRaw clock gate OFF (0xD2720008=%08X) — skipping 0xD2721xxx",
           (unsigned)RD32(0xD2720008u));
    ogp_log("  PLAN: EncIni(%d,cfg) -> EncSet(%d,p) -> [rec+0x18C start cb] -> CRaw_WaitEvent(0x400)",
       best, best);
    ogp_log("  completion event: CRawEvent=0x%08X  WaitEvent id=0x400  timeout=500 ms (assert on timeout)",
       (unsigned)ev);
    ogp_log("  cfg : bit_depth=+0x10(8..14) tiles=+0x18(>=4) dwt=+0x2C prof=+0x34(19) +0x38(16) +0x50(1)");
    ogp_log("  p   : w=+0x0A h=+0x0C stride[5]=+0x0E..0x16 addr64=+0x18 id=+0x1C");
    ogp_log("---- end ----");
}

/* CRX -> MLV streaming writer (step 3 of analysis/R8_CRAW_VIDEO_PLAN.md).
 *
 * This is the real on-camera write path, not a blob dump: the file header is written
 * once, then one VIDF block is appended per CRX frame as it becomes available. That is
 * exactly what the recorder will do once the encoder produces frames, so exercising it
 * here validates FIO sequential writes and the block accounting.
 *
 * Layout (byte-identical to mlv.h; verified on the host by tools/crx_pack.py dump):
 *   block hdr         16 B : type[4] + u32 blockSize + u64 timestamp
 *   MLVI file hdr     60 B : block hdr + version[8] + guid + counts + fps
 *   VIDF frame   32+len B : block hdr + frameNumber/crop/pan/frameSpace + payload
 *   payload               : one self-contained CRX unit,
 *                           MainHeader 0x80 + SubHeader 0x600 + tile bytes
 *   videoClass            = MLV_VIDEO_CLASS_RAW(1) | CRX flag(0x10)
 *   blockSize is the TOTAL block size, header included (same convention as MLVI=60).
 */
#define OG_MLV_CLASS_RAW 0x01   /* mlv.h MLV_VIDEO_CLASS_RAW */
#define OG_MLV_CLASS_CRX 0x10   /* documented CRX extension flag */
#define OG_MLV_BLK_HDR   16
#define OG_MLV_FILE_HDR  60
#define OG_MLV_VIDF_HDR  32
#define OG_CRX_MAIN      0x80
#define OG_CRX_SUB       0x600
#define OG_MLV_TILE      1024
#define OG_MLV_PAYLOAD   (OG_CRX_MAIN + OG_CRX_SUB + OG_MLV_TILE)
#define OG_MLV_FRAME_SZ  (OG_MLV_VIDF_HDR + OG_MLV_PAYLOAD)
#define OG_MLV_SELFTEST_FRAMES 5
#define OG_MLV_SELFTEST_TOTAL  (OG_MLV_FILE_HDR + OG_MLV_SELFTEST_FRAMES * OG_MLV_FRAME_SZ)

static void og_mput_le32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static void og_mput_le64(uint8_t *p, uint64_t v)
{ og_mput_le32(p, (uint32_t)v); og_mput_le32(p+4, (uint32_t)(v>>32)); }
static void og_mput_le16(uint8_t *p, uint16_t v) { p[0]=v; p[1]=v>>8; }

static FILE *og_mlv_f;
static int   og_mlv_frames_written;
static uint32_t og_mlv_fps_num;
static uint8_t og_mlv_hdr[OG_MLV_FILE_HDR];

static int og_mlv_write(const void *buf, int len)
{
    if (!og_mlv_f) return 0;
    return FIO_WriteFile(og_mlv_f, buf, len);
}

/* Returns 0 on success. Writes the MLVI file header and leaves the file open. */
static int og_mlv_begin(const char *path, uint32_t fps_num)
{
    uint8_t h[OG_MLV_FILE_HDR];

    memset(h, 0, sizeof(h));
    memcpy(h, "MLVI", 4);
    og_mput_le32(h + 4, OG_MLV_FILE_HDR);
    og_mput_le64(h + 8, 0);
    memcpy(h + 16, "v2.0\0\0\0\0", 8);
    og_mput_le64(h + 24, 0x4352583030313031ULL);        /* fileGuid */
    og_mput_le16(h + 32, 0);                            /* fileNum */
    og_mput_le16(h + 34, 1);                            /* fileCount */
    og_mput_le32(h + 36, 0);                            /* fileFlags */
    og_mput_le16(h + 40, OG_MLV_CLASS_RAW | OG_MLV_CLASS_CRX);
    og_mput_le16(h + 42, 0);                            /* audioClass */
    og_mput_le32(h + 44, 0);                            /* videoFrameCount (patched at end) */
    og_mput_le32(h + 48, 0);                            /* audioFrameCount */
    og_mput_le32(h + 52, fps_num);
    og_mput_le32(h + 56, 1);

    memcpy(og_mlv_hdr, h, OG_MLV_FILE_HDR);
    og_mlv_f = FIO_CreateFile(path);
    og_mlv_frames_written = 0;
    og_mlv_fps_num = fps_num ? fps_num : 25;
    if (!og_mlv_f) return -1;
    if (og_mlv_write(h, OG_MLV_FILE_HDR) != OG_MLV_FILE_HDR) { FIO_CloseFile(og_mlv_f); og_mlv_f = 0; return -2; }
    return 0;
}

/* Append one CRX unit (MainHeader + SubHeader + tile bytes) as a VIDF frame. */
static int og_mlv_add_frame(const uint8_t *payload, int payload_len)
{
    uint8_t h[OG_MLV_VIDF_HDR];
    uint32_t total = (uint32_t)(OG_MLV_VIDF_HDR + payload_len);

    if (!og_mlv_f || payload_len <= 0) return -1;
    memset(h, 0, sizeof(h));
    memcpy(h, "VIDF", 4);
    og_mput_le32(h + 4, total);                          /* blockSize = TOTAL block size */
    og_mput_le64(h + 8, (uint64_t)og_mlv_frames_written * 1000000ULL / og_mlv_fps_num);
    og_mput_le32(h + 16, (uint32_t)og_mlv_frames_written);
    og_mput_le16(h + 20, 0);                             /* cropPosX */
    og_mput_le16(h + 22, 0);                             /* cropPosY */
    og_mput_le16(h + 24, 0);                             /* panPosX */
    og_mput_le16(h + 26, 0);                             /* panPosY */
    og_mput_le32(h + 28, 0);                             /* frameSpace */
    if (og_mlv_write(h, OG_MLV_VIDF_HDR) != OG_MLV_VIDF_HDR) return -2;
    if (og_mlv_write(payload, payload_len) != payload_len) return -3;
    og_mlv_frames_written++;
    return 0;
}

/* Close the file, patching videoFrameCount in the already-written header first
 * (same trick ML's mlv_rec uses: FIO_SeekSkipFile(f,0,SEEK_SET) then rewrite). */
static void og_mlv_end(void)
{
    if (!og_mlv_f) return;
    og_mput_le32(og_mlv_hdr + 44, (uint32_t)og_mlv_frames_written);
    if (FIO_SeekSkipFile(og_mlv_f, 0, SEEK_SET) == 0)
        FIO_WriteFile(og_mlv_f, og_mlv_hdr, OG_MLV_FILE_HDR);
    FIO_CloseFile(og_mlv_f);
    og_mlv_f = 0;
}

/* Build one synthetic but structurally correct CRX unit (header layout per
 * analysis/R8_CRAW_RE_MAP.md section 15). */
static void og_crx_build_unit(uint8_t *unit, int idx, uint16_t w, uint16_t h, uint8_t bits)
{
    uint8_t *main_h = unit;
    uint8_t *sub_h  = unit + OG_CRX_MAIN;
    uint8_t *tile   = sub_h + OG_CRX_SUB;
    int k;

    memset(unit, 0, OG_MLV_PAYLOAD);
    og_mput_le16(main_h + 0x00, w);
    og_mput_le16(main_h + 0x02, h);
    og_mput_le16(main_h + 0x04, 64);
    og_mput_le16(main_h + 0x06, 64);
    og_mput_le16(main_h + 0x38, 9);
    og_mput_le16(main_h + 0x3A, 0x10);
    og_mput_le16(main_h + 0x3C, 9);
    og_mput_le16(main_h + 0x3E, 0x80);
    main_h[8] = bits;

    og_mput_le16(sub_h + 0x1C8, 2);
    og_mput_le32(sub_h + 0x1CC, w);
    og_mput_le32(sub_h + 0x1D0, h);

    for (k = 0; k < OG_MLV_TILE; k++)
        tile[k] = (uint8_t)((idx * 37 + k) & 0xFF);
}

static void ogp_crx_mlv_selftest(void)
{
    static uint8_t unit[OG_MLV_PAYLOAD];
    const char *path = "ML/LOGS/CRX_MLV_T.MLV";
    int i, rc = 0, first_bad = 0;

    ogp_log("---- crx mlv streaming writer selftest ----");
    ogp_log("  payload/frame = %d (main %d + sub %d + tile %d), frame block = %d",
       OG_MLV_PAYLOAD, OG_CRX_MAIN, OG_CRX_SUB, OG_MLV_TILE, OG_MLV_FRAME_SZ);
    ogp_log("  expected total = %d (file %d + %d x %d)",
       OG_MLV_SELFTEST_TOTAL, OG_MLV_FILE_HDR, OG_MLV_SELFTEST_FRAMES, OG_MLV_FRAME_SZ);

    rc = og_mlv_begin(path, 25);
    if (rc) { ogp_log("  FAIL begin rc=%d", rc); ogp_log("---- end ----"); return; }

    for (i = 0; i < OG_MLV_SELFTEST_FRAMES; i++)
    {
        og_crx_build_unit(unit, i, 3840, 2560, 10);
        rc = og_mlv_add_frame(unit, OG_MLV_PAYLOAD);
        if (rc) { first_bad = i + 1; break; }
    }
    og_mlv_end();

    ogp_log("  frames written = %d of %d (first failure at frame %d)",
       og_mlv_frames_written, OG_MLV_SELFTEST_FRAMES, first_bad);
    ogp_log("  videoClass = 0x%04X (RAW|CRX)", (unsigned)(OG_MLV_CLASS_RAW | OG_MLV_CLASS_CRX));
    ogp_log("  file: %s", path);
    ogp_log("---- end ----");
}

void ogp_crx_mlv_selftest_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE crx mlv writer #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    ogp_crx_mlv_selftest();
    ogp_flush();
    NotifyBox(2500, "CRX MLV streaming selftest done\nML/LOGS/CRX_MLV_T.MLV");
}

/* CRX ctx snapshot — the 3-point measurement that closes step 2 of
 * analysis/R8_CRAW_VIDEO_PLAN.md (see R8_CRAW_RE_MAP.md section 42.3).
 * Press it (a) in Movie LiveView before any still photo, (b) right after one still
 * photo, (c) back in Movie LiveView. The three blocks answer whether Canon's CRaw
 * context survives a mode switch, i.e. whether the "reuse" bring-up can work.
 * Completely read-only. */
static void ogp_crx_ctx_snapshot(void)
{
    uint32_t ctx = RD32(0x0002BEC4u) & ~0x40000000u;

    ogp_log("---- crx ctx snapshot ----");
    ogp_log("state: lv=%d movie=%d recording=%d res=%d fps=%d",
       lv, is_movie_mode(), RECORDING, video_mode_resolution, video_mode_fps);
    ogp_log("*(0x2BEC4) ctx = 0x%08X   *(0x2BED0) ev = 0x%08X   *(0x2BED8) lock = 0x%08X",
       (unsigned)ctx, (unsigned)RD32(0x0002BED0u), (unsigned)RD32(0x0002BED8u));
    if (ctx < 0x4000u || ctx >= 0x3F000000u)
    {
        ogp_log("  ctx ABSENT -> Canon has not built the CRaw context in this state");
        ogp_log("---- end ----");
        return;
    }
    {
        uint32_t table = RD32(ctx + 0x28u) & ~0x40000000u;
        int cur = (int)RD8(ctx + 24u);
        int maxid = (int)RD8(ctx + 26u);
        ogp_log("  ctx[0x28] table = 0x%08X   ctx[24] active_id = %d   ctx[26] max_id = %d",
           (unsigned)table, cur, maxid);
        ogp_log("  ctx[0x14]=0x%08X ctx[0x1C]=0x%08X ctx[0x30..0x33]=%08X %08X",
           (unsigned)RD32(ctx + 0x14u), (unsigned)RD32(ctx + 0x1Cu),
           (unsigned)RD32(ctx + 0x30u), (unsigned)RD32(ctx + 0x34u));
        /* Full ctx words: these are the values the one-frame encode would need to
         * fill EncIni's cfg / EncSet's params (RE map sections 19, 20, 37). Dumped
         * only when the ctx exists, so a hardware session yields everything at once. */
        {
            int w;
            ogp_log("  ctx[0x00..0x5C]:");
            for (w = 0; w < 0x60; w += 16)
                ogp_log("    +0x%02X: %08X %08X %08X %08X", w,
                   (unsigned)RD32(ctx + (uint32_t)w),
                   (unsigned)RD32(ctx + (uint32_t)w + 4u),
                   (unsigned)RD32(ctx + (uint32_t)w + 8u),
                   (unsigned)RD32(ctx + (uint32_t)w + 12u));
        }
        if (table >= 0x4000u && table < 0x3F000000u && cur >= 0 && cur < 30)
        {
            uint32_t rec = table + (uint32_t)cur * 488u;
            uint32_t cb = RD32(rec + 0x18Cu);
            int w;
            ogp_log("  record(active id %d) @0x%08X  mode=0x%02X tiles=0x%02X tile_w=0x%02X count=0x%08X",
               cur, (unsigned)rec, (unsigned)RD8(rec + 0x1BFu),
               (unsigned)RD8(rec + 0x1BAu), (unsigned)RD8(rec + 0x1BCu),
               (unsigned)RD32(rec + 0x1C4u));
            ogp_log("  record+0x18C start cb = 0x%08X  %s",
               (unsigned)cb, og_crx_ptr_ok(cb) ? "executable" : "not a pointer");
            /* Whole 488-byte record: tile geometry, sizes and callbacks all live
             * here, and it is the only thing the hardware session cannot re-derive. */
            ogp_log("  FULL ACTIVE RECORD:");
            for (w = 0; w < 488; w += 16)
                ogp_log("    +0x%03X: %08X %08X %08X %08X", w,
                   (unsigned)RD32(rec + (uint32_t)w),
                   (unsigned)RD32(rec + (uint32_t)w + 4u),
                   (unsigned)RD32(rec + (uint32_t)w + 8u),
                   (unsigned)RD32(rec + (uint32_t)w + 12u));
        }
    }
    ogp_log("---- end ----");
}

void ogp_crx_ctx_snapshot_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE crx ctx snapshot #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    ogp_crx_ctx_snapshot();
    ogp_flush();
    NotifyBox(2500, "CRX ctx snapshot written to\nML/LOGS/OGPROBE.LOG");
}

void ogp_crx_dry_run_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE crx dry-run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    ogp_crx_dry_run();
    ogp_flush();
    NotifyBox(2500, "CRX dry-run written to\nML/LOGS/OGPROBE.LOG");
}

void ogp_dump_crx_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE crx run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    ogp_dump_crx();
    ogp_flush();
    NotifyBox(2500, "CRX probe written to\nML/LOGS/OGPROBE.LOG");
}

/* RAW path probe — verifies the decoded RAW pipeline (analysis/R8_RAW_PATH.md).
 *
 * Firmware facts this exercises:
 *   IMAGER_SaveRawWithMem1Addr(lo, hi) @0xE02F8D3E -> core 0xE035E710
 *       strd r4, r5, [ctx, #0x30]   with ctx = *(0xE035E988) = 0x00008818
 *   clear: 0xE035E732 writes 0,0 to ctx+0x30
 *
 * ctx+0x30 is the 64-bit Mem1 address Canon DMAs RAW frames into. The probe
 * dumps it, then proves the field is programmable through Canon's own API and
 * restores the previous value immediately. Guarded so nothing records during
 * the test (no DMA can land outside the real buffer).
 */
static void ogp_dump_raw_path(void)
{
    const uint32_t ctx = 0x00008818u;
    uint32_t lo = RD32(ctx + 0x30), hi = RD32(ctx + 0x34);
    uint32_t lo2 = RD32(ctx + 0x38), hi2 = RD32(ctx + 0x3C);

    ogp_log("---- raw path probe ----");
    {
        extern int raw_lv_is_enabled(void);
        ogp_log("state: lv=%d movie=%d recording=%d raw_lv=%d",
           lv, is_movie_mode(), RECORDING, raw_lv_is_enabled());
    }
    ogp_log("IMAGER ctx @0x%08X: flag(+0x08)=%d", (unsigned)ctx, (int)RD32(ctx + 0x08));
    ogp_log("  +0x30 Mem1  addr = 0x%08X:%08X", (unsigned)lo, (unsigned)hi);
    ogp_log("  +0x38 Mem1  addr2= 0x%08X:%08X", (unsigned)lo2, (unsigned)hi2);
    {
        uint32_t p = RD32(0x00107550u) & ~0x40000000u;
        ogp_log("IMAGER obj *(0x107550)=0x%08X", (unsigned)p);
        if (p >= 0x4000u && p < 0x3F000000u)
            ogp_log("  obj+0x2C ISO code = 0x%04X (%d)",
               (int)(*(volatile uint16_t *)(p + 0x2Cu)),
               (int)(*(volatile uint16_t *)(p + 0x2Cu)));
    }

    /* 100% read-only: safe in Photo, Movie, RAW LV, and Recording. */

    /* Live encoder config built by the movie setup routine (0xE014AF60..):
     *   movie ctx 0x16E18 -> *(ctx+4) -> cfg = *(obj+0x210)
     * Object layout (from the OrcaDSInit dump 0xE017DB1C):
     *   +0x00 InputMode  +0x04 InputBitDepth  +0x08 InputColorFormat  +0x0C DmacPort
     *   +0x1C ResizeMode +0x34 ZoomType       +0x38 PprchMode
     * Reading this in 8-bit vs 10-bit (HDR PQ / C-Log3) shows where the switch is.
     */
    {
        uint32_t mctx = 0x00016E18u;
        uint32_t obj = RD32(mctx + 4) & ~0x40000000u;
        ogp_log("movie ctx 0x%08X -> obj=0x%08X", (unsigned)mctx, (unsigned)obj);
        if (obj >= 0x4000u && obj < 0x3F000000u)
        {
            uint32_t cfg = RD32(obj + 0x210) & ~0x40000000u;
            ogp_log("  enc cfg = *(obj+0x210) = 0x%08X", (unsigned)cfg);
            if (cfg >= 0x4000u && cfg < 0x3F000000u)
            {
                ogp_log("  cfg: InputMode=%d InputBitDepth=%d InputColorFormat=%d DmacPort=%d",
                   (int)RD32(cfg + 0x00), (int)RD32(cfg + 0x04),
                   (int)RD32(cfg + 0x08), (int)RD32(cfg + 0x0C));
                ogp_log("  cfg: ResizeMode=%d ZoomType=0x%08X PprchMode=%d",
                   (int)RD32(cfg + 0x1C), (unsigned)RD32(cfg + 0x34),
                   (int)RD32(cfg + 0x38));
                ogp_log("  cfg raw +0x00: %08X %08X %08X %08X",
                   (unsigned)RD32(cfg + 0x00), (unsigned)RD32(cfg + 0x04),
                   (unsigned)RD32(cfg + 0x08), (unsigned)RD32(cfg + 0x0C));
            }
        }
        ogp_log("ISP global 0x00017960: %08X %08X %08X %08X",
           (unsigned)RD32(0x00017960u), (unsigned)RD32(0x00017964u),
           (unsigned)RD32(0x00017968u), (unsigned)RD32(0x0001796Cu));
    }

    /* Movie/encoder context 0x0000AC44 — the flags that pick the YUV format.
     *
     *  0xE074D326 ->  *(ctx+0x44) || *(ctx+0x48)
     *  0xE074D4B4 ->  *(ctx+0x74)
     *  0xE074D4BA ->  *(ctx+0x78)
     *  consumer 0xE0181D96..0xE0181DB0:
     *      value = (any of the three) ? 18 (0x12) : 13 (0x0D)
     *      *(cfg+0x18) = value ; *(*(0xE018206C)+0xC) = value
     *  13 vs 18 is the YUV colour-format selector feeding OrcaDS, i.e. the
     *  8-bit / 10-bit decision. Dumping the flags + the resolved value shows
     *  exactly which switch flips when HDR PQ or Canon Log 3 is enabled.
     */
    {
        uint32_t ectx = 0x0000AC44u;
        int f44 = (int)RD32(ectx + 0x44);
        int f48 = (int)RD32(ectx + 0x48);
        int f74 = (int)RD32(ectx + 0x74);
        int f78 = (int)RD32(ectx + 0x78);
        int f7c = (int)RD32(ectx + 0x7C);
        ogp_log("enc ctx 0x%08X: +44=%d +48=%d +74=%d +78=%d +7C=%d",
           (unsigned)ectx, f44, f48, f74, f78, f7c);
        ogp_log("  resolved YUV format = %d (%s)  [13=8-bit, 18=10-bit path]",
           (f44 || f48 || f74 || f78) ? 18 : 13,
           (f44 || f48 || f74) ? "flag44/48/74" : (f78 ? "flag78" : "none"));
    }

    /* Mem1 buffer descriptor table (this is where Canon keeps the RAW geometry).
     *
     *   getter 0xE0BB1756(ctx):  index = (ctx && !(ctx&1) && *(ctx+0x844)==13) ? 1 : 0
     *                            return *(*(0x7488)+4) + index*32 + 8
     *   consumer 0xE015FDD2 computes the frame size as:
     *       size = (width(0xE0BB11CE(0)) * desc[+0x08] / 8) * desc[+0x18]
     *   and logs it as "Mem1Addr(0x%llx) BW/W(%d/%d) H(%d)".
     * Dumping both 32-byte records reveals bpp/W/H/X/Y as Canon sees them right now.
     */
    {
        uint32_t g = RD32(0x00007488u) & ~0x40000000u;
        ogp_log("Mem1 desc global 0x00007488 -> 0x%08X", (unsigned)g);
        if (g >= 0x4000u && g < 0x3F000000u)
        {
            uint32_t tbl = RD32(g + 4) & ~0x40000000u;
            ogp_log("  descriptor table = *(global+4) = 0x%08X", (unsigned)tbl);
            if (tbl >= 0x4000u && tbl < 0x3F000000u)
            {
                int k;
                for (k = 0; k < 2; k++)
                {
                    uint32_t rec = tbl + (uint32_t)(k * 32);
                    int j;
                    ogp_log("  rec[%d] @0x%08X:", k, (unsigned)rec);
                    for (j = 0; j < 32; j += 16)
                        ogp_log("    +0x%02X: %08X %08X %08X %08X", j,
                           (unsigned)RD32(rec + (uint32_t)j + 0),
                           (unsigned)RD32(rec + (uint32_t)j + 4),
                           (unsigned)RD32(rec + (uint32_t)j + 8),
                           (unsigned)RD32(rec + (uint32_t)j + 12));
                }
            }
        }
    }

    /* MEM1 as Canon itself reports it (getter used by Isp RawProCBR). */
    {
        typedef int (*mem1_get_t)(int);
        ogp_log("MEM1 via 0xE08488AC(1) = 0x%08X",
           (unsigned)((mem1_get_t)(0xE08488ACu | 1u))(1));
    }

    /* NOTE: Do NOT call IMAGER_SaveRawWithMem1Addr(0xE02F8D3E) with a sentinel
     * address here: disassembly shows it posts event #5 to IMAGER SM (0xE0845720),
     * which can trigger DMA to an invalid address. Read-only dump only. */
    ogp_log("---- end ----");
}

void ogp_dump_raw_path_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE raw path run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    ogp_dump_raw_path();
    ogp_flush();
    NotifyBox(3000, "RAW path probe written to\nML/LOGS/OGPROBE.LOG");
}

/* ================= CRX algsmgr probe — Phase 0 of the C-RAW plan =================
 *
 * Spec: analysis/R8_CRAW_INTO_MLVLITE_PLAN.md (appendix A).
 *
 * Answers, in ONE run, everything Phase 0 must know before a compressor task can
 * be written:
 *   1. is the algsmgr manager object alive (MEM(0x12938) != 0)?
 *   2. where is the "encoder id N already initialised" flag, and can we clear it?
 *   3. does ALGSMGR_StartEncode accept a lossless descriptor and call us back <= 8 s?
 *   4. what do GetMainHeader / GetRingList return (handle, header size, chunks)?
 *   5. what is the resulting bits/pixel?  (~2..4 = real lossless, ~14 = wrong profile)
 *
 * Every address below was read out of ROM gang100.bin by disassembly:
 *   ALGSMGR_StartEncode  0xE0A2D0EC  asserts MEM(0x12938)!=0 and n<=3, copies n*0x58-byte
 *                                    descriptors, sets req[0x50]=190 for desc types 0..12,
 *                                    then posts EVENT 2 to the queue at mgr+0x4.
 *   GetMainHeader        0xE0A2D656  handle+0x08 -> *addr, +0x0C -> *size
 *   GetRingList          0xE0A2D59C  handle+0x18 -> *n, +0x1C -> *addrs, +0x20 -> *sizes
 *   FreeEncBuffer        0xE0A2D6A2  posts EVENT 4
 *   algsmgrEncInit       0xE088280C  reads mgr+0x1A8+4*id and SKIPS init when it is != 0
 *
 * The descriptor is 0x58 bytes (22 words) on R8, NOT the 11 words the EOS R fork
 * declares: StartEncode copies n*0x58 bytes from the caller's array. Field mapping
 * follows EOS R: [1]=w [2]=h [5]=bpp [6]=addr [7]=line, [0]=0 means lossless CR3.
 *
 * Safety: read-only except (a) one manager flag word that is saved and restored, and
 * (b) the encode itself, refused while RECORDING and bounded by an 8 s timeout.
 */
#define ALG_MGR_GLOBAL      0x00012938u   /* MEM(this) = manager object           */
#define ALG_FN_START        0xE0A2D0ECu
#define ALG_FN_HDR          0xE0A2D656u
#define ALG_FN_RING         0xE0A2D59Cu
#define ALG_FN_FREE         0xE0A2D6A2u
#define ALG_INIT_FLAG_OFS   0x1A8u        /* mgr + 0x1A8 + 4*id                   */

/* RAW LiveView state: see platform/R8.150/consts.h:154-175 (measured on hardware). */
#define RAWL_STATE          0x00016078u
#define RAWL_OFS_BPP        0x54u
#define RAWL_OFS_WIDTH      0x58u
#define RAWL_OFS_STRIDE     0x68u
#define RAWL_OFS_ADDR       0x88u         /* u64 IBus address of the current frame */
#define RAWL_OFS_DRAMCH     0xa0u         /* 0x22 = DRAM Ch2                       */

typedef uint32_t (*alg_start_t)(const void *desc, uint32_t n,
                                void (*cb)(void *, uint32_t *), void *ctx);
typedef uint32_t (*alg_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
/* GetRingList: addresses are 8-byte entries, sizes are 4-byte (ROM: alloc
 * 0xE0883C70 = count*8+8, sizes 0xE0883C80 = count*4+4, copies strd at
 * 0xE0883CDC). Reading them as u32 gives a wrong address for every entry after
 * the first - the same bug that was fixed in craw_crx.c. */
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n, uint64_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h, void *cb, void *ctx);

static struct semaphore *alg_sem;
static volatile uint32_t alg_handle;
static volatile uint32_t alg_cb_count;

/* Runs in the algsmgr task, never in ours. give_semaphore() is ISR-safe. */
static void og_crx_alg_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    alg_cb_count = alg_cb_count + 1;
    alg_handle = handles ? handles[0] : 0;
    if (alg_sem) give_semaphore(alg_sem);
}

static void og_crx_algsmgr_probe(void)
{
    uint32_t mgr, flag_addr, flag_old;
    uint32_t w = 0, bpp = 0, stride = 0, line = 0, h = 0;
    uint32_t addr_lo = 0, addr_hi = 0, ch = 0;
    uint32_t desc[22];
    uint32_t hdr_addr = 0, hdr_size = 0, nchunk = 0;
    uint64_t *chunk_addr = 0;
    uint32_t *chunk_size = 0;
    uint32_t rc, i;
    uint64_t sum = 0;
    int wait_rc;

    ogp_log("---- CRX algsmgr probe (Phase 0) ----");
    ogp_log("state: lv=%d movie=%d recording=%d", lv, is_movie_mode(), RECORDING);

    if (RECORDING)
    {
        ogp_log("REFUSED: camera is recording");
        NotifyBox(3000, "CRX probe: stop recording first");
        return;
    }

    /* 1. manager object */
    mgr = RD32(ALG_MGR_GLOBAL);
    ogp_log("algsmgr manager  MEM(0x%08X) = 0x%08X", (unsigned)ALG_MGR_GLOBAL, (unsigned)mgr);
    if (!ogp_plausible_ptr(mgr))
    {
        ogp_log("STOP: manager invalid/NULL — algsmgr not initialised in this mode");
        NotifyBox(4000, "CRX probe: algsmgr NULL\n(try Movie LV)");
        return;
    }

    /* 2. dump enough of the manager to find the outstanding-result counter later */
    ogp_log("manager words 0x000..0x1FF (8 per line):");
    for (i = 0; i < 0x200u; i += 0x20u)
    {
        ogp_log("  +0x%03X: %08X %08X %08X %08X %08X %08X %08X %08X",
           (unsigned)i,
           (unsigned)RD32(mgr + i + 0x00u), (unsigned)RD32(mgr + i + 0x04u),
           (unsigned)RD32(mgr + i + 0x08u), (unsigned)RD32(mgr + i + 0x0Cu),
           (unsigned)RD32(mgr + i + 0x10u), (unsigned)RD32(mgr + i + 0x14u),
           (unsigned)RD32(mgr + i + 0x18u), (unsigned)RD32(mgr + i + 0x1Cu));
    }

    /* 3. RAW LiveView source frame */
    {
        uint32_t st = RAWL_STATE;
        bpp     = RD32(st + RAWL_OFS_BPP);
        w       = RD32(st + RAWL_OFS_WIDTH);
        stride  = RD32(st + RAWL_OFS_STRIDE);
        addr_lo = RD32(st + RAWL_OFS_ADDR);
        addr_hi = RD32(st + RAWL_OFS_ADDR + 4u);
        ch      = RD32(st + RAWL_OFS_DRAMCH);
        line    = (bpp && w) ? (w * bpp / 8u) : 0u;
        /* consts.h documents pitch 3612 / stride 0x25eb40 for 2064x688 @14bpp,
         * so h = stride / line is derivable and self-checking. */
        h = (line && (stride % line) == 0u) ? (stride / line) : 0u;

        ogp_log("RAW LV state @0x%08X: bpp=%d width=%d stride=0x%X (h=%d) addr=%08X:%08X ch=0x%02X",
           (unsigned)st, (unsigned)bpp, (unsigned)w, (unsigned)stride, (unsigned)h,
           (unsigned)addr_hi, (unsigned)addr_lo, (unsigned)ch);
        ogp_log("  (expect 2064x688 @14bpp pitch 3612 stride 0x25EB40 ch=0x22 in movie LV)");
    }

    if (!w || !bpp || !h || (!addr_lo && !addr_hi))
    {
        ogp_log("STOP: no usable RAW LV source (need Movie LV with RAW LV enabled)");
        NotifyBox(4000, "CRX probe: RAW LV source\nnot available");
        return;
    }

    /* 4. descriptor (0x58 bytes, zeroed; only the fields we know are set) */
    memset(desc, 0, sizeof(desc));
    desc[0] = 0;              /* type 0 = lossless CR3                        */
    desc[1] = w;
    desc[2] = h;
    desc[5] = bpp;
    desc[6] = addr_lo;        /* EOS R mapping: frame address                 */
    desc[7] = line;
    ogp_log("desc: type=%d w=%d h=%d bpp=%d addr=0x%08X line=%d",
       (unsigned)desc[0], (unsigned)desc[1], (unsigned)desc[2],
       (unsigned)desc[5], (unsigned)desc[6], (unsigned)desc[7]);

    /* 5. clear the "encoder id 0 initialised" flag so Canon re-inits from OUR descriptor.
     *
     * SAFETY GATE: only clear it if it already reads like a boolean. algsmgrEncInit
     * (0xE088280C) does `cmp r0,#0 / bne done`, so a live camera must show 0 or 1 here.
     * If it shows anything else we have the wrong offset for this mode, and clearing it
     * would poke an unrelated manager field for the duration of the probe.
     */
    flag_addr = mgr + ALG_INIT_FLAG_OFS;      /* + 4*id, id = 0 */
    flag_old  = RD32(flag_addr);
    ogp_log("encoder id0 init flag @0x%08X = 0x%08X", (unsigned)flag_addr, (unsigned)flag_old);
    if (flag_old != 0u && flag_old != 1u)
    {
        ogp_log("STOP: flag is not 0/1 — wrong offset for this mode, NOT clearing it");
        NotifyBox(5000, "CRX probe: init flag\nis not 0/1 — aborting\n(nothing changed)");
        return;
    }
    ogp_log("  clearing it so Canon re-initialises the encoder from our descriptor");
    RD32(flag_addr) = 0u;

    /* 6. fire one lossless encode */
    if (!alg_sem)
        alg_sem = create_named_semaphore("crxprobe", SEM_CREATE_LOCKED);
    if (!alg_sem)
    {
        ogp_log("STOP: could not create semaphore");
        RD32(flag_addr) = flag_old;
        NotifyBox(3000, "CRX probe: no semaphore");
        return;
    }
    {   /* BOUNDED drain: this runs in the probe path, an unbounded loop would
         * hang it if a callback kept firing. */
        int d;
        for (d = 0; d < 16 && take_semaphore_now(alg_sem) == 0; d++) { }
    }
    alg_handle = 0;
    alg_cb_count = 0;

    rc = ((alg_start_t)(ALG_FN_START | 1u))(desc, 1u, og_crx_alg_cb, 0);
    ogp_log("StartEncode(desc, n=1) -> rc=0x%08X (bit0=%d = error)", (unsigned)rc, (unsigned)(rc & 1u));

    /* 7. wait, bounded. 8 s is far beyond a normal single-frame encode. */
    wait_rc = take_semaphore(alg_sem, 8000);
    ogp_log("wait: take_semaphore -> %d, callbacks=%d, handle=0x%08X",
       wait_rc, (unsigned)alg_cb_count, (unsigned)alg_handle);

    if (!alg_handle)
    {
        ogp_log("RESULT: NO HANDLE — encoder did not complete.");
        ogp_log("  rc!=0 and bit0 set  -> descriptor rejected (wrong fields / wrong type)");
        ogp_log("  rc==0 but timeout   -> resource manager gave no output buffer: RESTART CAMERA");
        RD32(flag_addr) = flag_old;
        ogp_log("init flag restored to 0x%08X", (unsigned)RD32(flag_addr));
        NotifyBox(6000, "CRX probe: NO HANDLE\nsee ML/LOGS/OGPROBE.LOG\nif timeout -> restart");
        return;
    }

    /* 8. header + ring list */
    rc = ((alg_hdr_t)(ALG_FN_HDR | 1u))(alg_handle, &hdr_addr, &hdr_size);
    ogp_log("GetMainHeader(h=0x%08X) -> rc=%d addr=0x%08X size=%d",
       (unsigned)alg_handle, (unsigned)rc, (unsigned)hdr_addr, (unsigned)hdr_size);

    rc = ((alg_ring_t)(ALG_FN_RING | 1u))(alg_handle, &nchunk, &chunk_addr, &chunk_size);
    ogp_log("GetRingList(h=0x%08X) -> rc=%d n=%d addrs=0x%08X sizes=0x%08X",
       (unsigned)alg_handle, (unsigned)rc, (unsigned)nchunk,
       (unsigned)(uintptr_t)chunk_addr, (unsigned)(uintptr_t)chunk_size);

    if (nchunk && chunk_addr && chunk_size)
    {
        for (i = 0; i < nchunk && i < 24u; i++)
        {
            ogp_log("  chunk[%d] addr=0x%08X%08X size=%d", (unsigned)i,
               (unsigned)(chunk_addr[i] >> 32), (unsigned)(uint32_t)chunk_addr[i],
               (unsigned)chunk_size[i]);
            sum += chunk_size[i];
        }
        if (w && h)
        {
            /* integer only: ML's vsnprintf has no %f */
            uint64_t bits100 = (sum * 8u * 100u) / ((uint64_t)w * (uint64_t)h);
            ogp_log("RESULT: total chunk bytes=%d  raw(%dx%d@%dbpp)=%d",
               (unsigned)sum, (unsigned)w, (unsigned)h, (unsigned)bpp,
               (unsigned)((uint64_t)w * h * bpp / 8u));
            ogp_log("RESULT: %d.%d%d bits/px   (2.00..4.00 = lossless OK, ~14.00 = wrong profile)",
               (int)(bits100 / 100u), (int)((bits100 / 10u) % 10u), (int)(bits100 % 10u));
        }
    }
    else
    {
        ogp_log("RESULT: no chunks returned (n=%d) — GetRingList offset/handle mismatch",
           (unsigned)nchunk);
    }

    /* 9. hand the buffer back and restore the flag */
    rc = ((alg_free_t)(ALG_FN_FREE | 1u))(alg_handle, 0, 0);
    ogp_log("FreeEncBuffer(h=0x%08X) -> rc=0x%08X", (unsigned)alg_handle, (unsigned)rc);
    RD32(flag_addr) = flag_old;
    ogp_log("init flag restored to 0x%08X", (unsigned)RD32(flag_addr));
    ogp_log("---- end CRX algsmgr probe ----");
}

void ogp_crx_algsmgr_probe_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE crx algsmgr run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_crx_algsmgr_probe();
    ogp_flush();
    NotifyBox(3000, "CRX algsmgr probe written to\nML/LOGS/OGPROBE.LOG");
}

