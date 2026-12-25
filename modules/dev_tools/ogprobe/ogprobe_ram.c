/* Open Gate RAM, LVCAP, Imager, property, LVAE, OG10 & HFR dumps (read-only). */
#include "ogprobe_internal.h"

/* ---- Open Gate Phase 2: the seven live DRAM buffers behind ctx+0x64..0x80 ----
 * On R6 the sensor slot data lives in DRAM blobs that Canon edits in place
 * (OG_BLOB_CMOS 0x42B8116C / OG_BLOB_DIGIC 0x42B8AA48 in og_r6_190.h). On R8 the
 * same role is played by the 0x4152xxxx buffers, but their layout is unknown, so
 * this probe prints just enough to identify each one: the first 8 words, then
 * how many words look like a command (top byte 0xD2 = DIGIC write, 0x04 = the
 * R8 register form seen at ctx+0x0C/+0x98), and how many look like plain data.
 * Read-only. */

/* ---- Open Gate Phase 1: candidate R8 state globals ----
 * Found by scanning the SensorDriver (0xE0C65000..0xE0C7A000) and
 * ShootVsizeSetting (0xE0C9B000..0xE0CA0000) code windows for 16-bit
 * PC-relative LDRs whose literal lands in low RAM. The method is validated by
 * 0x00016030 (the already-known SensorDriverState block) coming out top with
 * 104 references. These are candidates only: each one is dumped read-only so a
 * hardware run can say what it holds. R6 equivalents in parentheses:
 *   0x000173C8 (50 refs)  - hottest global in ShootVsizeSetting
 *   0x0001B470 (30 refs)  - hottest in SensorDriver besides 0x16030
 *   0x0002D048 (29 refs)
 *   0x00017938 (20 refs)  - next to the known ImgSche 0x17908/0x17934
 *   0x00017A68 (14 refs)  - also in the ImgSche cluster
 *   0x0001761C / 0x00017628 - close to R6 OG_IMGCTRL 0x17658
 *   0x00017398 (14 refs), 0x00016CF4 (13 refs), 0x00016068 (known: =6)
 */
static const uint32_t og_cand_addr[] =
{
    0x000173C8u, 0x0001B470u, 0x0002D048u, 0x00017938u, 0x00017A68u,
    0x0001761Cu, 0x00017628u, 0x00017398u, 0x00016CF4u, 0x00016068u,
};


/* ---- Open Gate: LVCAP / Imager state (rounds 100-102) ----
 * 0x00107550 holds the current LVCAP mode id (read by Canon's own mode-name
 * printers at 0xE035EF0C / 0xE035FF0E / 0xE0360668), 0x00004FE4 holds the
 * Imager object (loader in IMAGER_ModeChangeToMovFULL_BASE_FPS), 0x00008868 is
 * the object whose +0x28 the "mode equipped" check compares against.
 * Reading these on the camera names the mode each shooting setting really uses,
 * which is the missing input for the Open Gate mode table.
 */

/* ---- Open Gate: property values (verified getter) ----
 * 0xE085B5FA is R8 1.5.0's real prop_get_value: (prop, &ptr, &len) -> rc, and it
 * returns a POINTER into PropMgr's live buffer. fsgui already relies on it for
 * 0x04010001, so it is a known-good call on this body. Reading the aspect and the
 * three movie properties names the shooting configuration without touching ROM.
 */
void ogp_dump_props(void)
{
    static const struct { uint32_t id; const char *what; } items[] = {
        { 0x80040054u, "IMAGE_ASPECT_RATIO" },
        { 0x80050037u, "movie prop A" },
        { 0x8003007Cu, "movie prop B" },
        { 0x80070007u, "movie prop C" },
        { 0x04010001u, "PictureStyle UserDef1" },
        { 0x80040001u, "probe 0x80040001" },
    };
    int i;
    ogp_log("  -- Canon properties (prop_get_value 0xE085B5FA) --");
    for (i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++)
    {
        void *ptr = 0;
        uint32_t len = 0;
        int rc = ogp_prop_get(items[i].id, &ptr, &len);
        uint32_t first = 0;
        if (ptr && len >= 4) first = *(volatile uint32_t *)((uint32_t)ptr & ~0x40000000u);
        ogp_log("   0x%08X rc=%d ptr=0x%08X len=%d first=%d  %s",
           (unsigned)items[i].id, rc,
           (unsigned)(uint32_t)ptr, (int)len, (int)first, items[i].what);
    }
}

void ogp_dump_lvcap_state(void)
{
    uint32_t mode = RD32(0x00107550u);
    uint32_t sub  = RD32(0x00107554u);
    uint32_t img  = RD32(0x00004FE4u);
    uint32_t mobj = RD32(0x00008868u);
    int i;

    ogp_log("  -- LVCAP / Imager state --");
    ogp_log("   *(0x107550) mode=%d (0x%X)  *(0x107554) sub=%d (0x%X)",
       (int)mode, (unsigned)mode, (int)sub, (unsigned)sub);
    ogp_log("   *(0x4FE4) Imager object=0x%08X  *(0x8868) mode object=0x%08X",
       (unsigned)img, (unsigned)mobj);
    if (ogp_plausible_ptr(img))
    {
        for (i = 0; i < 6; i++)
            ogp_log("   imager+0x%02X: %08X %08X %08X %08X", i * 16,
               (unsigned)RD32(img + (uint32_t)i * 16u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 4u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 8u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 12u));
    }
    if (ogp_plausible_ptr(mobj))
    {
        ogp_log("   modeobj+0x20: %08X %08X %08X %08X",
           (unsigned)RD32(mobj + 0x20u), (unsigned)RD32(mobj + 0x24u),
           (unsigned)RD32(mobj + 0x28u), (unsigned)RD32(mobj + 0x2Cu));
    }
}


/* ---- Open Gate runtime state (R1-R4, rounds 138-142) -----------------
 * Every address here was proven by disassembly and recorded in
 * analysis/og_r8_150_map.h. The 17 "EngRsc*" handles printed until round 142 are
 * gone: rounds 141/142 proved they are resource-lookup handles, not parameter
 * records, so reading them told us nothing about Open Gate.
 *
 * What is dumped now is the chain that decides the frame geometry:
 *   mode_id -> COL[mode] -> {HD time, VD time, sensor window W/H}
 *   PostDev ctx (0x239F8) -> ChaseWrHsize
 *   OrcaInSize (*(0x166E78)) -> X/Y scale (s,a,b,n)
 */

/* R1: timing tables (ROM) */
#define R8_TIMING_T2      0xE138D8D4u   /* HD ticks, 17x17 u16, row stride 34 */
#define R8_TIMING_T0      0xE138D44Cu   /* VD table, same shape */
#define R8_COL_TBL        0xE138DFE4u   /* u32[101] mode_id -> column */
/* R1-extended: sensor readout window (ROM), 16-byte records */
#define R8_SENSOR_WIN     0xE1F64724u
/* R149 candidate: per-mode sensor readout window table, 64-byte blocks.
 * Block +0x30/+0x34 look like {u16 a, u16 rows}: B0 has {5832,4000}/{5400,4000}
 * while B2 has {5832,3368}/{5400,3368} with everything else identical. Reading
 * these on hardware in 4K vs Photo-LV-3:2 tells us whether the hypothesis holds. */
#define R8_SENWIN_BASE    0xE1034920u
#define R8_SENWIN_BLK     0x40u
/* R4: PostDev ctx and OrcaInSize (RAM) */
#define R8_POSTDEV_CTX    0x000239F8u
#define R8_ORCA_INSIZE    0x00166E78u

void ogp_dump_ogate_globals(void)
{
    uint32_t mode_id, fps, col = 0;

    ogp_log("  -- mode/fps global 0x107550 --");
    mode_id = RD32(0x00107550u);
    fps     = RD32(0x00107558u);
    ogp_log("   mode_id=%d fps=%d  (+0x04=%d)", (int)mode_id, (int)fps,
       (int)RD32(0x00107554u));

    if (mode_id < 101u)
    {
        col = RD32(R8_COL_TBL + mode_id * 4u);
        if (col < 17u && fps < 17u)
        {
            ogp_log("   -> COL[mode]=%d  HD(T2)=%d VD(T0)=%d",
               (int)col,
               (int)RD16(R8_TIMING_T2 + col * 34u + fps * 2u),
               (int)RD16(R8_TIMING_T0 + col * 34u + fps * 2u));
            ogp_log("   -> sensor window W=%d H=%d  (rec 0x%08X)",
               (int)RD32(R8_SENSOR_WIN + col * 16u),
               (int)RD32(R8_SENSOR_WIN + col * 16u + 4u),
               (unsigned)(R8_SENSOR_WIN + col * 16u));
        }
        else
        {
            ogp_log("   -> COL[mode]=%d fps=%d (out of range, >=17)", (int)col, (int)fps);
        }
    }
    else
    {
        ogp_log("   -> mode_id >= 101, no column");
    }

    ogp_log("  -- M1 shot-work object (*(0x128B8)) --");
    {
        uint32_t o = RD32(0x00128B8u);
        ogp_log("   *(0x128B8)=0x%08X", (unsigned)o);
        if (ogp_plausible_ptr(o))
            ogp_log("   +0xDE0=%d +0x12C8=%d",
               (int)RD32(o + 0xDE0u), (int)RD32(o + 0x12C8u));
    }

    ogp_log("  -- M2 MemoryNavigator object (*(0x88BC)) --");
    {
        static const struct { const char *name; uint32_t ofs; } sm[10] = {
            { "m5",  0x02A8u }, { "m10", 0x0578u }, { "m4",  0x0848u },
            { "m1",  0x0B18u }, { "mM3", 0x0DE8u }, { "m2",  0x10B8u },
            { "m7",  0x1388u }, { "m8",  0x1658u }, { "m6",  0x1928u },
            { "m9",  0x1BF8u },
        };
        uint32_t m = RD32(0x000088BCu);
        uint32_t active_map = RD32(0x000088BCu + 8u);
        int m_mode = ogp_plausible_ptr(m) ? (int)RD32(m) : -1;
        ogp_log("   *(0x88BC)=0x%08X mode=%d active_map=%d (0x4DD0+0x2C)=0x%08X",
           (unsigned)m, m_mode, (int)active_map,
           (unsigned)RD32(0x0004DD0u + 0x2Cu));
        if (ogp_plausible_ptr(m))
        {
            int s, t, printed = 0;
            for (s = 0; s < 10 && printed < 48; s++)
            {
                for (t = 0; t < 45 && printed < 48; t++)
                {
                    uint32_t e = m + sm[s].ofs + (uint32_t)t * 16u;
                    uint32_t reg = RD32(e + 0u);
                    uint32_t ofs = RD32(e + 4u);
                    uint32_t sz  = RD32(e + 8u);
                    uint32_t cnt = RD32(e + 12u);
                    if (sz >= 0x00800000u && sz <= 0x10000000u && cnt >= 1u && cnt <= 32u)
                    {
                        ogp_log("   %s[0x%02X] reg=%d ofs=0x%X sz=0x%08X cnt=%d",
                           sm[s].name, t, (int)reg, (unsigned)ofs, (unsigned)sz, (int)cnt);
                        printed++;
                    }
                }
            }
        }
    }

    ogp_log("  -- R4 PostDev ctx 0x239F8 (handle, ThY, ThC, QpC, ChaseWrHsize, Mode) --");
    ogp_log("   %d %d %d %d | %d %d  (handle=0x%08X)",
       (int)RD32(R8_POSTDEV_CTX + 0x00u), (int)RD32(R8_POSTDEV_CTX + 0x04u),
       (int)RD32(R8_POSTDEV_CTX + 0x08u), (int)RD32(R8_POSTDEV_CTX + 0x0Cu),
       (int)RD16(R8_POSTDEV_CTX + 0x10u), (int)RD32(R8_POSTDEV_CTX + 0x14u),
       (unsigned)RD32(R8_POSTDEV_CTX + 0x00u));

    ogp_log("  -- R4 OrcaInSize (*(0x166E78)) 4 blocks x {s,a,b} --");
    {
        uint32_t ob = RD32(R8_ORCA_INSIZE);
        ogp_log("   *(0x166E78)=0x%08X", (unsigned)ob);
        if (ogp_plausible_ptr(ob))
        {
            int k;
            for (k = 0; k < 4; k++)
            {
                uint32_t b = ob + 0x10u + (uint32_t)k * 0x18u;
                ogp_log("   blk%d s=%d a=%d b=%d n=%d", k,
                   (int)RD32(b), (int)RD32(b + 4u),
                   (int)RD32(b + 8u), (int)RD32(b + 12u));
            }
        }
    }

    ogp_log("  -- M6 player object frame field (+0xAB0) --");
    {
        uint32_t pp = RD32(0xE0B1983Cu);
        ogp_log("   *(0xE0B1983C)=0x%08X", (unsigned)pp);
        if (ogp_plausible_ptr(pp))
        {
            uint32_t ob2 = RD32(pp);
            if (ogp_plausible_ptr(ob2))
                ogp_log("   object=0x%08X  W(+0xA90)=%d H(+0xA94)=%d H2(+0xAB0)=%d",
                   (unsigned)ob2, (int)RD32(ob2 + 0xA90u), (int)RD32(ob2 + 0xA94u),
                   (int)RD32(ob2 + 0xAB0u));
            else
                ogp_log("   object=0x%08X (not a pointer)", (unsigned)ob2);
        }
    }

    ogp_log("  -- R149 sensor-window table (16 blocks, +0x30/+0x34/+0x38) --");
    {
        int k;
        for (k = 0; k < 16; k++)
        {
            uint32_t b = R8_SENWIN_BASE + (uint32_t)k * R8_SENWIN_BLK;
            ogp_log("   blk%d @0x%08X: w1=0x%08X w2=0x%08X w3=0x%08X  (%d,%d) (%d,%d)",
               k, (unsigned)b,
               (unsigned)RD32(b + 0x30u), (unsigned)RD32(b + 0x34u),
               (unsigned)RD32(b + 0x38u),
               (int)RD16(b + 0x30u), (int)RD16(b + 0x32u),
               (int)RD16(b + 0x34u), (int)RD16(b + 0x36u));
        }
    }

    ogp_log("  -- R149b sensor-window live copy search in RAM --");
    {
        /* SAFETY: a blind 9.9 MB sweep (0x10000..0xA00000, every 4 bytes) can hit
         * an unmapped page on the real camera and raise a data abort, killing the
         * whole probe session. It is therefore OPT-IN: the card must carry
         * ML/SETTINGS/OGPROBE_SCAN.RUN. Without it we print one line and move on. */
        uint32_t scan_sz = 0;
        int scan_on = (FIO_GetFileSize("ML/SETTINGS/OGPROBE_SCAN.RUN", &scan_sz) == 0);

        if (!scan_on)
        {
            ogp_log("   skipped (put ML/SETTINGS/OGPROBE_SCAN.RUN on the card to enable)");
        }
        else
        {
            const uint32_t needle[2] = { 0x0D2816C8u, 0x0FA016C8u };
            int ni;
            for (ni = 0; ni < 2; ni++)
            {
                uint32_t a;
                int hits = 0;
                uint32_t first[4] = { 0, 0, 0, 0 };
                for (a = 0x00010000u; a < 0x00A00000u; a += 4u)
                {
                    if (RD32(a) == needle[ni])
                    {
                        if (hits < 4) first[hits] = a;
                        hits++;
                    }
                }
                ogp_log("   needle 0x%08X: %d hit(s)  %08X %08X %08X %08X",
                   (unsigned)needle[ni], hits,
                   (unsigned)first[0], (unsigned)first[1],
                   (unsigned)first[2], (unsigned)first[3]);
            }

            /* FAMILY scan (R171, endian fixed): find the LIVE copy of the sensor
             * readout window / scaler record, which is what R6 patched in its
             * CMOS/DIGIC RAM blobs.
             *
             * IMPORTANT endianness: the needle above proves the packed format is
             * 0x0D2816C8 = (3368 << 16) | 5832, i.e. **height in the HIGH 16 bits,
             * width in the LOW 16 bits** on this little-endian ARM. The previous
             * version had these the wrong way round and would never match.
             *
             * Two shapes are scanned because R8 uses both:
             *   A) u16 packed:  { u16 w; u16 h; }  -> w = v & 0xFFFF, h = v >> 16
             *   B) u32 pair  :  { u32 w; u32 h; }  -> w = *a,     h = *(a + 4)
             */
            {
                static const uint32_t ws[] = { 5832, 5400, 6000, 6192, 5472, 3840 };
                static const uint32_t hs[] = { 2160, 2560, 2736, 2880,
                                               2984, 3368, 3374, 3375, 3376,
                                               3496, 3992, 4000, 4120 };
                uint32_t a;
                int hitsA = 0, hitsB = 0;
                const int nw = (int)(sizeof(ws) / sizeof(ws[0]));
                const int nh = (int)(sizeof(hs) / sizeof(hs[0]));

                for (a = 0x00010000u; a < 0x00A00000u; a += 4u)
                {
                    uint32_t v = RD32(a);
                    uint32_t w16 = v & 0xFFFFu;   /* width  (low half)  */
                    uint32_t h16 = v >> 16;       /* height (high half) */
                    uint32_t w32 = v;
                    uint32_t h32 = RD32(a + 4u);
                    int i;

                    /* Shape A: packed 16-bit pair. */
                    for (i = 0; i < nh; i++)
                    {
                        int k, okw = 0;
                        if (h16 != hs[i]) continue;
                        for (k = 0; k < nw; k++)
                            if (w16 == ws[k]) { okw = 1; break; }
                        if (!okw) continue;
                        if (hitsA < 32)
                            ogp_log("   fam16 %d x %d @0x%06X",
                               (int)w16, (int)h16, (unsigned)a);
                        hitsA++;
                        break;
                    }

                    /* Shape B: two consecutive u32 {w, h}. */
                    for (i = 0; i < nh; i++)
                    {
                        int k, okw = 0;
                        if (h32 != hs[i]) continue;
                        for (k = 0; k < nw; k++)
                            if (w32 == ws[k]) { okw = 1; break; }
                        if (!okw) continue;
                        if (hitsB < 32)
                            ogp_log("   fam32 %d x %d @0x%06X",
                               (int)w32, (int)h32, (unsigned)a);
                        hitsB++;
                        break;
                    }
                }
                ogp_log("   family scan: %d packed16 hit(s), %d pair32 hit(s)",
                   hitsA, hitsB);
            }
        }
    }

    /* ---- R8_BLOB_PTRS = 0x00009378 (twin of R6 OG_BLOB_PTRS = 0x375B4) ----
     * Proven by objdump of ImageSequence::ImageSequenceParam.c @ 0xE0B73512:
     *   *(0x00009378 + 0x08) = active sensor mode/slot
     *   *(0x00009378 + 0x0C) = LIVE CMOS register blob pointer (R6: 0x42B8116C)
     *   *(0x00009378 + 0x10) = LIVE DIGIC register blob pointer (R6: 0x42B8AA48)
     *     (contains {0xD2413064, val}, {0xD24124C0, val}, {0xD2412B04, val},
     *      {0xD2408280, val} pairs checked by 0xE0B70598).
     * Read-only: prints pointers, first 24 DIGIC 0xD241/0xD24081xx pairs, and
     * saves 64 KB snapshots ML/LOGS/OG_CMOS.BIN and ML/LOGS/OG_DIGIC.BIN for
     * offline diffing (Photo 3:2 vs 4K 25p) on Mac. */
    /* ---- RAM pointers into the develop-record ROM (R6 OG_DEV_PTR/OG_POST_PTR) ----
     * R6 keeps the LV-develop and MvPostDevelop records in ROM (0xE1F7F480 / 0xE1CA7D58)
     * and reaches them through low-RAM .data pointers (OG_DEV_PTR 0x3F0A0,
     * OG_POST_PTR 0x2DB5C). R8's record addresses differ, so this scans the firmware's
     * low DRAM for any word that points into the 0xE1C00000..0xE2000000 record band and
     * prints the first words of each target. Read-only; one hardware run identifies both
     * records unambiguously (the develop record starts with small field counts). */
    /* ---- R8 Defmark (R6 OG_DFMK_* twin): DefectParamGetDfmkData @0xE0C19B6A ----
     * objdump of Prima::DefectParam.c:
     *     ldr r5,=0x00016108          ; DfmkParam global (R6 twin: 0x389A4)
     *     ldr r0,[r5,#0x3C]           ; init flag (must be 1)
     *     ldr r0,[r5,#0x38]           ; calibration block base
     *     switch (sensorMode) { r4 = base + <per-mode literal> }
     *     default -> "DefectParamGetDfmkData SensorMode=[%d] not support"
     * Per-sensor-mode offsets (literals @0xE0C19CD4..CE8):
     *     1 -> 0x0CC328   2 -> 0x0E1BAC   3 -> 0x15FCD4
     *     7 -> 0x0F2610   9 -> 0x175558  16 -> 0x077304
     * Read-only. R6 patched its defmark list only to shift coordinates for a TALLER
     * readout; at the stock 3496-row readout the factory list is already correct, so
     * this dump is what we need before enabling a 4120-row readout. */
    ogp_log("  -- R8 Defmark (R6 OG_DFMK_* twin) --");
    {
        uint32_t g = RD32(0x00016108u + 0x38u);
        uint32_t f = RD32(0x00016108u + 0x3Cu);
        ogp_log("   DfmkParam 0x16108: flag(+0x3C)=%d base(+0x38)=0x%08X", (int)f, (unsigned)g);
        if (ogp_plausible_ptr(g))
        {
            static const uint32_t mode_lit[6] = { 1u, 2u, 3u, 7u, 9u, 16u };
            static const uint32_t mode_ofs[6] = {
                0x0CC328u, 0x0E1BACu, 0x15FCD4u, 0x0F2610u, 0x175558u, 0x077304u
            };
            int i;
            ogp_log("   base[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(g), (unsigned)RD32(g + 4u),
               (unsigned)RD32(g + 8u), (unsigned)RD32(g + 12u));
            for (i = 0; i < 6; i++)
            {
                uint32_t p = g + mode_ofs[i];
                if (!ogp_plausible_ptr(p)) continue;
                ogp_log("   mode %d -> 0x%08X  %08X %08X %08X %08X",
                   (int)mode_lit[i], (unsigned)p,
                   (unsigned)RD32(p), (unsigned)RD32(p + 4u),
                   (unsigned)RD32(p + 8u), (unsigned)RD32(p + 12u));
            }
        }
    }

    /* ---- RAM pointers into the develop-record bands (R6 OG_DEV_PTR / OG_POST_PTR) ----
     * R6 reaches its LV-develop record (0xE1F7F480, 0x9B0 B) and its MvPostDevelop
     * record (0xE1CA7D58, 0xF0 B) through low-RAM .data pointers (0x3F0A0 / 0x2DB5C).
     * R8 keeps the same *kind* of tables in these bands, so scan the firmware's low
     * DRAM for words pointing there and print the target's first words. Read-only.
     * Band A = 0xE1F00000..0xE1FFFFFF (develop / size / stage tables)
     * Band B = 0xE1CA0000..0xE1CC0000 (post-develop / crop band, R6 layout) */
    ogp_log("  -- RAM ptrs into develop bands (R6 OG_DEV_PTR 0x3F0A0 / OG_POST_PTR 0x2DB5C) --");
    {
        uint32_t a;
        int nA = 0, nB = 0, shA = 0, shB = 0;
        for (a = 0x00010000u; a < 0x00060000u; a += 4u)
        {
            uint32_t v = RD32(a), t;
            if (v >= 0xE1F00000u && v < 0xE2000000u)
            {
                t = v & ~3u;
                nA++;
                if (shA < 30)
                {
                    ogp_log("   A [0x%06X] -> 0x%08X  %08X %08X %08X %08X",
                       (unsigned)a, (unsigned)v, (unsigned)RD32(t),
                       (unsigned)RD32(t + 4u), (unsigned)RD32(t + 8u), (unsigned)RD32(t + 12u));
                    shA++;
                }
            }
            else if (v >= 0xE1CA0000u && v < 0xE1CC0000u)
            {
                t = v & ~3u;
                nB++;
                if (shB < 20)
                {
                    ogp_log("   B [0x%06X] -> 0x%08X  %08X %08X %08X %08X",
                       (unsigned)a, (unsigned)v, (unsigned)RD32(t),
                       (unsigned)RD32(t + 4u), (unsigned)RD32(t + 8u), (unsigned)RD32(t + 12u));
                    shB++;
                }
            }
        }
        ogp_log("   band A (0xE1F00000+): %d ptr(s);  band B (0xE1CA0000+): %d ptr(s)", nA, nB);
    }

    /* ---- Lucky LUT descriptor that GetCLog3LuckyParam actually uses --------
     * objdump of GetCLog3LuckyParam @0xE04FA58E:
     *     ldr r5,=0x00008EB8        ; global struct pointer (NOT 0x1845C)
     *     ldr r2,[r5,#0]
     *     bl  0xE029ADE6            ; worker FILLS that struct:
     *          struct[0] = *(0x1845C) + 0xE214 + 15625*index*4
     *          struct[1] = 15625, struct[2] = 25, struct[3] = 1
     *     then out[0..2] = struct[0..2], out[3] = (struct[3] != 0) ? 0 : 1
     * The consumer (BlockAffineLayer @0xE01AE8C6) applies the cube only when
     * out[3] == 0 and grid == 25.  Read-only here. */
    ogp_log("  -- Lucky LUT descriptor *(0x8EB8) (used by GetCLog3LuckyParam) --");
    {
        uint32_t sp = RD32(0x00008EB8u);
        ogp_log("   global[0x8EB8] = 0x%08X usable=%d", (unsigned)sp, ogp_plausible_ptr(sp));
        if (ogp_plausible_ptr(sp))
        {
            uint32_t tbl = RD32(sp), ent = RD32(sp + 4u);
            uint32_t grd = RD32(sp + 8u), flg = RD32(sp + 12u);
            ogp_log("   struct: ptr=0x%08X entries=%d grid=%d flag=%d  (flag==0 -> APPLY)",
               (unsigned)tbl, (int)ent, (int)grd, (int)flg);
            if (ogp_plausible_ptr(tbl))
            {
                int k;
                for (k = 0; k < 8; k++)
                    ogp_log("     [%d] @0x%08X = %08X", k, (unsigned)(tbl + (uint32_t)k * 4u),
                       (unsigned)RD32(tbl + (uint32_t)k * 4u));
                int last_idx = (ent > 0u && ent <= 4096u) ? (int)(ent - 1u) : 0;
                ogp_log("     [last=%d] @0x%08X = %08X",
                   last_idx,
                   (unsigned)(tbl + (uint32_t)last_idx * 4u),
                   (unsigned)RD32(tbl + (uint32_t)last_idx * 4u));
            }
        }
    }

    /* ---- R8 sensor-slot state (R6 OG_LVCAP twin hunt) ----------------------
     * GetSensorSlot @0xE0B7FB1E (objdump proven):
     *     ldr r4,=0x00016D18          ; state struct
     *     ldr r0,[r4,#4]              ; index (validated < 17)
     *     ldr r0,=0xE1393CE0 ; -0x44  ; slot table base 0xE1393C9C
     *     ldr.w r4,[r0,index,lsl #2]  ; -> sensor slot (0..10)
     * Mode2Row @0xE0B26EB8:
     *     ldr r0,=0xE138DF9E ; +0x46  ; row table base 0xE138DFE4
     *     ldr.w r4,[r0,mode,lsl #2]   ; mode -> timing row (6..17, 17 = invalid)
     * Read-only: one hardware run reveals the 4K capture-mode -> slot map that
     * R6 patched through OG_LVCAP (R6: mode 0x1B stock slot 10, open gate slot 9). */
    ogp_log("  -- R8 sensor-slot state (R6 OG_LVCAP twin hunt) --");
    {
        uint32_t idx = RD32(0x00016D1Cu);
        ogp_log("   state 0x16D18: +0=%08X +4(idx)=%d +8=%08X +12=%08X",
           (unsigned)RD32(0x00016D18u), (int)idx,
           (unsigned)RD32(0x00016D20u), (unsigned)RD32(0x00016D24u));
        {
            int k, pos = 0;
            char sbuf[80];
            for (k = 0; k < 17 && pos + 4 < (int)sizeof(sbuf); k++)
            {
                uint32_t v = RD32(0xE1393C9Cu + (uint32_t)k * 4u);
                pos += snprintf(sbuf + pos, sizeof(sbuf) - (size_t)pos,
                                "%s%d", k ? "," : "", (int)v);
            }
            ogp_log("   slot table 0xE1393C9C[0..16]=[%s] (idx=%d -> %d)",
               sbuf, (int)idx, idx < 17u ? (int)RD32(0xE1393C9Cu + idx * 4u) : -1);
        }
        /* capture-mode map candidate band (R6 OG_MAP_TBL 0xE0FEEF00, 0x20-byte records) */
        {
            uint32_t a;
            ogp_log("   map band 0xE0FEEE40 (u16 pairs, 0x20 B/record):");
            for (a = 0xE0FEEE40u; a < 0xE0FEF000u; a += 0x20u)
            {
                uint32_t w = RD32(a);
                ogp_log("    0x%08X: %04X %04X %04X %04X %04X %04X %04X %04X",
                   (unsigned)a, (unsigned)(w & 0xFFFFu), (unsigned)(w >> 16),
                   (unsigned)(RD32(a + 4u) & 0xFFFFu), (unsigned)(RD32(a + 4u) >> 16),
                   (unsigned)(RD32(a + 8u) & 0xFFFFu), (unsigned)(RD32(a + 8u) >> 16),
                   (unsigned)(RD32(a + 12u) & 0xFFFFu), (unsigned)(RD32(a + 12u) >> 16));
            }
        }
        ogp_log("   row table 0xE138DFE4[0x1B] = %d  (13 = 4K 29.97/25/23.98p)",
           (int)RD32(0xE138DFE4u + 0x1Bu * 4u));
        ogp_log("   row13 T0(ROD) @0xE138D60C = 0x%08X", (unsigned)RD32(0xE138D60Cu));
    }

    ogp_log("  -- R8_BLOB_PTRS 0x00009378 (R6 0x375B4 twin: live CMOS & DIGIC blobs) --");
    {
        uint32_t m    = RD32(0x00009380u); /* +0x08 */
        uint32_t cmos = RD32(0x00009384u); /* +0x0C */
        uint32_t dig  = RD32(0x00009388u); /* +0x10 */
        ogp_log("   +0x00=%08X +0x04=%08X mode(+0x08)=%d",
           (unsigned)RD32(0x00009378u), (unsigned)RD32(0x0000937Cu), (int)m);
        ogp_log("   CMOS_BLOB(+0x0C)=0x%08X (ok=%d)  DIGIC_BLOB(+0x10)=0x%08X (ok=%d)",
           (unsigned)cmos, ogp_plausible_ptr(cmos), (unsigned)dig, ogp_plausible_ptr(dig));
        if (ogp_plausible_ptr(cmos))
        {
            ogp_log("   CMOS[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(cmos), (unsigned)RD32(cmos + 4u),
               (unsigned)RD32(cmos + 8u), (unsigned)RD32(cmos + 12u));
            FILE *fc = FIO_CreateFile("ML/LOGS/OG_CMOS.BIN");
            if (fc)
            {
                FIO_WriteFile(fc, (const void *)(uintptr_t)cmos, 65536u);
                FIO_CloseFile(fc);
                ogp_log("   saved ML/LOGS/OG_CMOS.BIN (65536 B from 0x%08X)", (unsigned)cmos);
            }
        }
        if (ogp_plausible_ptr(dig))
        {
            uint32_t off;
            int found = 0;
            ogp_log("   DIGIC[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(dig), (unsigned)RD32(dig + 4u),
               (unsigned)RD32(dig + 8u), (unsigned)RD32(dig + 12u));
            for (off = 0; off < 65536u && found < 24; off += 4u)
            {
                uint32_t r = RD32(dig + off);
                if (r == 0xD2413064u || r == 0xD24124C0u || r == 0xD24124D0u ||
                    r == 0xD2412B04u || r == 0xD2412B10u || r == 0xD2412B30u ||
                    r == 0xD2408198u || r == 0xD240819Cu || r == 0xD2408280u)
                {
                    ogp_log("   DIGIC +0x%04X @0x%08X: reg=0x%08X val=0x%08X",
                       (unsigned)off, (unsigned)(dig + off),
                       (unsigned)r, (unsigned)RD32(dig + off + 4u));
                    found++;
                }
            }
            FILE *fd = FIO_CreateFile("ML/LOGS/OG_DIGIC.BIN");
            if (fd)
            {
                FIO_WriteFile(fd, (const void *)(uintptr_t)dig, 65536u);
                FIO_CloseFile(fd);
                ogp_log("   saved ML/LOGS/OG_DIGIC.BIN (65536 B from 0x%08X)", (unsigned)dig);
            }
        }
    }

    /* ---- Canon "Lucky" 3D LUT (the C-Log 3 colour/tone cube) ----
     * Reverse engineered from GetCLog3LuckyParam @0xE04FA58E and its worker
     * @0xE029ADE6:
     *     base  = *(*(0x00018444) + 0x18)          <- runtime RAM pointer
     *     grid  = 25            (25^3 = 15625 entries)
     *     entry = 4 bytes       (add.w r0,r0,r1,lsl #2)
     *     ptr   = base + 0xE214 + 15625 * clog_index * 4
     * The out struct is {ptr, 15625, 25, enabled}; C-Log 3 takes the branch
     * where r0 (the "Clog" value) == 3. Read-only here: nothing is written. */
    ogp_log("  -- Lucky 3D LUT (CLog3 colour cube) --");
    {
        /* GetLucky3DTable @0xE0837006 is exactly:
         *     ldr r0,[pc,#120]  -> literal 0x00018444   (a RAM address)
         *     ldr r0,[r0,#24]   -> r0 = *(0x0001845C)    (ONE dereference)
         *     bx  lr
         * Worker @0xE029ADE6 then builds
         *     base = *(0x0001845C)
         *     ptr  = base + 0xE214 + 15625 * clog_index * 4     (index 3 = CLog3)
         * grid = 25, entries = 15625, entry size = 4 bytes.
         * Everything below is read-only. */
        uint32_t base = RD32(0x0001845Cu);
        int b_ok = (base >= 0x00001000u && base < 0x60000000u) ||
                   (base >= 0xE0000000u && base < 0xE4000000u);
        ogp_log("   base *(0x1845C)=0x%08X usable=%d", (unsigned)base, b_ok);
        if (b_ok)
        {
            uint32_t tbl = base + 0xE214u + 15625u * 3u * 4u;   /* index 3 = CLog3 */
            int k;
            ogp_log("   grid=25 entries=15625 entry=4B");
            ogp_log("   CLog3 table @0x%08X", (unsigned)tbl);
            for (k = 0; k < 8; k++)
                ogp_log("    [%d] @0x%08X = %08X", k, (unsigned)(tbl + (uint32_t)k * 4u),
                   (unsigned)RD32(tbl + (uint32_t)k * 4u));
            ogp_log("    corner[0]    = %08X", (unsigned)RD32(tbl));
            ogp_log("    corner[12]   = %08X", (unsigned)RD32(tbl + 12u * 4u));
            ogp_log("    corner[last] = %08X", (unsigned)RD32(tbl + 15624u * 4u));
        }
    }

    ogp_log("  -- M3 stage table (ROM, static) --");
    ogp_log("   stage ptr table @0xE233E404 -> 0x%08X, records @0xE1F8E098 stride 0x30",
       (unsigned)RD32(0xE233E404u));
}

void ogp_dump_candidates(void)
{
    int i;
    ogp_log("  -- candidate R8 state globals (%d) --",
       (int)(sizeof(og_cand_addr) / sizeof(og_cand_addr[0])));
    for (i = 0; i < (int)(sizeof(og_cand_addr) / sizeof(og_cand_addr[0])); i++)
    {
        uint32_t a = og_cand_addr[i];
        ogp_log("   @0x%06X: %08X %08X %08X %08X", (unsigned)a,
           (unsigned)RD32(a), (unsigned)RD32(a + 4u),
           (unsigned)RD32(a + 8u), (unsigned)RD32(a + 12u));
        ogp_log("       +0x10: %08X %08X %08X %08X",
           (unsigned)RD32(a + 16u), (unsigned)RD32(a + 20u),
           (unsigned)RD32(a + 24u), (unsigned)RD32(a + 28u));
    }
}


/* Scan a RAM block for R8 register-command words. The only live example we have
 * is ctx sub-object A, whose +0x0C / +0x10 / +0x98 held 0x042200C6, 0x042000C0,
 * 0x043600B0 - i.e. a 0x04xx register in the high half and a control value in the
 * low half. If the sensor blob is built in RAM, its cells will look like this and
 * this scan names them without guessing. Read-only. */
void ogp_scan_cmd_words(uint32_t base, int words, const char *what)
{
    int i, n = 0;
    ogp_log("   cmd scan in %s (0x%08X, %d words):", what, (unsigned)base, words);
    for (i = 0; i < words; i++)
    {
        uint32_t w = RD32(base + 4u * (uint32_t)i);
        uint32_t reg = w >> 16;
        if (reg >= 0x0400u && reg <= 0x07FFu && (w & 0xFFFFu) != reg)
        {
            ogp_log("     +0x%03X: 0x%08X  (reg 0x%04X data 0x%04X)",
               i * 4, (unsigned)w, (unsigned)reg, (unsigned)(w & 0xFFFFu));
            if (++n >= 24) { ogp_log("     ... (stopped at 24)"); break; }
        }
    }
    if (n == 0) ogp_log("     (no 0x04xx-0x07xx command words)");
}

void ogp_dump_dram_bufs(uint32_t ctx0)
{
    int b;
    ogp_log("  -- ctx buffers (ctx+0x64, 7 entries) --");
    if (!ogp_plausible_ptr(ctx0))
    {
        ogp_log("   ctx0 = 0x%08X is not a pointer (no context in this build/mode)",
           (unsigned)ctx0);
        return;
    }
    for (b = 0; b < 7; b++)
    {
        uint32_t slot = ctx0 + 0x64u + 4u * (uint32_t)b;
        uint32_t p = RD32(slot);
        int i, n_d2 = 0, n_04 = 0, n_zero = 0, n_ptr = 0;

        if (!ogp_plausible_ptr(p))
        {
            ogp_log("   buf[%d] @ctx+0x%02X = 0x%08X (not a pointer)", b, 0x64 + 4 * b,
               (unsigned)p);
            continue;
        }
        for (i = 0; i < 0x100; i++)
        {
            uint32_t w = RD32(p + 4u * (uint32_t)i);
            if (w == 0) n_zero++;
            else if ((w >> 24) == 0xD2u) n_d2++;
            else if ((w >> 24) == 0x04u) n_04++;
            else if (ogp_plausible_ptr(w)) n_ptr++;
        }
        ogp_log("   buf[%d] @ctx+0x%02X = 0x%08X  d2=%d w04=%d zero=%d ptr=%d",
           b, 0x64 + 4 * b, (unsigned)p, n_d2, n_04, n_zero, n_ptr);
        ogp_scan_cmd_words(p, 64, "ctx buffer");
        ogp_log("     +0x00: %08X %08X %08X %08X",
           (unsigned)RD32(p), (unsigned)RD32(p + 4u),
           (unsigned)RD32(p + 8u), (unsigned)RD32(p + 12u));
        ogp_log("     +0x10: %08X %08X %08X %08X",
           (unsigned)RD32(p + 16u), (unsigned)RD32(p + 20u),
           (unsigned)RD32(p + 24u), (unsigned)RD32(p + 28u));
        ogp_log("     +0x20: %08X %08X %08X %08X",
           (unsigned)RD32(p + 32u), (unsigned)RD32(p + 36u),
           (unsigned)RD32(p + 40u), (unsigned)RD32(p + 44u));
    }
}

static void og_dump_dual_iso(void)
{
    uint32_t tbl = DI_PROBE_ISO_TABLE_B;
    int i;

    ogp_log("---- dual ISO probe ----");
    {
        uint32_t p550 = RD32(0x00107550u) & ~0x40000000u;
        uint32_t iso_w = 0;
        if (p550 >= 0x00004000u && p550 < 0x3F000000u && (p550 & 3u) == 0u)
            iso_w = *(volatile uint16_t *)(p550 + 0x2Cu);
        ogp_log("IMAGER_SetIsoValue: *(0x107550)=0x%08X +0x2C_u16=0x%04X (%d)",
           (unsigned)p550, (int)iso_w, (int)iso_w);
    }
    ogp_log("iso state: raw_iso=%d iso=%d raw_iso_auto=%d iso_auto=%d analog_raw=%d",
       lens_info.raw_iso, lens_info.iso, lens_info.raw_iso_auto,
       lens_info.iso_auto, lens_info.iso_analog_raw);

    /* IMAGER_SetIsoValue() (0xE02FC234) stores the Canon ISO code here:
     *   iso_u16 = *(uint16_t *)(*(uint32_t *)0x00107550 + 0x1C + 0x10)
     * The gain path reads this value, so it is the index the sensor mode driver
     * turns into CMOS gain - the number Dual ISO has to alternate. */
    {
        uint32_t ic = RD32(0x00107550u);
        if (ogp_plausible_ptr(ic))
        {
            ogp_log("ImagerDS ctx=0x%08X  iso_u16=0x%04X (%d)  flag@0x8868+8=0x%08X",
               (unsigned)ic, (unsigned)RD16(ic + 0x2Cu), (int)RD16(ic + 0x2Cu),
               (unsigned)RD32(0x00008868u + 8u));
            ogp_dump_block(ic + 0x1Cu, 16, "ImagerDS ctx (iso at +0x10)");
        }
        else
        {
            ogp_log("ImagerDS ctx = 0x%08X (not a pointer)", (unsigned)ic);
        }
    }

    /* per-sensor-mode gain pointer tables: dump the pointers first */
    ogp_dump_block(tbl - 0x78u, 16, "gain ptr table -0x78");
    ogp_dump_block(tbl - 0x50u, 16, "gain ptr table -0x50");
    ogp_dump_block(tbl - 0x28u, 16, "gain ptr table -0x28");
    ogp_dump_block(tbl,        16, "gain ptr table +0x00");
    ogp_dump_block(tbl + 0x28u, 16, "gain ptr table +0x28");

    /* follow the first four entries of the main table and dump the structures */
    for (i = 0; i < 4; i++)
    {
        uint32_t p = RD32(tbl + (uint32_t)i * 4u);
        if (ogp_plausible_ptr(p))
        {
            ogp_log("  gain struct[%d] = 0x%08X", i, (unsigned)p);
            ogp_dump_block(p, 40, "gain entries");
        }
        else
        {
            ogp_log("  gain struct[%d] = 0x%08X (not a pointer)", i, (unsigned)p);
        }
    }

    /* the two ROM write tables the builder consumes */
    ogp_dump_block(DI_PROBE_ROM_A, 64, "ROM cmos write table A");
    ogp_dump_block(DI_PROBE_ROM_B, 64, "ROM cmos write table B");

    /* RAM destinations the sensor driver writes through */
    ogp_dump_block(DI_PROBE_RAM_A, 32, "RAM gain/copy buffer A");
    ogp_dump_block(DI_PROBE_RAM_B, 32, "RAM gain/copy buffer B");
}

void ogp_dump_dual_iso_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    ogp_log("==== OGPROBE dual ISO run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_dump_dual_iso();
    ogp_log("==== end ====\n");
    ogp_flush();
    NotifyBox(3000, "Dual ISO probe written to\nML/LOGS/OGPROBE.LOG");
}

/* Property write path test (decision: is CONFIG_PROP_REQUEST_CHANGE safe?).
 *
 * Writes ONE whitelisted property, reads it back through Canon, then restores
 * the original value. Everything is logged so a single hardware run answers
 * "did the write reach Canon, or is it still a no-op?".
 */
static void og_prop_write_one(uint32_t prop, const char *name, int alt_a, int alt_b)
{
    int orig = -1, val, back = -1;
    int len = prop_len_of(prop);

    ogp_log("  -- 0x%08X %s (canon_len=%d) --", (unsigned)prop, name, len);
    if (len <= 0)
    {
        ogp_log("     unpublished in current mode -> skipped");
        return;
    }
    if (!prop_read_int(prop, &orig))
    {
        ogp_log("     read failed -> skipped");
        return;
    }
    ogp_log("     read before: orig=%d len=%d", orig, len);

    /* Always write a Canon-valid value (never blind 0/1 into ISO or WB Kelvin). */
    val = (orig == alt_a) ? alt_b : alt_a;
    if (!prop_write_int(prop, val))
    {
        ogp_log("     write refused by ML whitelist (set prop.mode = 2 in MAGIC.CFG)");
        return;
    }

    {
        int i, got = 0;
        for (i = 0; i < 6; i++)
        {
            int again = -1;

            msleep(150);
            if (!prop_read_int(prop, &again)) continue;
            back = again;
            if (again == val)
            {
                got = 1;
                break;
            }
        }
        ogp_log("     wrote %d -> read back %d  (%s)", val, back,
           got ? "ACCEPTED" : "IGNORED");
    }

    if (orig >= 0)
    {
        int restored = -1;

        prop_write_int(prop, orig);
        msleep(150);
        if (prop_read_int(prop, &restored))
            ogp_log("     restored %d -> read back %d", orig, restored);
    }
}

/* Tests Canon-valid writes for 4 safe 4-byte properties:
 *   - Standby low res (0 <-> 1, base whitelist, prop.mode >= 1)
 *   - WB kelvin PH    (5200 <-> 4800 K, extra whitelist, prop.mode = 2)
 *   - ISO             (72=ISO100 <-> 80=ISO200, extra whitelist, prop.mode = 2)
 *   - Drive mode      (0 <-> 1, extra whitelist, prop.mode = 2)
 * SHUTTER/APERTURE/AE are 2-byte high-byte encoded on R8 and intentionally not
 * poked here until 4-byte writes are confirmed ACCEPTED. */
static void og_dump_prop_write_test(void)
{
    extern int prop_write_mode_get(void);

    ogp_log("---- prop write test ----");
    ogp_log("write_enabled=%d prop_mode=%d", prop_write_available(), prop_write_mode_get());

    if (!prop_write_available())
    {
        ogp_log("writes disabled (prop.mode 0 or 3) - nothing tested");
        ogp_log("---- end ----");
        return;
    }

    og_prop_write_one(0x800000D8u, "Standby low res", 0, 1);
    og_prop_write_one(0x8000000Eu, "WB kelvin PH", 5200, 4800);
    og_prop_write_one(0x80000007u, "ISO (100/200 dx)", 3840, 4608);
    og_prop_write_one(0x80000003u, "Drive mode", 0, 1);
    ogp_log("---- end ----");
}

void ogp_dump_prop_write_test_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    ogp_log("==== OGPROBE prop write run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_dump_prop_write_test();
    ogp_flush();
    NotifyBox(3000, "Prop write test written to\nML/LOGS/OGPROBE.LOG");
}

/* Property length/value table (READ ONLY).
 *
 * Answers the one question the property-write work depends on: what length does
 * Canon report for each property ML wants to write? prop_write_int() writes
 * exactly that many bytes, so a wrong guess can never assert again. One hardware
 * run fills in the real numbers for ISO / SHUTTER / WB / DRIVE / movie audio.
 */
static void og_dump_prop_lengths(void)
{
    static const struct { uint32_t id; const char *what; } items[] = {
        { 0x800000D8u, "Standby low res (base whitelist)" },
        { 0x80000007u, "ISO" },
        { 0x80000005u, "SHUTTER" },
        { 0x80000006u, "APERTURE" },
        { 0x80000008u, "AE comp" },
        { 0x80050018u, "WB mode LV" },
        { 0x8000000Du, "WB mode PH" },
        { 0x80050019u, "WB kelvin LV" },
        { 0x8000000Eu, "WB kelvin PH" },
        { 0x02020000u, "Custom WB" },
        { 0x80000003u, "Drive mode" },
        { (uint32_t)PROP_MOVIE_SOUND_RECORD, "Movie sound record" },
    };
    int i;
    extern int prop_read_int(unsigned property, int *out);
    extern int prop_len_of(unsigned property);

    {
        extern int prop_write_mode_get(void);
        extern int prop_registered_count(void);
        extern int prop_handler_count(void);
        ogp_log("---- prop length table ----");
        ogp_log("write_enabled=%d prop_mode=%d registered=%d handlers=%d",
           prop_write_available(), prop_write_mode_get(),
           prop_registered_count(), prop_handler_count());
    }
    for (i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++)
    {
        int val = 0, ok;
        int len = prop_len_of(items[i].id);
        ok = prop_read_int(items[i].id, &val);
        /* no space-padded widths / %u: ML's printf subset does not support them */
        ogp_log("   0x%08X len=%d value=%d read=%s %s",
           (unsigned)items[i].id, len, val, ok ? "ok" : "no", items[i].what);
    }
    ogp_log("---- end ----");
}

void ogp_dump_prop_lengths_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    ogp_log("==== OGPROBE prop length run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_dump_prop_lengths();
    ogp_flush();
    NotifyBox(3000, "Prop length table written to\nML/LOGS/OGPROBE.LOG");
}

/* Dry-run report: which properties would ML write, and how often (prop.mode = 3).
 * Answers "is enabling writes dangerous?" without writing anything. */
static void og_dump_prop_dryrun(void)
{
    extern int prop_dry_stats(uint32_t *ids, int *hits, int max, int *total);
    extern int prop_write_mode_get(void);
    uint32_t ids[12];
    int hits[12];
    int total = 0;
    int n = prop_dry_stats(ids, hits, 12, &total);
    int i;

    ogp_log("---- prop dry run ----");
    ogp_log("prop_mode=%d distinct=%d total_attempts=%d", prop_write_mode_get(), n, total);
    if (prop_write_mode_get() != 3)
        ogp_log("note: prop.mode is not 3, so nothing was recorded as dry-run");
    for (i = 0; i < n; i++)
        ogp_log("   0x%08X x%d", (unsigned)ids[i], hits[i]);
    ogp_log("---- end ----");
}

void ogp_dump_prop_dryrun_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE prop dry run #%d ====", ogp_runs_get() + 1);
    og_dump_prop_dryrun();
    ogp_flush();
    NotifyBox(3000, "Prop dry run written to\nML/LOGS/OGPROBE.LOG");
}

/* LVAE / AE struct probe (READ ONLY) - for ETTR & AutoExpo port.
 *
 * Run once at ISO 100 / EV 0, then change ISO, shutter, or EV comp (+1) and
 * run again. Diffing the two 256-byte LVAE_STRUCT (0x00117C00) dumps pinpoints
 * the exact R8 1.5.0 offsets for CONTROL_BV, CONTROL_BV_TV/AV/ISO, AE_VALUE,
 * AE_STATE, and LVAE_DISP_GAIN without touching RAM.
 */
static void og_dump_lvae(void)
{
    int off;

    ogp_log("---- lvae/ae probe ----");
    ogp_log("state: lv=%d movie=%d mode=%d", lv, is_movie_mode(), shooting_mode);
    ogp_log("lens: iso=%d raw_iso=%d tv=%d raw_tv=%d av=%d raw_av=%d ae=%d",
       lens_info.iso, lens_info.raw_iso,
       lens_info.shutter, lens_info.raw_shutter,
       lens_info.aperture, lens_info.raw_aperture,
       lens_info.ae);

    ogp_log("KEY fields (u32, widths taken from the ROM stores):");
    ogp_log("  +0x08 MOV_M_CTRL=0x%08X +0x20 AE_A=0x%08X +0x24 AE_B=0x%08X",
       (unsigned)RD32(0x00117C08u), (unsigned)RD32(0x00117C20u), (unsigned)RD32(0x00117C24u));
    ogp_log("  +0x28 CONTROL_BV=0x%08X +0x40 BV_CMP=0x%04X +0x74 DISP_GAIN=0x%08X +0x78 AE_C=%d",
       (unsigned)RD32(0x00117C28u), (int)(*(volatile uint16_t *)(0x00117C40u)),
       (unsigned)RD32(0x00117C74u), (int)RD32(0x00117C78u));

    ogp_log("LVAE_STRUCT @0x00117C00 (256B, u16):");
    for (off = 0; off < 256; off += 16)
    {
        uint32_t a = 0x00117C00u + (uint32_t)off;
        uint16_t h0 = *(volatile uint16_t *)(a + 0);
        uint16_t h1 = *(volatile uint16_t *)(a + 2);
        uint16_t h2 = *(volatile uint16_t *)(a + 4);
        uint16_t h3 = *(volatile uint16_t *)(a + 6);
        uint16_t h4 = *(volatile uint16_t *)(a + 8);
        uint16_t h5 = *(volatile uint16_t *)(a + 10);
        uint16_t h6 = *(volatile uint16_t *)(a + 12);
        uint16_t h7 = *(volatile uint16_t *)(a + 14);
        ogp_log("  +0x%02X: %04X %04X %04X %04X %04X %04X %04X %04X",
           off, (int)h0, (int)h1, (int)h2, (int)h3,
           (int)h4, (int)h5, (int)h6, (int)h7);
    }

    ogp_log("LVAE_ISO_STRUCT @0x00117854 (64B, u16):");
    for (off = 0; off < 64; off += 16)
    {
        uint32_t a = 0x00117854u + (uint32_t)off;
        uint16_t h0 = *(volatile uint16_t *)(a + 0);
        uint16_t h1 = *(volatile uint16_t *)(a + 2);
        uint16_t h2 = *(volatile uint16_t *)(a + 4);
        uint16_t h3 = *(volatile uint16_t *)(a + 6);
        uint16_t h4 = *(volatile uint16_t *)(a + 8);
        uint16_t h5 = *(volatile uint16_t *)(a + 10);
        uint16_t h6 = *(volatile uint16_t *)(a + 12);
        uint16_t h7 = *(volatile uint16_t *)(a + 14);
        ogp_log("  +0x%02X: %04X %04X %04X %04X %04X %04X %04X %04X",
           off, (int)h0, (int)h1, (int)h2, (int)h3,
           (int)h4, (int)h5, (int)h6, (int)h7);
    }
    ogp_log("---- end ----");
}

void ogp_dump_lvae_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE lvae/ae run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_dump_lvae();
    ogp_flush();
    NotifyBox(3000, "LVAE/AE probe written to\nML/LOGS/OGPROBE.LOG");
}

/* Open Gate 10-bit RAM probe (READ ONLY).
 *
 * Dumps the ROM Region 0..8 size table (0xE0A2ABCC..0xE0A2ABEC, where Region 3
 * = 127.31 MB and Region 4 = 77.33 MB) and the live Prima::MemoryNavigator RAM
 * state at 0x000088BC (128 bytes). Run once in 8-bit 4K and once in 10-bit
 * HDR PQ to see how Canon lays out Region 3/4 ranges at runtime.
 */
static void og_dump_og10_ram(void)
{
    int i;

    ogp_log("---- og10 ram probe ----");
    ogp_log("state: lv=%d movie=%d uhd=%d standby_lr=%d",
       lv, is_movie_mode(), video_mode_uhd, video_mode_standby_low_res);

    /* HDR PQ / bit depth is NOT visible through any ML variable, so the first
     * probe version could not tell an 8-bit run from a 10-bit run. Read Canon's
     * own OrcaDS context instead: the literal at 0xE018206C holds 0x000239F8,
     * the global the movie encoder initialises (see 0xE0181D48 / 0xE01811B8). */
    {
        static const uint32_t orca = 0x000239F8u;
        ogp_log("OrcaDS ctx @0x%08X (bits 0..31 of a 0x80 dump follow):", (unsigned)orca);
        {
            int k;
            for (k = 0; k < 8; k++)
            {
                uint32_t a = orca + (uint32_t)(k * 16);
                ogp_log("  +0x%02X: %08X %08X %08X %08X", k * 16,
                   (unsigned)RD32(a + 0), (unsigned)RD32(a + 4),
                   (unsigned)RD32(a + 8), (unsigned)RD32(a + 12));
            }
        }
    }

    /* Movie-recording properties around the standby setting: these change when
     * Canon switches recording quality (e.g. 4K HDR PQ 10-bit). */
    {
        static const struct { uint32_t id; const char *what; } mprops[] = {
            { 0x800000D6u, "movie rec quality A" },
            { 0x800000D9u, "movie rec quality B" },
            { 0x800000DAu, "movie rec quality C" },
            { 0x80050037u, "movie prop 0x80050037" },
            { 0x800000C7u, "PROP_MOVIE_MODE_DX" },
        };
        int k;
        void *ptr = 0;
        uint32_t len = 0;
        ogp_log("movie props (prop_get_value 0xE085B5FA):");
        for (k = 0; k < (int)(sizeof(mprops) / sizeof(mprops[0])); k++)
        {
            int val = 0;
            extern int prop_read_int(unsigned property, int *out);
            int len2 = prop_len_of(mprops[k].id);
            int ok = prop_read_int(mprops[k].id, &val);
            ogp_log("  0x%08X len=%d value=%d read=%s %s",
               (unsigned)mprops[k].id, len2, val, ok ? "ok" : "no", mprops[k].what);
        }
        (void)ptr; (void)len;
    }

    ogp_log("ROM region sizes @0xE0A2ABCC (R0..R8):");
    for (i = 0; i < 9; i++)
    {
        uint32_t a = 0xE0A2ABCCu + (uint32_t)(i * 4);
        uint32_t sz = RD32(a);
        ogp_log("  R%d @0x%08X = 0x%08X (%d KB)", i, (unsigned)a, (unsigned)sz, (int)(sz >> 10));
    }

    ogp_log("MemoryNavigator RAM @0x000088BC (128B, u32):");
    for (i = 0; i < 32; i += 4)
    {
        uint32_t a = 0x000088BCu + (uint32_t)(i * 4);
        ogp_log("  +0x%02X: %08X %08X %08X %08X",
           i * 4,
           (unsigned)RD32(a + 0), (unsigned)RD32(a + 4),
           (unsigned)RD32(a + 8), (unsigned)RD32(a + 12));
    }

    /* If the first word at 0x000088BC is a live RAM pointer, inspect its head. */
    {
        uint32_t p0 = RD32(0x000088BCu) & ~0x40000000u;
        if (p0 >= 0x00004000u && p0 < 0x3F000000u && (p0 & 3u) == 0u)
        {
            ogp_log("MemoryNavigator *0x000088BC -> 0x%08X (64B, u32):", (unsigned)p0);
            for (i = 0; i < 16; i += 4)
            {
                ogp_log("  +0x%02X: %08X %08X %08X %08X",
                   i * 4,
                   (unsigned)RD32(p0 + (uint32_t)(i * 4) + 0),
                   (unsigned)RD32(p0 + (uint32_t)(i * 4) + 4),
                   (unsigned)RD32(p0 + (uint32_t)(i * 4) + 8),
                   (unsigned)RD32(p0 + (uint32_t)(i * 4) + 12));
            }
        }
    }
    /* Dump MemoryNavigator sub-map entries {reg, ofs, sz, cnt} for e01 (YUV) and
     * e12 (RAW), plus any entry using Region 3 (reg==3) in m7, so we can safely
     * relocate one ring to Region 3 (127.31 MB) for Open Gate 10-bit. */
    {
        static const struct { const char *name; uint32_t ofs; } subs[10] = {
            { "m5",  0x02A8u }, { "m10", 0x0578u }, { "m4",  0x0848u },
            { "m1",  0x0B18u }, { "mM3", 0x0DE8u }, { "m2",  0x10B8u },
            { "m7",  0x1388u }, { "m8",  0x1658u }, { "m6",  0x1928u },
            { "m9",  0x1BF8u },
        };
        uint32_t m = RD32(0x000088BCu) & ~0x40000000u;
        uint32_t act = RD32(0x000088BCu + 8u);
        ogp_log("MemoryNavigator sub-maps (m=0x%08X active=%d):", (unsigned)m, (int)act);
        if (m >= 0x4000u && m < 0x3F000000u && (m & 3u) == 0u)
        {
            int s, idx, r3_cnt = 0;
            for (s = 0; s < 10; s++)
            {
                uint32_t e01 = m + subs[s].ofs + 0x01u * 16u;
                uint32_t e12 = m + subs[s].ofs + 0x12u * 16u;
                ogp_log("  %s e01=(r%d,0x%08X,0x%08X,x%d) e12=(r%d,0x%08X,0x%08X,x%d)",
                   subs[s].name,
                   (int)RD32(e01 + 0), (unsigned)RD32(e01 + 4),
                   (unsigned)RD32(e01 + 8), (int)RD32(e01 + 12),
                   (int)RD32(e12 + 0), (unsigned)RD32(e12 + 4),
                   (unsigned)RD32(e12 + 8), (int)RD32(e12 + 12));
            }
            ogp_log("  m7 entries using reg==3 or reg==4 (idx 0..44):");
            for (idx = 0; idx < 45; idx++)
            {
                uint32_t e = m + 0x1388u + (uint32_t)idx * 16u;
                uint32_t reg = RD32(e + 0), ofs = RD32(e + 4), sz = RD32(e + 8), cnt = RD32(e + 12);
                if (sz == 0u || cnt == 0u) continue;
                if (reg == 3u) r3_cnt++;
                if (reg == 3u || reg == 4u)
                    ogp_log("    m7[0x%02X] reg=%d ofs=0x%08X sz=0x%08X cnt=%d",
                       idx, (int)reg, (unsigned)ofs, (unsigned)sz, (int)cnt);
            }
            ogp_log("  m7 total entries using reg==3: %d", r3_cnt);
        }
    }

    ogp_log("---- end ----");
}

void ogp_dump_og10_ram_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogp_log("==== OGPROBE og10 ram run #%d  t=%d ms ====", ogp_runs_get() + 1, (int)get_ms_clock());
    og_dump_og10_ram();
    ogp_flush();
    NotifyBox(3000, "OG 10-bit RAM probe written to\nML/LOGS/OGPROBE.LOG");
}


/* Read-only 4K 50/60p live RAM probe: dumps active row/slot, CMOS & DIGIC blob
 * registers (scanning for 0xD2413064 / 0xD2412B04 / 0x0DA7182F), timing T0..T6,
 * MemoryNavigator active sub-map, and live enc pairs — zero patches, zero crashes. */
static void og_dump_hfr_ram(void)
{
    uint32_t row  = RD32(0x00016D1Cu);
    uint32_t slot = (row < 17u) ? RD32(0xE1393C9Cu + row * 4u) : 0xFFFFFFFFu;
    uint32_t cmos = RD32(0x00009384u);
    uint32_t dig  = RD32(0x00009388u);
    uint32_t m    = RD32(0x000088BCu);
    uint32_t act  = RD32(0x000088C4u);
    int i;

    ogp_log("---- 4K 50/60p RAM probe ----");
    ogp_log("state: lv=%d movie=%d res=%d fps=%d crop=%d row=%d slot=%d",
       lv, is_movie_mode(), video_mode_resolution, video_mode_fps, video_mode_crop,
       (unsigned)row, (unsigned)slot);
    ogp_log("sd: %08X %08X %08X %08X  t550=%08X t554=%08X",
       (unsigned)RD32(0x00016030u), (unsigned)RD32(0x00016034u),
       (unsigned)RD32(0x00016038u), (unsigned)RD32(0x0001603Cu),
       (unsigned)RD32(0x00107550u), (unsigned)RD32(0x00107554u));
    ogp_log("orbitram: v0=%08X v1=%08X  mnav=%08X active=%d",
       (unsigned)RD32(0x000226A0u), (unsigned)RD32(0x000226B0u),
       (unsigned)m, (unsigned)act);
    if (row < 17u)
    {
        uint32_t t0b = 0xE138D17Cu - 13u * 34u + row * 34u;
        uint32_t t2b = 0xE138D604u - 13u * 34u + row * 34u;
        uint32_t t3b = 0xE138D848u - 13u * 34u + row * 34u;
        uint32_t t4b = 0xE138DA8Cu - 13u * 34u + row * 34u;
        uint32_t t6b = 0xE138DF14u - 13u * 34u + row * 34u;
        ogp_log("timing row=%d:", (unsigned)row);
        ogp_log("  T0: %08X %08X %08X", (unsigned)RD32(t0b), (unsigned)RD32(t0b+4), (unsigned)RD32(t0b+8));
        ogp_log("  T2: %08X %08X %08X", (unsigned)RD32(t2b), (unsigned)RD32(t2b+4), (unsigned)RD32(t2b+8));
        ogp_log("  T3: %08X %08X %08X", (unsigned)RD32(t3b), (unsigned)RD32(t3b+4), (unsigned)RD32(t3b+8));
        ogp_log("  T4: %08X %08X %08X", (unsigned)RD32(t4b), (unsigned)RD32(t4b+4), (unsigned)RD32(t4b+8));
        ogp_log("  T6: %08X %08X %08X", (unsigned)RD32(t6b), (unsigned)RD32(t6b+4), (unsigned)RD32(t6b+8));
    }
    ogp_log("blobs: cmos=0x%08X dig=0x%08X", (unsigned)cmos, (unsigned)dig);
    if (cmos >= 0x40000000u && cmos < 0x50000000u)
    {
        ogp_log("  cmos +0x4388..+0x43BC:");
        for (i = 0; i < 14; i += 4)
            ogp_log("    +0x%04X: %08X %08X %08X %08X", 0x4388 + i*4,
               (unsigned)RD32(cmos + 0x4388u + (uint32_t)i*4u),
               (unsigned)RD32(cmos + 0x438Cu + (uint32_t)i*4u),
               (unsigned)RD32(cmos + 0x4390u + (uint32_t)i*4u),
               (unsigned)RD32(cmos + 0x4394u + (uint32_t)i*4u));
        /* Scan first 64KB of CMOS blob for 0x03690001 (873 quads = 3496 rows) or other row counts */
        int chits = 0;
        for (uint32_t o = 0; o < 0x10000u && chits < 12; o += 4u)
        {
            uint32_t v = RD32(cmos + o);
            if (v == 0x03690001u || v == 0x04050001u || (v & 0xFFFFu) == 0x0DA7u || (v >> 16) == 0x0DA7u)
            {
                ogp_log("  cmos hit +0x%04X = 0x%08X", (unsigned)o, (unsigned)v);
                chits++;
            }
        }
    }
    if (dig >= 0x40000000u && dig < 0x50000000u)
    {
        /* Scan first 32KB of DIGIC blob for ALL 0xD2413064 (readout HD) & 0xD2412B04/0C/10 & 0xD2412594/A4! */
        int dhits = 0;
        for (uint32_t o = 0; o < 0x8000u && dhits < 24; o += 4u)
        {
            uint32_t r = RD32(dig + o);
            if (r == 0xD2413064u || r == 0xD2412B04u || r == 0xD2412B0Cu ||
                r == 0xD2412B10u || r == 0xD2412594u || r == 0xD24125A4u)
            {
                ogp_log("  dig hit +0x%04X: reg=0x%08X val=0x%08X",
                   (unsigned)o, (unsigned)r, (unsigned)RD32(dig + o + 4u));
                dhits++;
            }
        }
    }
    ogp_log("---- end ----");
}

void ogp_dump_hfr_ram_run(void *priv, int delta)
{
    static int run_no = 0;
    (void)priv; (void)delta;
    ogp_log("==== OGPROBE 4K 50/60p RAM run #%d  t=%d ms ====", ++run_no, (int)get_ms_clock());
    og_dump_hfr_ram();
    ogp_flush();
    NotifyBox(3000, "4K 50/60p RAM probe written to\nML/LOGS/OGPROBE.LOG");
}


/* CRX / CRaw probe — decode verification for the lossless-MLV path.
 *
 * From analysis/R8_CRX_LOSSLESS_RE.md:
 *   CRX global = *(0x0002BEC4) ; table = *(global+0x28) ; record(id) = table + id*488
 *     mode(rec+0x1BF): 1 = codec A, 2 = codec B          (0 = not usable)
 *   EncSet(Id, params) @0xE088F66C, params+0x18 = frame address (u64)
 * This probe is READ-ONLY: it reports which ids are usable, their mode, and the
 * geometry/format bytes inside each record, so we can pick the id for 10-bit raw.
 */
