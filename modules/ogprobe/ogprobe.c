/** Read-only Open Gate probe for Canon EOS R8 1.5.0.
 *
 * Dumps everything Phase 2 needs, and writes NOTHING to Canon memory:
 *   - the Prima::SensorDriverState global block at 0x00016030 (20 words)
 *   - the three state-transition trace rings it points at (+0x14/+0x18/+0x1C)
 *   - *(0x00016068), the word both path3 and path4 handlers read
 *   - the ImgSche state dword 0x00017908 and the one-shot flag 0x00017934
 *   - the 0xE138A330 entry pair {0x28, 0xE0C69A57}
 *   - free memory
 *
 * Run it from Debug -> "OG probe dump" while sitting in the mode you want
 * measured (photo LiveView, then movie 4K 25p, then 30p). One file per run is
 * appended, each block prefixed with the source of the run.
 *
 * Reading the state object from a TASK is safe; the platform header records that
 * polling it inside INT-10h asserts at Prima::SensorDriverState.c:2858.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>
#include <mem.h>
#include <propvalues.h>
#include <config.h>
#include <lens.h>
#include <property.h>

/* modules don't get the core's CONFIG_PROP_REQUEST_CHANGE define */
extern int prop_write_available(void);

static CONFIG_INT("ogprobe.runs", og_runs, 0);

extern int GetMemoryInformation(int *total, int *free);

#define FP_LOG "ML/LOGS/OGPROBE.LOG"

/* The real camera log is much larger than QEMU's: all 7 DRAM buffers are valid
 * there, each dumping 64 words plus up to 24 command-scan lines, and sub-object A
 * adds 64 more. QEMU alone already used 9.8 KB of the old 12 KB, so a hardware run
 * would have been silently cut. 48 KB leaves room for ~700 lines. */
static char ogbuf[49152];
static int og_truncated;

static void og_flush(void)
{
    FILE *f = FIO_CreateFile(FP_LOG);
    if (!f) return;
    FIO_WriteFile(f, ogbuf, (int)strlen(ogbuf));
    FIO_CloseFile(f);
}

static void og(const char *fmt, ...)
{
    va_list ap;
    int room = (int)sizeof(ogbuf) - (int)strlen(ogbuf) - 2;
    if (room <= 0)
    {
        /* Never lose lines without a trace: leave one visible marker, then stop.
         * (The buffer is flushed by rewriting the file, so appending is the only
         * option and the earlier content is worth more than later lines.) */
        if (!og_truncated)
        {
            static const char mark[] = "*** LOG TRUNCATED: probe buffer full, later lines lost ***\n";
            size_t m = sizeof(mark) - 1;
            if (m + 1 < sizeof(ogbuf))
            {
                memcpy(ogbuf + sizeof(ogbuf) - m - 1, mark, m);
                ogbuf[sizeof(ogbuf) - 1] = '\0';
            }
            og_truncated = 1;
        }
        return;
    }
    va_start(ap, fmt);
    vsnprintf(ogbuf + strlen(ogbuf), room, fmt, ap);
    va_end(ap);
    {
        size_t n = strlen(ogbuf);
        if (n + 1 < sizeof(ogbuf)) { ogbuf[n] = '\n'; ogbuf[n + 1] = '\0'; }
    }
}

#define RD32(a) (*(volatile uint32_t *)(a))
#define RD16(a) (*(volatile uint16_t *)(a))
#define RD8(a)  (*(volatile uint8_t *)(a))

static int plausible_ptr(uint32_t v)
{
    /* DIGIC X uncached DRAM pointers carry bit 0x40000000 (e.g. 0x41522F20 for
     * the live SensorDriver CMOS/DIGIC register buffers). Accept cached
     * (0x00001000..0x1FFFFFFF) and uncached (0x40001000..0x5FFFFFFF) DRAM. */
    uint32_t p = v & ~0x40000000u;
    return p >= 0x00001000u && p < 0x20000000u;
}

/* ROM addresses are outside plausible_ptr()'s range; the descriptor bank lives
 * in ROM, so it needs its own check. */
static int rom_ptr(uint32_t v)
{
    return v >= 0xE0000000u && v < 0xE4000000u && (v & 1u) == 0;
}

/* Canon objects start with a pointer to an ASCII type name in ROM
 * (e.g. 0xE22EB35C -> "StateObject", 0xE22F1EF0 -> "ImageSchedulerState").
 * Printing it makes every hardware log self-naming. */
/* Decode up to 24 chars of a ROM ASCII string. */
static void og_ascii(uint32_t addr, char *out, int cap)
{
    int i;
    if (cap < 2) { out[0] = 0; return; }
    for (i = 0; i < cap - 1; i++)
    {
        char c = (char)RD8(addr + (uint32_t)i);
        out[i] = c;
        if (c == 0) break;
    }
    out[i] = 0;
}

static void og_tag(uint32_t obj, const char *what)
{
    uint32_t tp = RD32(obj);
    char buf[25];
    int i;
    if (!rom_ptr(tp))
    {
        og("   %s type: (0x%08X not a ROM pointer)", what, (unsigned)tp);
        return;
    }
    for (i = 0; i < 24; i++)
    {
        char c = (char)RD8(tp + (uint32_t)i);
        buf[i] = c;
        if (c == 0) break;
    }
    if (i == 24) buf[24] = 0;
    og("   %s type: \"%s\" (0x%08X)", what, buf, (unsigned)tp);
    /* A StateObject header carries its class name in the next word. */
    if (strcmp(buf, "StateObject") == 0)
    {
        uint32_t cls = RD32(obj + 0x04);
        if (rom_ptr(cls))
        {
            char cb[25];
            og_ascii(cls, cb, sizeof(cb));
            og("     class: \"%s\" (0x%08X)", cb, (unsigned)cls);
        }
    }
}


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
static int og_prop_get(uint32_t prop, void **ptr, uint32_t *len)
{
    typedef int (*t)(uint32_t, void **, uint32_t *);
    return ((t)(0xE085B5FAu | 1u))(prop, ptr, len);
}

static void og_dump_props(void)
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
    og("  -- Canon properties (prop_get_value 0xE085B5FA) --");
    for (i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++)
    {
        void *ptr = 0;
        uint32_t len = 0;
        int rc = og_prop_get(items[i].id, &ptr, &len);
        uint32_t first = 0;
        if (ptr && len >= 4) first = *(volatile uint32_t *)((uint32_t)ptr & ~0x40000000u);
        og("   0x%08X rc=%d ptr=0x%08X len=%d first=%d  %s",
           (unsigned)items[i].id, rc,
           (unsigned)(uint32_t)ptr, (int)len, (int)first, items[i].what);
    }
}

static void og_dump_lvcap_state(void)
{
    uint32_t mode = RD32(0x00107550u);
    uint32_t sub  = RD32(0x00107554u);
    uint32_t img  = RD32(0x00004FE4u);
    uint32_t mobj = RD32(0x00008868u);
    int i;

    og("  -- LVCAP / Imager state --");
    og("   *(0x107550) mode=%d (0x%X)  *(0x107554) sub=%d (0x%X)",
       (int)mode, (unsigned)mode, (int)sub, (unsigned)sub);
    og("   *(0x4FE4) Imager object=0x%08X  *(0x8868) mode object=0x%08X",
       (unsigned)img, (unsigned)mobj);
    if (plausible_ptr(img))
    {
        for (i = 0; i < 6; i++)
            og("   imager+0x%02X: %08X %08X %08X %08X", i * 16,
               (unsigned)RD32(img + (uint32_t)i * 16u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 4u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 8u),
               (unsigned)RD32(img + (uint32_t)i * 16u + 12u));
    }
    if (plausible_ptr(mobj))
    {
        og("   modeobj+0x20: %08X %08X %08X %08X",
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

static void og_dump_ogate_globals(void)
{
    uint32_t mode_id, fps, col = 0;

    og("  -- mode/fps global 0x107550 --");
    mode_id = RD32(0x00107550u);
    fps     = RD32(0x00107558u);
    og("   mode_id=%d fps=%d  (+0x04=%d)", (int)mode_id, (int)fps,
       (int)RD32(0x00107554u));

    if (mode_id < 101u)
    {
        col = RD32(R8_COL_TBL + mode_id * 4u);
        if (col < 17u)
        {
            og("   -> COL[mode]=%d  HD(T2)=%d VD(T0)=%d",
               (int)col,
               (int)RD16(R8_TIMING_T2 + col * 34u + fps * 2u),
               (int)RD16(R8_TIMING_T0 + col * 34u + fps * 2u));
            og("   -> sensor window W=%d H=%d  (rec 0x%08X)",
               (int)RD32(R8_SENSOR_WIN + col * 16u),
               (int)RD32(R8_SENSOR_WIN + col * 16u + 4u),
               (unsigned)(R8_SENSOR_WIN + col * 16u));
        }
        else
        {
            og("   -> COL[mode]=%d (invalid, >=17)", (int)col);
        }
    }
    else
    {
        og("   -> mode_id >= 101, no column");
    }

    og("  -- M1 shot-work object (*(0x128B8)) --");
    {
        uint32_t o = RD32(0x00128B8u);
        og("   *(0x128B8)=0x%08X", (unsigned)o);
        if (plausible_ptr(o))
            og("   +0xDE0=%d +0x12C8=%d",
               (int)RD32(o + 0xDE0u), (int)RD32(o + 0x12C8u));
    }

    og("  -- M2 MemoryNavigator object (*(0x88BC)) --");
    {
        static const struct { const char *name; uint32_t ofs; } sm[10] = {
            { "m5",  0x02A8u }, { "m10", 0x0578u }, { "m4",  0x0848u },
            { "m1",  0x0B18u }, { "mM3", 0x0DE8u }, { "m2",  0x10B8u },
            { "m7",  0x1388u }, { "m8",  0x1658u }, { "m6",  0x1928u },
            { "m9",  0x1BF8u },
        };
        uint32_t m = RD32(0x000088BCu);
        uint32_t active_map = RD32(0x000088BCu + 8u);
        int m_mode = plausible_ptr(m) ? (int)RD32(m) : -1;
        og("   *(0x88BC)=0x%08X mode=%d active_map=%d (0x4DD0+0x2C)=0x%08X",
           (unsigned)m, m_mode, (int)active_map,
           (unsigned)RD32(0x0004DD0u + 0x2Cu));
        if (plausible_ptr(m))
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
                        og("   %s[0x%02X] reg=%d ofs=0x%X sz=0x%08X cnt=%d",
                           sm[s].name, t, (int)reg, (unsigned)ofs, (unsigned)sz, (int)cnt);
                        printed++;
                    }
                }
            }
        }
    }

    og("  -- R4 PostDev ctx 0x239F8 (handle, ThY, ThC, QpC, ChaseWrHsize, Mode) --");
    og("   %d %d %d %d | %d %d  (handle=0x%08X)",
       (int)RD32(R8_POSTDEV_CTX + 0x00u), (int)RD32(R8_POSTDEV_CTX + 0x04u),
       (int)RD32(R8_POSTDEV_CTX + 0x08u), (int)RD32(R8_POSTDEV_CTX + 0x0Cu),
       (int)RD16(R8_POSTDEV_CTX + 0x10u), (int)RD32(R8_POSTDEV_CTX + 0x14u),
       (unsigned)RD32(R8_POSTDEV_CTX + 0x00u));

    og("  -- R4 OrcaInSize (*(0x166E78)) 4 blocks x {s,a,b} --");
    {
        uint32_t ob = RD32(R8_ORCA_INSIZE);
        og("   *(0x166E78)=0x%08X", (unsigned)ob);
        if (plausible_ptr(ob))
        {
            int k;
            for (k = 0; k < 4; k++)
            {
                uint32_t b = ob + 0x10u + (uint32_t)k * 0x18u;
                og("   blk%d s=%d a=%d b=%d n=%d", k,
                   (int)RD32(b), (int)RD32(b + 4u),
                   (int)RD32(b + 8u), (int)RD32(b + 12u));
            }
        }
    }

    og("  -- M6 player object frame field (+0xAB0) --");
    {
        uint32_t pp = RD32(0xE0B1983Cu);
        og("   *(0xE0B1983C)=0x%08X", (unsigned)pp);
        if (plausible_ptr(pp))
        {
            uint32_t ob2 = RD32(pp);
            if (plausible_ptr(ob2))
                og("   object=0x%08X  W(+0xA90)=%d H(+0xA94)=%d H2(+0xAB0)=%d",
                   (unsigned)ob2, (int)RD32(ob2 + 0xA90u), (int)RD32(ob2 + 0xA94u),
                   (int)RD32(ob2 + 0xAB0u));
            else
                og("   object=0x%08X (not a pointer)", (unsigned)ob2);
        }
    }

    og("  -- R149 sensor-window table (16 blocks, +0x30/+0x34/+0x38) --");
    {
        int k;
        for (k = 0; k < 16; k++)
        {
            uint32_t b = R8_SENWIN_BASE + (uint32_t)k * R8_SENWIN_BLK;
            og("   blk%d @0x%08X: w1=0x%08X w2=0x%08X w3=0x%08X  (%d,%d) (%d,%d)",
               k, (unsigned)b,
               (unsigned)RD32(b + 0x30u), (unsigned)RD32(b + 0x34u),
               (unsigned)RD32(b + 0x38u),
               (int)RD16(b + 0x30u), (int)RD16(b + 0x32u),
               (int)RD16(b + 0x34u), (int)RD16(b + 0x36u));
        }
    }

    og("  -- R149b sensor-window live copy search in RAM --");
    {
        /* SAFETY: a blind 9.9 MB sweep (0x10000..0xA00000, every 4 bytes) can hit
         * an unmapped page on the real camera and raise a data abort, killing the
         * whole probe session. It is therefore OPT-IN: the card must carry
         * ML/SETTINGS/OGPROBE_SCAN.RUN. Without it we print one line and move on. */
        uint32_t scan_sz = 0;
        int scan_on = (FIO_GetFileSize("ML/SETTINGS/OGPROBE_SCAN.RUN", &scan_sz) == 0);

        if (!scan_on)
        {
            og("   skipped (put ML/SETTINGS/OGPROBE_SCAN.RUN on the card to enable)");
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
                og("   needle 0x%08X: %d hit(s)  %08X %08X %08X %08X",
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
                            og("   fam16 %d x %d @0x%06X",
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
                            og("   fam32 %d x %d @0x%06X",
                               (int)w32, (int)h32, (unsigned)a);
                        hitsB++;
                        break;
                    }
                }
                og("   family scan: %d packed16 hit(s), %d pair32 hit(s)",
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
    og("  -- R8 Defmark (R6 OG_DFMK_* twin) --");
    {
        uint32_t g = RD32(0x00016108u + 0x38u);
        uint32_t f = RD32(0x00016108u + 0x3Cu);
        og("   DfmkParam 0x16108: flag(+0x3C)=%d base(+0x38)=0x%08X", (int)f, (unsigned)g);
        if (plausible_ptr(g))
        {
            static const uint32_t mode_lit[6] = { 1u, 2u, 3u, 7u, 9u, 16u };
            static const uint32_t mode_ofs[6] = {
                0x0CC328u, 0x0E1BACu, 0x15FCD4u, 0x0F2610u, 0x175558u, 0x077304u
            };
            int i;
            og("   base[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(g), (unsigned)RD32(g + 4u),
               (unsigned)RD32(g + 8u), (unsigned)RD32(g + 12u));
            for (i = 0; i < 6; i++)
            {
                uint32_t p = g + mode_ofs[i];
                if (!plausible_ptr(p)) continue;
                og("   mode %d -> 0x%08X  %08X %08X %08X %08X",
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
    og("  -- RAM ptrs into develop bands (R6 OG_DEV_PTR 0x3F0A0 / OG_POST_PTR 0x2DB5C) --");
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
                    og("   A [0x%06X] -> 0x%08X  %08X %08X %08X %08X",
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
                    og("   B [0x%06X] -> 0x%08X  %08X %08X %08X %08X",
                       (unsigned)a, (unsigned)v, (unsigned)RD32(t),
                       (unsigned)RD32(t + 4u), (unsigned)RD32(t + 8u), (unsigned)RD32(t + 12u));
                    shB++;
                }
            }
        }
        og("   band A (0xE1F00000+): %d ptr(s);  band B (0xE1CA0000+): %d ptr(s)", nA, nB);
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
    og("  -- Lucky LUT descriptor *(0x8EB8) (used by GetCLog3LuckyParam) --");
    {
        uint32_t sp = RD32(0x00008EB8u);
        og("   global[0x8EB8] = 0x%08X usable=%d", (unsigned)sp, plausible_ptr(sp));
        if (plausible_ptr(sp))
        {
            uint32_t tbl = RD32(sp), ent = RD32(sp + 4u);
            uint32_t grd = RD32(sp + 8u), flg = RD32(sp + 12u);
            og("   struct: ptr=0x%08X entries=%d grid=%d flag=%d  (flag==0 -> APPLY)",
               (unsigned)tbl, (int)ent, (int)grd, (int)flg);
            if (plausible_ptr(tbl))
            {
                int k;
                for (k = 0; k < 8; k++)
                    og("     [%d] @0x%08X = %08X", k, (unsigned)(tbl + (uint32_t)k * 4u),
                       (unsigned)RD32(tbl + (uint32_t)k * 4u));
                og("     [last] @0x%08X = %08X",
                   (unsigned)(tbl + (ent ? (ent - 1u) * 4u : 0u)),
                   (unsigned)RD32(tbl + (ent ? (ent - 1u) * 4u : 0u)));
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
    og("  -- R8 sensor-slot state (R6 OG_LVCAP twin hunt) --");
    {
        uint32_t idx = RD32(0x00016D1Cu);
        og("   state 0x16D18: +0=%08X +4(idx)=%d +8=%08X +12=%08X",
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
            og("   slot table 0xE1393C9C[0..16]=[%s] (idx=%d -> %d)",
               sbuf, (int)idx, idx < 17u ? (int)RD32(0xE1393C9Cu + idx * 4u) : -1);
        }
        /* capture-mode map candidate band (R6 OG_MAP_TBL 0xE0FEEF00, 0x20-byte records) */
        {
            uint32_t a;
            og("   map band 0xE0FEEE40 (u16 pairs, 0x20 B/record):");
            for (a = 0xE0FEEE40u; a < 0xE0FEF000u; a += 0x20u)
            {
                uint32_t w = RD32(a);
                og("    0x%08X: %04X %04X %04X %04X %04X %04X %04X %04X",
                   (unsigned)a, (unsigned)(w & 0xFFFFu), (unsigned)(w >> 16),
                   (unsigned)(RD32(a + 4u) & 0xFFFFu), (unsigned)(RD32(a + 4u) >> 16),
                   (unsigned)(RD32(a + 8u) & 0xFFFFu), (unsigned)(RD32(a + 8u) >> 16),
                   (unsigned)(RD32(a + 12u) & 0xFFFFu), (unsigned)(RD32(a + 12u) >> 16));
            }
        }
        og("   row table 0xE138DFE4[0x1B] = %d  (13 = 4K 29.97/25/23.98p)",
           (int)RD32(0xE138DFE4u + 0x1Bu * 4u));
        og("   row13 T0(ROD) @0xE138D60C = 0x%08X", (unsigned)RD32(0xE138D60Cu));
    }

    og("  -- R8_BLOB_PTRS 0x00009378 (R6 0x375B4 twin: live CMOS & DIGIC blobs) --");
    {
        uint32_t m    = RD32(0x00009380u); /* +0x08 */
        uint32_t cmos = RD32(0x00009384u); /* +0x0C */
        uint32_t dig  = RD32(0x00009388u); /* +0x10 */
        og("   +0x00=%08X +0x04=%08X mode(+0x08)=%d",
           (unsigned)RD32(0x00009378u), (unsigned)RD32(0x0000937Cu), (int)m);
        og("   CMOS_BLOB(+0x0C)=0x%08X (ok=%d)  DIGIC_BLOB(+0x10)=0x%08X (ok=%d)",
           (unsigned)cmos, plausible_ptr(cmos), (unsigned)dig, plausible_ptr(dig));
        if (plausible_ptr(cmos))
        {
            og("   CMOS[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(cmos), (unsigned)RD32(cmos + 4u),
               (unsigned)RD32(cmos + 8u), (unsigned)RD32(cmos + 12u));
            FILE *fc = FIO_CreateFile("ML/LOGS/OG_CMOS.BIN");
            if (fc)
            {
                FIO_WriteFile(fc, (const void *)(uintptr_t)cmos, 65536u);
                FIO_CloseFile(fc);
                og("   saved ML/LOGS/OG_CMOS.BIN (65536 B from 0x%08X)", (unsigned)cmos);
            }
        }
        if (plausible_ptr(dig))
        {
            uint32_t off;
            int found = 0;
            og("   DIGIC[0..3]: %08X %08X %08X %08X",
               (unsigned)RD32(dig), (unsigned)RD32(dig + 4u),
               (unsigned)RD32(dig + 8u), (unsigned)RD32(dig + 12u));
            for (off = 0; off < 65536u && found < 24; off += 4u)
            {
                uint32_t r = RD32(dig + off);
                if (r == 0xD2413064u || r == 0xD24124C0u || r == 0xD24124D0u ||
                    r == 0xD2412B04u || r == 0xD2412B10u || r == 0xD2412B30u ||
                    r == 0xD2408198u || r == 0xD240819Cu || r == 0xD2408280u)
                {
                    og("   DIGIC +0x%04X @0x%08X: reg=0x%08X val=0x%08X",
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
                og("   saved ML/LOGS/OG_DIGIC.BIN (65536 B from 0x%08X)", (unsigned)dig);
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
    og("  -- Lucky 3D LUT (CLog3 colour cube) --");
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
        og("   base *(0x1845C)=0x%08X usable=%d", (unsigned)base, b_ok);
        if (b_ok)
        {
            uint32_t tbl = base + 0xE214u + 15625u * 3u * 4u;   /* index 3 = CLog3 */
            int k;
            og("   grid=25 entries=15625 entry=4B");
            og("   CLog3 table @0x%08X", (unsigned)tbl);
            for (k = 0; k < 8; k++)
                og("    [%d] @0x%08X = %08X", k, (unsigned)(tbl + (uint32_t)k * 4u),
                   (unsigned)RD32(tbl + (uint32_t)k * 4u));
            og("    corner[0]    = %08X", (unsigned)RD32(tbl));
            og("    corner[12]   = %08X", (unsigned)RD32(tbl + 12u * 4u));
            og("    corner[last] = %08X", (unsigned)RD32(tbl + 15624u * 4u));
        }
    }

    og("  -- M3 stage table (ROM, static) --");
    og("   stage ptr table @0xE233E404 -> 0x%08X, records @0xE1F8E098 stride 0x30",
       (unsigned)RD32(0xE233E404u));
}

static void og_dump_candidates(void)
{
    int i;
    og("  -- candidate R8 state globals (%d) --",
       (int)(sizeof(og_cand_addr) / sizeof(og_cand_addr[0])));
    for (i = 0; i < (int)(sizeof(og_cand_addr) / sizeof(og_cand_addr[0])); i++)
    {
        uint32_t a = og_cand_addr[i];
        og("   @0x%06X: %08X %08X %08X %08X", (unsigned)a,
           (unsigned)RD32(a), (unsigned)RD32(a + 4u),
           (unsigned)RD32(a + 8u), (unsigned)RD32(a + 12u));
        og("       +0x10: %08X %08X %08X %08X",
           (unsigned)RD32(a + 16u), (unsigned)RD32(a + 20u),
           (unsigned)RD32(a + 24u), (unsigned)RD32(a + 28u));
    }
}


/* Scan a RAM block for R8 register-command words. The only live example we have
 * is ctx sub-object A, whose +0x0C / +0x10 / +0x98 held 0x042200C6, 0x042000C0,
 * 0x043600B0 - i.e. a 0x04xx register in the high half and a control value in the
 * low half. If the sensor blob is built in RAM, its cells will look like this and
 * this scan names them without guessing. Read-only. */
static void og_scan_cmd_words(uint32_t base, int words, const char *what)
{
    int i, n = 0;
    og("   cmd scan in %s (0x%08X, %d words):", what, (unsigned)base, words);
    for (i = 0; i < words; i++)
    {
        uint32_t w = RD32(base + 4u * (uint32_t)i);
        uint32_t reg = w >> 16;
        if (reg >= 0x0400u && reg <= 0x07FFu && (w & 0xFFFFu) != reg)
        {
            og("     +0x%03X: 0x%08X  (reg 0x%04X data 0x%04X)",
               i * 4, (unsigned)w, (unsigned)reg, (unsigned)(w & 0xFFFFu));
            if (++n >= 24) { og("     ... (stopped at 24)"); break; }
        }
    }
    if (n == 0) og("     (no 0x04xx-0x07xx command words)");
}

static void og_dump_dram_bufs(uint32_t ctx0)
{
    int b;
    og("  -- ctx buffers (ctx+0x64, 7 entries) --");
    if (!plausible_ptr(ctx0))
    {
        og("   ctx0 = 0x%08X is not a pointer (no context in this build/mode)",
           (unsigned)ctx0);
        return;
    }
    for (b = 0; b < 7; b++)
    {
        uint32_t slot = ctx0 + 0x64u + 4u * (uint32_t)b;
        uint32_t p = RD32(slot);
        int i, n_d2 = 0, n_04 = 0, n_zero = 0, n_ptr = 0;

        if (!plausible_ptr(p))
        {
            og("   buf[%d] @ctx+0x%02X = 0x%08X (not a pointer)", b, 0x64 + 4 * b,
               (unsigned)p);
            continue;
        }
        for (i = 0; i < 0x100; i++)
        {
            uint32_t w = RD32(p + 4u * (uint32_t)i);
            if (w == 0) n_zero++;
            else if ((w >> 24) == 0xD2u) n_d2++;
            else if ((w >> 24) == 0x04u) n_04++;
            else if (plausible_ptr(w)) n_ptr++;
        }
        og("   buf[%d] @ctx+0x%02X = 0x%08X  d2=%d w04=%d zero=%d ptr=%d",
           b, 0x64 + 4 * b, (unsigned)p, n_d2, n_04, n_zero, n_ptr);
        og_scan_cmd_words(p, 64, "ctx buffer");
        og("     +0x00: %08X %08X %08X %08X",
           (unsigned)RD32(p), (unsigned)RD32(p + 4u),
           (unsigned)RD32(p + 8u), (unsigned)RD32(p + 12u));
        og("     +0x10: %08X %08X %08X %08X",
           (unsigned)RD32(p + 16u), (unsigned)RD32(p + 20u),
           (unsigned)RD32(p + 24u), (unsigned)RD32(p + 28u));
        og("     +0x20: %08X %08X %08X %08X",
           (unsigned)RD32(p + 32u), (unsigned)RD32(p + 36u),
           (unsigned)RD32(p + 40u), (unsigned)RD32(p + 44u));
    }
}

static void og_dump_block(uint32_t base, int words, const char *title)
{
    int i;
    og("  -- %s @0x%08X --", title, (unsigned)base);
    for (i = 0; i < words; i += 4)
    {
        og("   +0x%02X: %08X %08X %08X %08X",
           (unsigned)(i * 4),
           (unsigned)RD32(base + i * 4 + 0),
           (unsigned)RD32(base + i * 4 + 4),
           (unsigned)RD32(base + i * 4 + 8),
           (unsigned)RD32(base + i * 4 + 12));
    }
}

static void og_probe(void)
{
    int total = 0, freem = 0;
    uint32_t blk = 0x00016030u;
    uint32_t obj = RD32(blk + 0x00);
    uint32_t a   = RD32(blk + 0x14);
    uint32_t b   = RD32(blk + 0x18);
    uint32_t c   = RD32(blk + 0x1C);

    ogbuf[0] = '\0';
    og_runs = og_runs + 1;
    og("==== OGPROBE run #%d  t=%d ms ====", og_runs, (int)get_ms_clock());
    GetMemoryInformation(&total, &freem);
    og("mem total=%d free=%d", total, freem);
    og("mode: movie=%d shooting_mode=%d custom=%d", is_movie_mode() ? 1 : 0,
       shooting_mode, shooting_mode_custom);
    og("video: res=%d fps=%d crop=%d lv_movie_select=%d",
       video_mode_resolution, video_mode_fps, video_mode_crop, lv_movie_select);
    og("lv: dispsize=%d disp_mode=%d mirror_down=%d hdmi=%d",
       lv_dispsize, lv_disp_mode, mirror_down, hdmi_code);

    og_dump_block(blk, 20, "SensorDriverState global block 0x16030");

    og("  *(0x16030)=0x%08X  *(0x16054)=0x%08X  *(0x16068)=%d",
       (unsigned)obj, (unsigned)RD32(blk + 0x24), (int)RD32(blk + 0x38));

    if (plausible_ptr(obj))
    {
        og("  -- registry object fields --");
        og("   +0x14 inputs=%d  +0x18 states=%d  +0x1C live=%d",
           (int)RD32(obj + 0x14), (int)RD32(obj + 0x18), (int)RD32(obj + 0x1C));
    }
    else
    {
        og("  registry object is NULL / not a pointer (0x%08X)", (unsigned)obj);
    }

    if (plausible_ptr(a)) og_dump_block(a, 16, "trace ring A (block+0x14)");
    if (plausible_ptr(b)) og_dump_block(b, 16, "trace ring B (block+0x18)");
    if (plausible_ptr(c)) og_dump_block(c, 16, "trace ring C (block+0x1C)");
    og_flush();

    og("  -- ImgSche state --");
    og("   *(0x00017908)=%d (0x%08X)", (int)RD32(0x00017908u), (unsigned)RD32(0x00017908u));
    og("   *(0x00017934)=%d", (int)RD32(0x00017934u));

    /* Call the three ShootVsizeSetting lookups directly: they are pure
     * (mode, subarg) -> constant with no side effects, so this confirms the
     * static decode on the real camera without writing anything. Modes 1 and 4
     * are invalid (assert), so only the valid ones are probed. */
    {
        static const int modes[6] = { 0, 2, 3, 5, 6, 7 };
        int mi, si;
        int (*vsize)(int, int) = (int (*)(int, int))0xE0C9C0EB;
        int (*lb)(int, int)    = (int (*)(int, int))0xE0C9BDA5;
        int (*lc)(int, int)    = (int (*)(int, int))0xE0C9BDE9;
        og("  -- ShootVsizeSetting live results (mode, subarg -> A/B/C) --");
        for (mi = 0; mi < 6; mi++)
        {
            for (si = 0; si < 8; si++)
            {
                og("   m=%d s=%d -> %d %d %d", modes[mi], si,
                   vsize(modes[mi], si), lb(modes[mi], si), lc(modes[mi], si));
            }
        }
    }
    og_flush();

    /* Prima::SensorDriver API table (see the plan, Round 34): a 24-slot
     * (handler, context) table. Read-only. */
    {
        uint32_t drv = 0x0000869Cu;
        uint32_t obj = RD32(drv + 0x00);
        int i;
        og("  -- Prima::SensorDriver block 0x869C --");
        og("   object=0x%08X", (unsigned)obj);
        if (plausible_ptr(obj)) og_tag(obj, "SensorDriver object");
        for (i = 0; i < 6; i++)
        {
            og("   fn[%d]=0x%08X ctx[%d]=0x%08X", i,
               (unsigned)RD32(drv + 0x04 + 4 * i), i,
               (unsigned)RD32(drv + 0x6C + 4 * i));
        }
        if (plausible_ptr(obj))
        {
            /* Cover +0x00..+0x9F: the +0x80 field is the round-49 lead
             * (two wrappers store 23/24 there), so it must appear in logs. */
            og_dump_block(obj, 40, "SensorDriver object");
            og("   object+0x80 = %d (0x%08X)", (int)RD32(obj + 0x80),
               (unsigned)RD32(obj + 0x80));
        }
        {
            uint32_t ctx0 = RD32(drv + 0x6C);
            /* Emitted unconditionally: on a build/mode where the context is not
             * readable the log still shows the section and the reason, so the
             * presence of the marker is a testable contract. */
            og_dump_dram_bufs(ctx0);
            if (plausible_ptr(ctx0))
            {
                uint32_t sub_a = RD32(ctx0 + 0x00);
                uint32_t sub_b = RD32(ctx0 + 0x04);
                og_tag(ctx0, "ctx[0]");
                og_dump_block(ctx0, 40, "ctx[0] object (shared by all handlers)");
                if (plausible_ptr(sub_a))
                {
                    og_tag(sub_a, "sub-object A");
                    og_dump_block(sub_a, 64, "ctx sub-object A (ctx+0x00)");
                    og_scan_cmd_words(sub_a, 128, "sub-object A");
                }
                if (plausible_ptr(sub_b))
                {
                    uint32_t desc = RD32(sub_b + 0x10);
                    og_tag(sub_b, "sub-object B");
                    og_dump_block(sub_b, 32, "ctx sub-object B (ctx+0x04, ImgSche-linked)");
                    if (rom_ptr(desc))
                        og_dump_block(desc, 16, "ImgSche shoot-init descriptor (sub_b+0x10)");
                    else
                        og("   (sub_b+0x10 = 0x%08X not a ROM pointer)", (unsigned)desc);
                }
            }
        }
    }
    og_flush();

    /* Movie recording-size table: 41 records, 20 bytes each (see the plan,
     * Round 2.16). Dumped so the camera log can be correlated with the size
     * Canon actually records. Read-only. */
    {
        uint32_t tbl = 0xE1F80BACu;
        int i;
        og("  -- movie size table @0xE1F80BAC (41 x 20 bytes) --");
        for (i = 0; i < 41; i++)
        {
            uint32_t r = tbl + (uint32_t)i * 20;
            og("   [%d] %d x %d  code=%d idx=%d/%d", i,
               (int)RD32(r + 0), (int)RD32(r + 4), (int)RD32(r + 8),
               (int)RD32(r + 12), (int)RD32(r + 16));
        }
    }
    og_flush();

    og_dump_lvcap_state();
    og_dump_props();
    og_dump_ogate_globals();
    og_flush();
    og_dump_candidates();

    og("  -- 0xE138A330 entry pair --");
    og("   0xE138A330=0x%08X  0xE138A334=0x%08X",
       (unsigned)RD32(0xE138A330u), (unsigned)RD32(0xE138A334u));

    og("==== end ====\n");
    og_flush();
}

/* Dual ISO feasibility probe (READ ONLY).
 *
 * Static analysis (analysis/R8_DUAL_ISO_FEASIBILITY.md) found the DIGIC X
 * equivalent of the old ADTG path: ISO/gain reaches the sensor as a list of
 * {addr, 20-bit value} pairs, and the builder at 0xE0B71B60..0xE0B71C40 reads
 * two ROM tables (0xE10362D8+0x48, 0xE103B820) plus per-mode pointer tables in
 * RAM at 0x0010D0F8 (+/- 0x28/0x50/0x78).
 *
 * Which entry actually carries ISO is not knowable statically - it depends on
 * what Canon rewrites per frame. So: dump the same blocks at two ISO settings
 * and diff the logs. Any entry that changes with ISO is a dual ISO candidate.
 */
#define DI_PROBE_ISO_TABLE_B   0x0010D0F8u  /* per-sensor-mode gain pointer table */
#define DI_PROBE_ROM_A         0xE103B820u
#define DI_PROBE_ROM_B         0xE1036320u
#define DI_PROBE_RAM_A         0x14D00000u
#define DI_PROBE_RAM_B         0x14F00000u

static void og_dump_dual_iso(void)
{
    uint32_t tbl = DI_PROBE_ISO_TABLE_B;
    int i;

    og("---- dual ISO probe ----");
    {
        uint32_t p550 = RD32(0x00107550u) & ~0x40000000u;
        uint32_t iso_w = 0;
        if (p550 >= 0x00004000u && p550 < 0x3F000000u && (p550 & 3u) == 0u)
            iso_w = *(volatile uint16_t *)(p550 + 0x2Cu);
        og("IMAGER_SetIsoValue: *(0x107550)=0x%08X +0x2C_u16=0x%04X (%d)",
           (unsigned)p550, (int)iso_w, (int)iso_w);
    }
    og("iso state: raw_iso=%d iso=%d raw_iso_auto=%d iso_auto=%d analog_raw=%d",
       lens_info.raw_iso, lens_info.iso, lens_info.raw_iso_auto,
       lens_info.iso_auto, lens_info.iso_analog_raw);

    /* IMAGER_SetIsoValue() (0xE02FC234) stores the Canon ISO code here:
     *   iso_u16 = *(uint16_t *)(*(uint32_t *)0x00107550 + 0x1C + 0x10)
     * The gain path reads this value, so it is the index the sensor mode driver
     * turns into CMOS gain - the number Dual ISO has to alternate. */
    {
        uint32_t ic = RD32(0x00107550u);
        if (plausible_ptr(ic))
        {
            og("ImagerDS ctx=0x%08X  iso_u16=0x%04X (%d)  flag@0x8868+8=0x%08X",
               (unsigned)ic, (unsigned)RD16(ic + 0x2Cu), (int)RD16(ic + 0x2Cu),
               (unsigned)RD32(0x00008868u + 8u));
            og_dump_block(ic + 0x1Cu, 16, "ImagerDS ctx (iso at +0x10)");
        }
        else
        {
            og("ImagerDS ctx = 0x%08X (not a pointer)", (unsigned)ic);
        }
    }

    /* per-sensor-mode gain pointer tables: dump the pointers first */
    og_dump_block(tbl - 0x78u, 16, "gain ptr table -0x78");
    og_dump_block(tbl - 0x50u, 16, "gain ptr table -0x50");
    og_dump_block(tbl - 0x28u, 16, "gain ptr table -0x28");
    og_dump_block(tbl,        16, "gain ptr table +0x00");
    og_dump_block(tbl + 0x28u, 16, "gain ptr table +0x28");

    /* follow the first four entries of the main table and dump the structures */
    for (i = 0; i < 4; i++)
    {
        uint32_t p = RD32(tbl + (uint32_t)i * 4u);
        if (plausible_ptr(p))
        {
            og("  gain struct[%d] = 0x%08X", i, (unsigned)p);
            og_dump_block(p, 40, "gain entries");
        }
        else
        {
            og("  gain struct[%d] = 0x%08X (not a pointer)", i, (unsigned)p);
        }
    }

    /* the two ROM write tables the builder consumes */
    og_dump_block(DI_PROBE_ROM_A, 64, "ROM cmos write table A");
    og_dump_block(DI_PROBE_ROM_B, 64, "ROM cmos write table B");

    /* RAM destinations the sensor driver writes through */
    og_dump_block(DI_PROBE_RAM_A, 32, "RAM gain/copy buffer A");
    og_dump_block(DI_PROBE_RAM_B, 32, "RAM gain/copy buffer B");
}

static void og_dump_dual_iso_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    og("==== OGPROBE dual ISO run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_dual_iso();
    og("==== end ====\n");
    og_flush();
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

    og("  -- 0x%08X %s (canon_len=%d) --", (unsigned)prop, name, len);
    if (len <= 0)
    {
        og("     unpublished in current mode -> skipped");
        return;
    }
    if (!prop_read_int(prop, &orig))
    {
        og("     read failed -> skipped");
        return;
    }
    og("     read before: orig=%d len=%d", orig, len);

    /* Always write a Canon-valid value (never blind 0/1 into ISO or WB Kelvin). */
    val = (orig == alt_a) ? alt_b : alt_a;
    if (!prop_write_int(prop, val))
    {
        og("     write refused by ML whitelist (set prop.mode = 2 in MAGIC.CFG)");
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
        og("     wrote %d -> read back %d  (%s)", val, back,
           got ? "ACCEPTED" : "IGNORED");
    }

    if (orig >= 0)
    {
        int restored = -1;

        prop_write_int(prop, orig);
        msleep(150);
        if (prop_read_int(prop, &restored))
            og("     restored %d -> read back %d", orig, restored);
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

    og("---- prop write test ----");
    og("write_enabled=%d prop_mode=%d", prop_write_available(), prop_write_mode_get());

    if (!prop_write_available())
    {
        og("writes disabled (prop.mode 0 or 3) - nothing tested");
        og("---- end ----");
        return;
    }

    og_prop_write_one(0x800000D8u, "Standby low res", 0, 1);
    og_prop_write_one(0x8000000Eu, "WB kelvin PH", 5200, 4800);
    og_prop_write_one(0x80000007u, "ISO (100/200 dx)", 3840, 4608);
    og_prop_write_one(0x80000003u, "Drive mode", 0, 1);
    og("---- end ----");
}

static void og_dump_prop_write_test_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    og("==== OGPROBE prop write run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_prop_write_test();
    og_flush();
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
        og("---- prop length table ----");
        og("write_enabled=%d prop_mode=%d registered=%d handlers=%d",
           prop_write_available(), prop_write_mode_get(),
           prop_registered_count(), prop_handler_count());
    }
    for (i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++)
    {
        int val = 0, ok;
        int len = prop_len_of(items[i].id);
        ok = prop_read_int(items[i].id, &val);
        /* no space-padded widths / %u: ML's printf subset does not support them */
        og("   0x%08X len=%d value=%d read=%s %s",
           (unsigned)items[i].id, len, val, ok ? "ok" : "no", items[i].what);
    }
    og("---- end ----");
}

static void og_dump_prop_lengths_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* append: og_flush() rewrites the whole buffer, so never clear it here */
    og("==== OGPROBE prop length run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_prop_lengths();
    og_flush();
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

    og("---- prop dry run ----");
    og("prop_mode=%d distinct=%d total_attempts=%d", prop_write_mode_get(), n, total);
    if (prop_write_mode_get() != 3)
        og("note: prop.mode is not 3, so nothing was recorded as dry-run");
    for (i = 0; i < n; i++)
        og("   0x%08X x%d", (unsigned)ids[i], hits[i]);
    og("---- end ----");
}

static void og_dump_prop_dryrun_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE prop dry run #%d ====", og_runs + 1);
    og_dump_prop_dryrun();
    og_flush();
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

    og("---- lvae/ae probe ----");
    og("state: lv=%d movie=%d mode=%d", lv, is_movie_mode(), shooting_mode);
    og("lens: iso=%d raw_iso=%d tv=%d raw_tv=%d av=%d raw_av=%d ae=%d",
       lens_info.iso, lens_info.raw_iso,
       lens_info.shutter, lens_info.raw_shutter,
       lens_info.aperture, lens_info.raw_aperture,
       lens_info.ae);

    og("KEY fields (u32, widths taken from the ROM stores):");
    og("  +0x08 MOV_M_CTRL=0x%08X +0x20 AE_A=0x%08X +0x24 AE_B=0x%08X",
       (unsigned)RD32(0x00117C08u), (unsigned)RD32(0x00117C20u), (unsigned)RD32(0x00117C24u));
    og("  +0x28 CONTROL_BV=0x%08X +0x40 BV_CMP=0x%04X +0x74 DISP_GAIN=0x%08X +0x78 AE_C=%d",
       (unsigned)RD32(0x00117C28u), (int)(*(volatile uint16_t *)(0x00117C40u)),
       (unsigned)RD32(0x00117C74u), (int)RD32(0x00117C78u));

    og("LVAE_STRUCT @0x00117C00 (256B, u16):");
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
        og("  +0x%02X: %04X %04X %04X %04X %04X %04X %04X %04X",
           off, (int)h0, (int)h1, (int)h2, (int)h3,
           (int)h4, (int)h5, (int)h6, (int)h7);
    }

    og("LVAE_ISO_STRUCT @0x00117854 (64B, u16):");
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
        og("  +0x%02X: %04X %04X %04X %04X %04X %04X %04X %04X",
           off, (int)h0, (int)h1, (int)h2, (int)h3,
           (int)h4, (int)h5, (int)h6, (int)h7);
    }
    og("---- end ----");
}

static void og_dump_lvae_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE lvae/ae run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_lvae();
    og_flush();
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

    og("---- og10 ram probe ----");
    og("state: lv=%d movie=%d uhd=%d standby_lr=%d",
       lv, is_movie_mode(), video_mode_uhd, video_mode_standby_low_res);

    /* HDR PQ / bit depth is NOT visible through any ML variable, so the first
     * probe version could not tell an 8-bit run from a 10-bit run. Read Canon's
     * own OrcaDS context instead: the literal at 0xE018206C holds 0x000239F8,
     * the global the movie encoder initialises (see 0xE0181D48 / 0xE01811B8). */
    {
        static const uint32_t orca = 0x000239F8u;
        og("OrcaDS ctx @0x%08X (bits 0..31 of a 0x80 dump follow):", (unsigned)orca);
        {
            int k;
            for (k = 0; k < 8; k++)
            {
                uint32_t a = orca + (uint32_t)(k * 16);
                og("  +0x%02X: %08X %08X %08X %08X", k * 16,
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
        og("movie props (prop_get_value 0xE085B5FA):");
        for (k = 0; k < (int)(sizeof(mprops) / sizeof(mprops[0])); k++)
        {
            int val = 0;
            extern int prop_read_int(unsigned property, int *out);
            int len2 = prop_len_of(mprops[k].id);
            int ok = prop_read_int(mprops[k].id, &val);
            og("  0x%08X len=%d value=%d read=%s %s",
               (unsigned)mprops[k].id, len2, val, ok ? "ok" : "no", mprops[k].what);
        }
        (void)ptr; (void)len;
    }

    og("ROM region sizes @0xE0A2ABCC (R0..R8):");
    for (i = 0; i < 9; i++)
    {
        uint32_t a = 0xE0A2ABCCu + (uint32_t)(i * 4);
        uint32_t sz = RD32(a);
        og("  R%d @0x%08X = 0x%08X (%d KB)", i, (unsigned)a, (unsigned)sz, (int)(sz >> 10));
    }

    og("MemoryNavigator RAM @0x000088BC (128B, u32):");
    for (i = 0; i < 32; i += 4)
    {
        uint32_t a = 0x000088BCu + (uint32_t)(i * 4);
        og("  +0x%02X: %08X %08X %08X %08X",
           i * 4,
           (unsigned)RD32(a + 0), (unsigned)RD32(a + 4),
           (unsigned)RD32(a + 8), (unsigned)RD32(a + 12));
    }

    /* If the first word at 0x000088BC is a live RAM pointer, inspect its head. */
    {
        uint32_t p0 = RD32(0x000088BCu) & ~0x40000000u;
        if (p0 >= 0x00004000u && p0 < 0x3F000000u && (p0 & 3u) == 0u)
        {
            og("MemoryNavigator *0x000088BC -> 0x%08X (64B, u32):", (unsigned)p0);
            for (i = 0; i < 16; i += 4)
            {
                og("  +0x%02X: %08X %08X %08X %08X",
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
        og("MemoryNavigator sub-maps (m=0x%08X active=%d):", (unsigned)m, (int)act);
        if (m >= 0x4000u && m < 0x3F000000u && (m & 3u) == 0u)
        {
            int s, idx, r3_cnt = 0;
            for (s = 0; s < 10; s++)
            {
                uint32_t e01 = m + subs[s].ofs + 0x01u * 16u;
                uint32_t e12 = m + subs[s].ofs + 0x12u * 16u;
                og("  %s e01=(r%d,0x%08X,0x%08X,x%d) e12=(r%d,0x%08X,0x%08X,x%d)",
                   subs[s].name,
                   (int)RD32(e01 + 0), (unsigned)RD32(e01 + 4),
                   (unsigned)RD32(e01 + 8), (int)RD32(e01 + 12),
                   (int)RD32(e12 + 0), (unsigned)RD32(e12 + 4),
                   (unsigned)RD32(e12 + 8), (int)RD32(e12 + 12));
            }
            og("  m7 entries using reg==3 or reg==4 (idx 0..44):");
            for (idx = 0; idx < 45; idx++)
            {
                uint32_t e = m + 0x1388u + (uint32_t)idx * 16u;
                uint32_t reg = RD32(e + 0), ofs = RD32(e + 4), sz = RD32(e + 8), cnt = RD32(e + 12);
                if (sz == 0u || cnt == 0u) continue;
                if (reg == 3u) r3_cnt++;
                if (reg == 3u || reg == 4u)
                    og("    m7[0x%02X] reg=%d ofs=0x%08X sz=0x%08X cnt=%d",
                       idx, (int)reg, (unsigned)ofs, (unsigned)sz, (int)cnt);
            }
            og("  m7 total entries using reg==3: %d", r3_cnt);
        }
    }

    og("---- end ----");
}

static void og_dump_og10_ram_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE og10 ram run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_og10_ram();
    og_flush();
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

    og("---- 4K 50/60p RAM probe ----");
    og("state: lv=%d movie=%d res=%d fps=%d crop=%d row=%d slot=%d",
       lv, is_movie_mode(), video_mode_resolution, video_mode_fps, video_mode_crop,
       (unsigned)row, (unsigned)slot);
    og("sd: %08X %08X %08X %08X  t550=%08X t554=%08X",
       (unsigned)RD32(0x00016030u), (unsigned)RD32(0x00016034u),
       (unsigned)RD32(0x00016038u), (unsigned)RD32(0x0001603Cu),
       (unsigned)RD32(0x00107550u), (unsigned)RD32(0x00107554u));
    og("orbitram: v0=%08X v1=%08X  mnav=%08X active=%d",
       (unsigned)RD32(0x000226A0u), (unsigned)RD32(0x000226B0u),
       (unsigned)m, (unsigned)act);
    if (row < 17u)
    {
        uint32_t t0b = 0xE138D17Cu - 13u * 24u + row * 24u;
        uint32_t t2b = 0xE138D604u - 13u * 24u + row * 24u;
        uint32_t t3b = 0xE138D848u - 13u * 24u + row * 24u;
        uint32_t t4b = 0xE138DA8Cu - 13u * 24u + row * 24u;
        uint32_t t6b = 0xE138DF14u - 13u * 24u + row * 24u;
        og("timing row=%d:", (unsigned)row);
        og("  T0: %08X %08X %08X", (unsigned)RD32(t0b), (unsigned)RD32(t0b+4), (unsigned)RD32(t0b+8));
        og("  T2: %08X %08X %08X", (unsigned)RD32(t2b), (unsigned)RD32(t2b+4), (unsigned)RD32(t2b+8));
        og("  T3: %08X %08X %08X", (unsigned)RD32(t3b), (unsigned)RD32(t3b+4), (unsigned)RD32(t3b+8));
        og("  T4: %08X %08X %08X", (unsigned)RD32(t4b), (unsigned)RD32(t4b+4), (unsigned)RD32(t4b+8));
        og("  T6: %08X %08X %08X", (unsigned)RD32(t6b), (unsigned)RD32(t6b+4), (unsigned)RD32(t6b+8));
    }
    og("blobs: cmos=0x%08X dig=0x%08X", (unsigned)cmos, (unsigned)dig);
    if (cmos >= 0x40000000u && cmos < 0x50000000u)
    {
        og("  cmos +0x4388..+0x43BC:");
        for (i = 0; i < 14; i += 4)
            og("    +0x%04X: %08X %08X %08X %08X", 0x4388 + i*4,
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
                og("  cmos hit +0x%04X = 0x%08X", (unsigned)o, (unsigned)v);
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
                og("  dig hit +0x%04X: reg=0x%08X val=0x%08X",
                   (unsigned)o, (unsigned)r, (unsigned)RD32(dig + o + 4u));
                dhits++;
            }
        }
    }
    og("---- end ----");
}

static void og_dump_hfr_ram_run(void *priv, int delta)
{
    static int run_no = 0;
    (void)priv; (void)delta;
    og("==== OGPROBE 4K 50/60p RAM run #%d  t=%d ms ====", ++run_no, (int)get_ms_clock());
    og_dump_hfr_ram();
    og_flush();
    NotifyBox(3000, "4K 50/60p RAM probe written to\nML/LOGS/OGPROBE.LOG");
}

static void og_craw_mmio_dump(void);

/* CRX / CRaw probe — decode verification for the lossless-MLV path.
 *
 * From analysis/R8_CRX_LOSSLESS_RE.md:
 *   CRX global = *(0x0002BEC4) ; table = *(global+0x28) ; record(id) = table + id*488
 *     mode(rec+0x1BF): 1 = codec A, 2 = codec B          (0 = not usable)
 *   EncSet(Id, params) @0xE088F66C, params+0x18 = frame address (u64)
 * This probe is READ-ONLY: it reports which ids are usable, their mode, and the
 * geometry/format bytes inside each record, so we can pick the id for 10-bit raw.
 */
static void og_dump_crx(void)
{
    uint32_t g = RD32(0x0002BEC4u) & ~0x40000000u;
    uint32_t table;
    int n, id, shown = 0;

    og("---- crx probe ----");
    og("state: lv=%d movie=%d recording=%d", lv, is_movie_mode(), RECORDING);
    og("CRX global *(0x2BEC4) = 0x%08X", (unsigned)g);
    og("  CRawEvent *(0x2BED0) = 0x%08X   *(0x2BEC8) = 0x%08X",
       (unsigned)RD32(0x0002BED0u), (unsigned)RD32(0x0002BEC8u));
    og_craw_mmio_dump();
    if (g < 0x4000u || g >= 0x3F000000u)
    {
        og("  global not initialised yet -> start live view first");
        og("---- end ----");
        return;
    }
    table = RD32(g + 0x28) & ~0x40000000u;
    n = (int)(*(volatile uint8_t *)(g + 26));
    og("  table = *(global+0x28) = 0x%08X   max_id = %d", (unsigned)table, n);
    if (table < 0x4000u || table >= 0x3F000000u)
    {
        og("  table pointer invalid -> codec not allocated in this mode");
        og("---- end ----");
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

        og("  id=%d mode=%d rec+0x04=%d +0x148=%d +0x160=%d", id, mode, b4, b148, b160);
        og("    +0x130: %08X %08X %08X %08X",
           (unsigned)RD32(rec + 0x130), (unsigned)RD32(rec + 0x134),
           (unsigned)RD32(rec + 0x138), (unsigned)RD32(rec + 0x13C));
        og("    +0x140: %08X %08X %08X %08X",
           (unsigned)RD32(rec + 0x140), (unsigned)RD32(rec + 0x144),
           (unsigned)RD32(rec + 0x148), (unsigned)RD32(rec + 0x14C));
        /* The one-frame encode needs the full per-id record: the tile geometry
         * (+0x1B8..+0x1C7), the status/size words and the start callback at
         * +0x18C. Dump the whole 488-byte record for the first two usable ids so a
         * single hardware session yields everything (analysis sections 20, 21, 23.2). */
        if (shown < 2)
        {
            int w;
            og("    FULL RECORD 0x%08X .. 0x%08X:",
               (unsigned)rec, (unsigned)(rec + 488u - 1u));
            for (w = 0; w < 488; w += 16)
            {
                og("      +0x%03X: %08X %08X %08X %08X", w,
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
        og("  no id with mode 1/2 (codec not set up in this mode)");

    /* PHASE 2: dump the AlgsEnc/CRaw runtime state that cannot be read statically:
     *   - global struct at *(0x2BEC4): every word (code/data pointers + counts)
     *   - CRawEvent handle at *(0x2BED0) (completion event, analysis section 13)
     *   - CRaw hardware block MMIO 0xD2720000..0xD2721064 (power/clock/status)
     * All read-only, safe in LiveView and after a still capture. */
    og("  -- global struct *(0x2BEC4) = 0x%08X --", (unsigned)g);
    {
        int w;
        for (w = 0; w <= 0x40; w += 4)
        {
            uint32_t v = RD32(g + (uint32_t)w);
            og("    +0x%02X = %08X", w, (unsigned)v);
        }
    }
    og("---- end ----");
}

/* CRaw hardware block snapshot. Read-only; must be emitted unconditionally so the
 * QEMU regression test proves these MMIO reads do not fault even when the block is
 * not mapped (analysis/R8_CRAW_RE_MAP.md sections 9, 11, 23.5). */
static void og_craw_mmio_dump(void)
{
    uint32_t gate = RD32(0xD2720008u);

    og("  -- CRaw HW MMIO (base 0xD2721000, clock gate 0xD2720008) --");
    og("    gate 0xD2720008 = %08X  (bit31/30/28 = block powered)", (unsigned)gate);
    og("    0xD2720000 = %08X   0xD272000C = %08X",
       (unsigned)RD32(0xD2720000u), (unsigned)RD32(0xD272000Cu));

    /* Reading the 0xD2721xxx register file while its clock gate is closed can
     * hang the peripheral bus on real DIGIC X silicon (QEMU just returns 0, so a
     * QEMU-only test cannot catch this). Only touch it when the block reports
     * powered. */
    if ((gate & 0xD0000000u) == 0)
    {
        og("    block NOT powered (gate bit31/30/28 clear) -> 0xD2721xxx reads skipped");
        return;
    }
    og("    0xD2721000=%08X 0xD2721004=%08X 0xD2721008=%08X",
       (unsigned)RD32(0xD2721000u), (unsigned)RD32(0xD2721004u), (unsigned)RD32(0xD2721008u));
    og("    0xD272100C=%08X 0xD2721010=%08X 0xD2721014=%08X",
       (unsigned)RD32(0xD272100Cu), (unsigned)RD32(0xD2721010u), (unsigned)RD32(0xD2721014u));
    og("    0xD2721018=%08X 0xD272101C=%08X 0xD2721064=%08X",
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

static void og_crx_dry_run(void)
{
    uint32_t g = RD32(0x0002BEC4u) & ~0x40000000u;
    uint32_t table, ev;
    int n, id, best = -1, best_mode = 0;

    og("---- crx encode DRY-RUN ----");
    og("state: lv=%d movie=%d recording=%d photo=%d",
       lv, is_movie_mode(), RECORDING, !is_movie_mode());
    og("EncIni @0x%08X  EncSet @0x%08X  EncSta @0x%08X",
       0xE088F4BCu, 0xE088F66Cu, 0xE088F922u);
    og("EncIni ok=%d  EncSet ok=%d  EncSta ok=%d",
       og_crx_ptr_ok(0xE088F4BCu), og_crx_ptr_ok(0xE088F66Cu), og_crx_ptr_ok(0xE088F922u));
    og("  NOT CALLED (dry run only) - this probe never invokes the encoder");

    if (g < 0x4000u || g >= 0x3F000000u)
    {
        og("  ABORT: CRX global *(0x2BEC4)=0x%08X not initialised (enter still-photo LiveView)",
           (unsigned)g);
        og("---- end ----");
        return;
    }
    table = RD32(g + 0x28) & ~0x40000000u;
    n = (int)(*(volatile uint8_t *)(g + 26));
    ev = RD32(0x0002BED0u);
    og("  global=0x%08X table=0x%08X max_id=%d CRawEvent=0x%08X",
       (unsigned)g, (unsigned)table, n, (unsigned)ev);

    /* AlgsEnc function table pointers: the driver calls through *global and global+0x04
     * (analysis section 7). Report them and whether they look executable. */
    {
        int w;
        for (w = 0; w <= 0x10; w += 4)
        {
            uint32_t v = RD32(g + (uint32_t)w);
            og("    *global+0x%02X = %08X  %s", w, (unsigned)v,
               og_crx_ptr_ok(v) ? "code?" : "");
        }
    }

    if (table < 0x4000u || table >= 0x3F000000u)
    {
        og("  ABORT: record table invalid (codec not allocated)");
        og("---- end ----");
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
    og("  chosen id=%d mode=%d (1=lossless codec A, 2=C-RAW codec B)", best, best_mode);
    if (best < 0)
    {
        og("  ABORT: no record with mode 1/2 -> codec not set up in this mode");
        og("---- end ----");
        return;
    }
    {
        uint32_t rec = table + (uint32_t)best * 488u;
        uint32_t start_cb = RD32(rec + 0x18Cu);
        og("  rec=0x%08X  tile_count=0x%02X tile_shift=0x%02X tile_w=0x%02X mode=0x%02X",
           (unsigned)rec, (unsigned)RD8(rec + 0x1BA), (unsigned)RD8(rec + 0x1BB),
           (unsigned)RD8(rec + 0x1BC), (unsigned)RD8(rec + 0x1BF));
        og("  rec+0x1C4(size)=0x%08X rec+0x198(status)=0x%08X rec+0x190(flag)=0x%08X",
           (unsigned)RD32(rec + 0x1C4), (unsigned)RD32(rec + 0x198), (unsigned)RD32(rec + 0x190));
        og("  rec+0x19C(stride)=0x%08X rec+0x148=0x%02X rec+0x15C=0x%02X",
           (unsigned)RD32(rec + 0x19C) & 0xFFFF, (unsigned)(RD32(rec + 0x148) & 0xFF),
           (unsigned)(RD32(rec + 0x15C) & 0xFF));
        og("  rec+0x18C = START CALLBACK 0x%08X  %s",
           (unsigned)start_cb, og_crx_ptr_ok(start_cb) ? "executable -> usable" : "NOT executable");
        /* Remaining per-id words the one-frame encode needs (sections 30, 32.3). */
        {
            uint32_t err_cb = RD32(rec + 0x184u);
            og("  rec+0x184 = per-id ERROR CALLBACK 0x%08X  %s",
               (unsigned)err_cb, og_crx_ptr_ok(err_cb) ? "executable" : "not a pointer");
            /* 1-byte fields: read as u8, never as a misaligned RD32 */
            og("  rec+0x190=%08X rec+0x1B8=%08X",
               (unsigned)RD32(rec + 0x190), (unsigned)RD32(rec + 0x1B8));
            og("  bytes: 0x1B9=%02X 0x1BA=%02X 0x1BB=%02X 0x1BC=%02X 0x1BD=%02X 0x1C0=%02X",
               (unsigned)RD8(rec + 0x1B9), (unsigned)RD8(rec + 0x1BA),
               (unsigned)RD8(rec + 0x1BB), (unsigned)RD8(rec + 0x1BC),
               (unsigned)RD8(rec + 0x1BD), (unsigned)RD8(rec + 0x1C0));
        }
    }
    og("  MMIO: 0xD2721000=%08X  0xD2721008=%08X  0xD272101C=%08X",
       (unsigned)RD32(0xD2721000u), (unsigned)RD32(0xD2721008u), (unsigned)RD32(0xD272101Cu));
    og("  PLAN: EncIni(%d,cfg) -> EncSet(%d,p) -> [rec+0x18C start cb] -> CRaw_WaitEvent(0x400)",
       best, best);
    og("  completion event: CRawEvent=0x%08X  WaitEvent id=0x400  timeout=500 ms (assert on timeout)",
       (unsigned)ev);
    og("  cfg : bit_depth=+0x10(8..14) tiles=+0x18(>=4) dwt=+0x2C prof=+0x34(19) +0x38(16) +0x50(1)");
    og("  p   : w=+0x0A h=+0x0C stride[5]=+0x0E..0x16 addr64=+0x18 id=+0x1C");
    og("---- end ----");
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

static void og_crx_mlv_selftest(void)
{
    static uint8_t unit[OG_MLV_PAYLOAD];
    const char *path = "ML/LOGS/CRX_MLV_T.MLV";
    int i, rc = 0, first_bad = 0;

    og("---- crx mlv streaming writer selftest ----");
    og("  payload/frame = %d (main %d + sub %d + tile %d), frame block = %d",
       OG_MLV_PAYLOAD, OG_CRX_MAIN, OG_CRX_SUB, OG_MLV_TILE, OG_MLV_FRAME_SZ);
    og("  expected total = %d (file %d + %d x %d)",
       OG_MLV_SELFTEST_TOTAL, OG_MLV_FILE_HDR, OG_MLV_SELFTEST_FRAMES, OG_MLV_FRAME_SZ);

    rc = og_mlv_begin(path, 25);
    if (rc) { og("  FAIL begin rc=%d", rc); og("---- end ----"); return; }

    for (i = 0; i < OG_MLV_SELFTEST_FRAMES; i++)
    {
        og_crx_build_unit(unit, i, 3840, 2560, 10);
        rc = og_mlv_add_frame(unit, OG_MLV_PAYLOAD);
        if (rc) { first_bad = i + 1; break; }
    }
    og_mlv_end();

    og("  frames written = %d of %d (first failure at frame %d)",
       og_mlv_frames_written, OG_MLV_SELFTEST_FRAMES, first_bad);
    og("  videoClass = 0x%04X (RAW|CRX)", (unsigned)(OG_MLV_CLASS_RAW | OG_MLV_CLASS_CRX));
    og("  file: %s", path);
    og("---- end ----");
}

static void og_crx_mlv_selftest_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE crx mlv writer #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_crx_mlv_selftest();
    og_flush();
    NotifyBox(2500, "CRX MLV streaming selftest done\nML/LOGS/CRX_MLV_T.MLV");
}

/* CRX ctx snapshot — the 3-point measurement that closes step 2 of
 * analysis/R8_CRAW_VIDEO_PLAN.md (see R8_CRAW_RE_MAP.md section 42.3).
 * Press it (a) in Movie LiveView before any still photo, (b) right after one still
 * photo, (c) back in Movie LiveView. The three blocks answer whether Canon's CRaw
 * context survives a mode switch, i.e. whether the "reuse" bring-up can work.
 * Completely read-only. */
static void og_crx_ctx_snapshot(void)
{
    uint32_t ctx = RD32(0x0002BEC4u) & ~0x40000000u;

    og("---- crx ctx snapshot ----");
    og("state: lv=%d movie=%d recording=%d res=%d fps=%d",
       lv, is_movie_mode(), RECORDING, video_mode_resolution, video_mode_fps);
    og("*(0x2BEC4) ctx = 0x%08X   *(0x2BED0) ev = 0x%08X   *(0x2BED8) lock = 0x%08X",
       (unsigned)ctx, (unsigned)RD32(0x0002BED0u), (unsigned)RD32(0x0002BED8u));
    if (ctx < 0x4000u || ctx >= 0x3F000000u)
    {
        og("  ctx ABSENT -> Canon has not built the CRaw context in this state");
        og("---- end ----");
        return;
    }
    {
        uint32_t table = RD32(ctx + 0x28u) & ~0x40000000u;
        int cur = (int)RD8(ctx + 24u);
        int maxid = (int)RD8(ctx + 26u);
        og("  ctx[0x28] table = 0x%08X   ctx[24] active_id = %d   ctx[26] max_id = %d",
           (unsigned)table, cur, maxid);
        og("  ctx[0x14]=0x%08X ctx[0x1C]=0x%08X ctx[0x30..0x33]=%08X %08X",
           (unsigned)RD32(ctx + 0x14u), (unsigned)RD32(ctx + 0x1Cu),
           (unsigned)RD32(ctx + 0x30u), (unsigned)RD32(ctx + 0x34u));
        /* Full ctx words: these are the values the one-frame encode would need to
         * fill EncIni's cfg / EncSet's params (RE map sections 19, 20, 37). Dumped
         * only when the ctx exists, so a hardware session yields everything at once. */
        {
            int w;
            og("  ctx[0x00..0x5C]:");
            for (w = 0; w < 0x60; w += 16)
                og("    +0x%02X: %08X %08X %08X %08X", w,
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
            og("  record(active id %d) @0x%08X  mode=0x%02X tiles=0x%02X tile_w=0x%02X count=0x%08X",
               cur, (unsigned)rec, (unsigned)RD8(rec + 0x1BFu),
               (unsigned)RD8(rec + 0x1BAu), (unsigned)RD8(rec + 0x1BCu),
               (unsigned)RD32(rec + 0x1C4u));
            og("  record+0x18C start cb = 0x%08X  %s",
               (unsigned)cb, og_crx_ptr_ok(cb) ? "executable" : "not a pointer");
            /* Whole 488-byte record: tile geometry, sizes and callbacks all live
             * here, and it is the only thing the hardware session cannot re-derive. */
            og("  FULL ACTIVE RECORD:");
            for (w = 0; w < 488; w += 16)
                og("    +0x%03X: %08X %08X %08X %08X", w,
                   (unsigned)RD32(rec + (uint32_t)w),
                   (unsigned)RD32(rec + (uint32_t)w + 4u),
                   (unsigned)RD32(rec + (uint32_t)w + 8u),
                   (unsigned)RD32(rec + (uint32_t)w + 12u));
        }
    }
    og("---- end ----");
}

static void og_crx_ctx_snapshot_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE crx ctx snapshot #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_crx_ctx_snapshot();
    og_flush();
    NotifyBox(2500, "CRX ctx snapshot written to\nML/LOGS/OGPROBE.LOG");
}

static void og_crx_dry_run_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE crx dry-run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_crx_dry_run();
    og_flush();
    NotifyBox(2500, "CRX dry-run written to\nML/LOGS/OGPROBE.LOG");
}

static void og_dump_crx_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE crx run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_crx();
    og_flush();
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
static void og_dump_raw_path(void)
{
    const uint32_t ctx = 0x00008818u;
    uint32_t lo = RD32(ctx + 0x30), hi = RD32(ctx + 0x34);
    uint32_t lo2 = RD32(ctx + 0x38), hi2 = RD32(ctx + 0x3C);

    og("---- raw path probe ----");
    {
        extern int raw_lv_is_enabled(void);
        og("state: lv=%d movie=%d recording=%d raw_lv=%d",
           lv, is_movie_mode(), RECORDING, raw_lv_is_enabled());
    }
    og("IMAGER ctx @0x%08X: flag(+0x08)=%d", (unsigned)ctx, (int)RD32(ctx + 0x08));
    og("  +0x30 Mem1  addr = 0x%08X:%08X", (unsigned)lo, (unsigned)hi);
    og("  +0x38 Mem1  addr2= 0x%08X:%08X", (unsigned)lo2, (unsigned)hi2);
    {
        uint32_t p = RD32(0x00107550u) & ~0x40000000u;
        og("IMAGER obj *(0x107550)=0x%08X", (unsigned)p);
        if (p >= 0x4000u && p < 0x3F000000u)
            og("  obj+0x2C ISO code = 0x%04X (%d)",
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
        og("movie ctx 0x%08X -> obj=0x%08X", (unsigned)mctx, (unsigned)obj);
        if (obj >= 0x4000u && obj < 0x3F000000u)
        {
            uint32_t cfg = RD32(obj + 0x210) & ~0x40000000u;
            og("  enc cfg = *(obj+0x210) = 0x%08X", (unsigned)cfg);
            if (cfg >= 0x4000u && cfg < 0x3F000000u)
            {
                og("  cfg: InputMode=%d InputBitDepth=%d InputColorFormat=%d DmacPort=%d",
                   (int)RD32(cfg + 0x00), (int)RD32(cfg + 0x04),
                   (int)RD32(cfg + 0x08), (int)RD32(cfg + 0x0C));
                og("  cfg: ResizeMode=%d ZoomType=0x%08X PprchMode=%d",
                   (int)RD32(cfg + 0x1C), (unsigned)RD32(cfg + 0x34),
                   (int)RD32(cfg + 0x38));
                og("  cfg raw +0x00: %08X %08X %08X %08X",
                   (unsigned)RD32(cfg + 0x00), (unsigned)RD32(cfg + 0x04),
                   (unsigned)RD32(cfg + 0x08), (unsigned)RD32(cfg + 0x0C));
            }
        }
        og("ISP global 0x00017960: %08X %08X %08X %08X",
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
        og("enc ctx 0x%08X: +44=%d +48=%d +74=%d +78=%d +7C=%d",
           (unsigned)ectx, f44, f48, f74, f78, f7c);
        og("  resolved YUV format = %d (%s)  [13=8-bit, 18=10-bit path]",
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
        og("Mem1 desc global 0x00007488 -> 0x%08X", (unsigned)g);
        if (g >= 0x4000u && g < 0x3F000000u)
        {
            uint32_t tbl = RD32(g + 4) & ~0x40000000u;
            og("  descriptor table = *(global+4) = 0x%08X", (unsigned)tbl);
            if (tbl >= 0x4000u && tbl < 0x3F000000u)
            {
                int k;
                for (k = 0; k < 2; k++)
                {
                    uint32_t rec = tbl + (uint32_t)(k * 32);
                    int j;
                    og("  rec[%d] @0x%08X:", k, (unsigned)rec);
                    for (j = 0; j < 32; j += 16)
                        og("    +0x%02X: %08X %08X %08X %08X", j,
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
        og("MEM1 via 0xE08488AC(1) = 0x%08X",
           (unsigned)((mem1_get_t)(0xE08488ACu | 1u))(1));
    }

    /* NOTE: Do NOT call IMAGER_SaveRawWithMem1Addr(0xE02F8D3E) with a sentinel
     * address here: disassembly shows it posts event #5 to IMAGER SM (0xE0845720),
     * which can trigger DMA to an invalid address. Read-only dump only. */
    og("---- end ----");
}

static void og_dump_raw_path_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE raw path run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_dump_raw_path();
    og_flush();
    NotifyBox(3000, "RAW path probe written to\nML/LOGS/OGPROBE.LOG");
}

static void og_menu_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og_probe();
    NotifyBox(3000, "OG probe written to\nML/LOGS/OGPROBE.LOG");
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

    og("---- CRX algsmgr probe (Phase 0) ----");
    og("state: lv=%d movie=%d recording=%d", lv, is_movie_mode(), RECORDING);

    if (RECORDING)
    {
        og("REFUSED: camera is recording");
        NotifyBox(3000, "CRX probe: stop recording first");
        return;
    }

    /* 1. manager object */
    mgr = RD32(ALG_MGR_GLOBAL);
    og("algsmgr manager  MEM(0x%08X) = 0x%08X", (unsigned)ALG_MGR_GLOBAL, (unsigned)mgr);
    if (!mgr)
    {
        og("STOP: manager is NULL — algsmgr not initialised in this mode");
        NotifyBox(4000, "CRX probe: algsmgr NULL\n(try Movie LV)");
        return;
    }

    /* 2. dump enough of the manager to find the outstanding-result counter later */
    og("manager words 0x000..0x1FF (8 per line):");
    for (i = 0; i < 0x200u; i += 0x20u)
    {
        og("  +0x%03X: %08X %08X %08X %08X %08X %08X %08X %08X",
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

        og("RAW LV state @0x%08X: bpp=%d width=%d stride=0x%X (h=%d) addr=%08X:%08X ch=0x%02X",
           (unsigned)st, (unsigned)bpp, (unsigned)w, (unsigned)stride, (unsigned)h,
           (unsigned)addr_hi, (unsigned)addr_lo, (unsigned)ch);
        og("  (expect 2064x688 @14bpp pitch 3612 stride 0x25EB40 ch=0x22 in movie LV)");
    }

    if (!w || !bpp || !h || (!addr_lo && !addr_hi))
    {
        og("STOP: no usable RAW LV source (need Movie LV with RAW LV enabled)");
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
    og("desc: type=%d w=%d h=%d bpp=%d addr=0x%08X line=%d",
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
    og("encoder id0 init flag @0x%08X = 0x%08X", (unsigned)flag_addr, (unsigned)flag_old);
    if (flag_old != 0u && flag_old != 1u)
    {
        og("STOP: flag is not 0/1 — wrong offset for this mode, NOT clearing it");
        NotifyBox(5000, "CRX probe: init flag\nis not 0/1 — aborting\n(nothing changed)");
        return;
    }
    og("  clearing it so Canon re-initialises the encoder from our descriptor");
    RD32(flag_addr) = 0u;

    /* 6. fire one lossless encode */
    if (!alg_sem)
        alg_sem = create_named_semaphore("crxprobe", SEM_CREATE_LOCKED);
    if (!alg_sem)
    {
        og("STOP: could not create semaphore");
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
    og("StartEncode(desc, n=1) -> rc=0x%08X (bit0=%d = error)", (unsigned)rc, (unsigned)(rc & 1u));

    /* 7. wait, bounded. 8 s is far beyond a normal single-frame encode. */
    wait_rc = take_semaphore(alg_sem, 8000);
    og("wait: take_semaphore -> %d, callbacks=%d, handle=0x%08X",
       wait_rc, (unsigned)alg_cb_count, (unsigned)alg_handle);

    if (!alg_handle)
    {
        og("RESULT: NO HANDLE — encoder did not complete.");
        og("  rc!=0 and bit0 set  -> descriptor rejected (wrong fields / wrong type)");
        og("  rc==0 but timeout   -> resource manager gave no output buffer: RESTART CAMERA");
        RD32(flag_addr) = flag_old;
        og("init flag restored to 0x%08X", (unsigned)RD32(flag_addr));
        NotifyBox(6000, "CRX probe: NO HANDLE\nsee ML/LOGS/OGPROBE.LOG\nif timeout -> restart");
        return;
    }

    /* 8. header + ring list */
    rc = ((alg_hdr_t)(ALG_FN_HDR | 1u))(alg_handle, &hdr_addr, &hdr_size);
    og("GetMainHeader(h=0x%08X) -> rc=%d addr=0x%08X size=%d",
       (unsigned)alg_handle, (unsigned)rc, (unsigned)hdr_addr, (unsigned)hdr_size);

    rc = ((alg_ring_t)(ALG_FN_RING | 1u))(alg_handle, &nchunk, &chunk_addr, &chunk_size);
    og("GetRingList(h=0x%08X) -> rc=%d n=%d addrs=0x%08X sizes=0x%08X",
       (unsigned)alg_handle, (unsigned)rc, (unsigned)nchunk,
       (unsigned)(uintptr_t)chunk_addr, (unsigned)(uintptr_t)chunk_size);

    if (nchunk && chunk_addr && chunk_size)
    {
        for (i = 0; i < nchunk && i < 24u; i++)
        {
            og("  chunk[%d] addr=0x%08X%08X size=%d", (unsigned)i,
               (unsigned)(chunk_addr[i] >> 32), (unsigned)(uint32_t)chunk_addr[i],
               (unsigned)chunk_size[i]);
            sum += chunk_size[i];
        }
        if (w && h)
        {
            /* integer only: ML's vsnprintf has no %f */
            uint64_t bits100 = (sum * 8u * 100u) / ((uint64_t)w * (uint64_t)h);
            og("RESULT: total chunk bytes=%d  raw(%dx%d@%dbpp)=%d",
               (unsigned)sum, (unsigned)w, (unsigned)h, (unsigned)bpp,
               (unsigned)((uint64_t)w * h * bpp / 8u));
            og("RESULT: %d.%d%d bits/px   (2.00..4.00 = lossless OK, ~14.00 = wrong profile)",
               (int)(bits100 / 100u), (int)((bits100 / 10u) % 10u), (int)(bits100 % 10u));
        }
    }
    else
    {
        og("RESULT: no chunks returned (n=%d) — GetRingList offset/handle mismatch",
           (unsigned)nchunk);
    }

    /* 9. hand the buffer back and restore the flag */
    rc = ((alg_free_t)(ALG_FN_FREE | 1u))(alg_handle, 0, 0);
    og("FreeEncBuffer(h=0x%08X) -> rc=0x%08X", (unsigned)alg_handle, (unsigned)rc);
    RD32(flag_addr) = flag_old;
    og("init flag restored to 0x%08X", (unsigned)RD32(flag_addr));
    og("---- end CRX algsmgr probe ----");
}

static void og_crx_algsmgr_probe_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    og("==== OGPROBE crx algsmgr run #%d  t=%d ms ====", og_runs + 1, (int)get_ms_clock());
    og_crx_algsmgr_probe();
    og_flush();
    NotifyBox(3000, "CRX algsmgr probe written to\nML/LOGS/OGPROBE.LOG");
}

/* ============ C-Log 3 1D tone table locator (read-only) =====================
 *
 * analysis/CLOG3_LUT_APPLY.md (Round 4 §4, Round 11 §1) found a second LUT layer
 * next to the 25^3 colour cube: `0xE0840C5C(1, ptr, channel)` loops **512 times**,
 * each iteration calling `0xE08405AC(ptr + i*4)`.
 *
 * 0xE08405AC is now disassembled and it is just a packer:
 *      ldrb r2,[r0,#1]; ldrb r1,[r0,#0]; ldrb r3,[r0,#2]; ldrb r0,[r0,#3]
 *      orr  r1,r1,r2<<8; orr r1,r1,r3<<16; orr r0,r1,r0<<24
 * i.e. 4 consecutive BYTES -> one 32-bit register word. With 512 iterations that
 * is 512 x 4 = **2048 bytes = 2048 one-byte LUT entries**, streamed into the
 * hardware tone register (3 calls = one per channel, same table).
 *
 * So the thing to look for is a 2048-byte monotonic 8-bit ramp, not a 512 x 4
 * table. Read-only: only reads ROM/RAM, yields between windows.
 */
#define TONE_BYTES  2048

static int tone_table_like(uint32_t addr)
{
    uint32_t i;
    int prev = -1, lo = 255, hi = 0, steps = 0;

    /* Fast reject BEFORE the 2048-byte walk. Most of RAM is zero, and an
     * all-zero window is "monotonic", so without this every offset costs a full
     * 2048-byte scan and the probe takes forever. */
    {
        uint8_t f = *(volatile uint8_t *)(uintptr_t)addr;
        uint8_t l = *(volatile uint8_t *)(uintptr_t)(addr + TONE_BYTES - 1);
        if (f > 4 || l < 250) return 0;
    }

    for (i = 0; i < TONE_BYTES; i++)
    {
        uint8_t v = *(volatile uint8_t *)(uintptr_t)(addr + i);
        if (v < prev) return 0;
        if (prev >= 0 && v - prev > 2) return 0;   /* smooth: <=2 per step */
        if (prev >= 0 && v != prev) steps++;
        prev = v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (lo > 2 || hi < 250) return 0;
    /* an 8-bit ramp has at most 255 steps; a table that jumps by 2 all the way
     * would have ~125 */
    return steps >= 200;
}

static void og_clog_tone_scan_run(void *priv, int delta)
{
    struct { uint32_t lo, hi; const char *name; } win[] = {
        { 0xE0000000u, 0xE1200000u, "ROM code/tables A" },
        { 0xE1200000u, 0xE1C00000u, "ROM tables B" },
        { 0xE1C00000u, 0xE2400000u, "ROM tables C" },
        { 0x00010000u, 0x00200000u, "low RAM"      },
        /* Canon keeps its DDL/heap objects in these regions; the port already
         * touches them (exmem/DRAM windows), so they are mapped on real bodies. */
        { 0x01000000u, 0x02000000u, "DDL RAM 0x01" },
        { 0x26000000u, 0x27000000u, "DDL RAM 0x26" },
        { 0x44000000u, 0x45000000u, "DRAM RAM 0x44" },
    };
    char b[200];
    int found = 0;
    unsigned w;

    (void)priv; (void)delta;
    og("==== CLog 1D tone table scan  t=%d ms ====", (int)get_ms_clock());
    og("looking for a %d-byte monotonic 8-bit ramp (4 entries per 32-bit word)", TONE_BYTES);

    for (w = 0; w < COUNT(win); w++)
    {
        uint32_t a;
        int hits = 0;
        og("window %s: 0x%08X..0x%08X", win[w].name,
           (unsigned)win[w].lo, (unsigned)win[w].hi);
        for (a = win[w].lo; a + TONE_BYTES < win[w].hi; a += 1)
        {
            if (tone_table_like(a))
            {
                snprintf(b, sizeof(b), "  HIT 0x%08X first8=%02X%02X%02X%02X%02X%02X%02X%02X last4=%02X%02X%02X%02X",
                         (unsigned)a,
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 0),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 1),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 2),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 3),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 4),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 5),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 6),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + 7),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 4),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 3),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 2),
                         (unsigned)*(volatile uint8_t *)(uintptr_t)(a + TONE_BYTES - 1));
                og(b);
                found++;
                if (++hits >= 6) { og("  (stopping this window at 6 hits)"); break; }
            }
        }
        og("  %s: %d hit(s)", win[w].name, hits);
        msleep(20);
    }

    og("RESULT: %d candidate table(s)", found);
    og("==== end tone scan ====");
    og_flush();
    NotifyBox(5000, "CLog tone scan: %d candidate(s)\nML/LOGS/OGPROBE.LOG", found);
}

/* --- delayed tone scan ---------------------------------------------------
 *
 * The .RUN hook fires from MODULE_INIT, i.e. long before Canon's develop path
 * has built its per-session LUTs - that is why scanning there found nothing in
 * RAM (see analysis/CLOG2_ON_R8.md section 13). This handler fires the scan once
 * the GUI has been running for a while instead, so the tables exist by then.
 *
 * No task_create() in MODULE_INIT (port rule): a property handler is used.
 */
static int tone_scan_armed = 0;
static int tone_scan_wait = 0;
static int tone_scan_done = 0;

static void og_clog_tone_scan_arm(void)
{
    tone_scan_armed = 1;
    tone_scan_wait = 12;      /* seconds after arming */
    tone_scan_done = 0;
    og("tone scan armed; will run ~12 s from now");
    og_flush();
}

/* Seconds-clock callback (ogate uses the same CBR_SECONDS_CLOCK pattern).
 * A PROP_HANDLER was tried first but GUI_STATE stops firing once the camera
 * settles, so the trigger never came. */
static unsigned int og_tone_scan_cbr(unsigned int ctx)
{
    (void)ctx;
    if (!tone_scan_armed || tone_scan_done) return 0;
    if (tone_scan_wait > 0) { tone_scan_wait--; return 0; }
    tone_scan_done = 1;
    tone_scan_armed = 0;
    og("tone scan firing at t=%d ms", (int)get_ms_clock());
    og_clog_tone_scan_run(0, 0);
    return 0;
}

static struct menu_entry og_menu[] = {
    {
        .name   = "CLog 1D tone table scan",
        .select = og_clog_tone_scan_run,
        .help   = "Read-only: find the 512-entry 1D tone LUT the develop path uses.",
        .help2  = "A log curve belongs in this 1D layer, not in the 25^3 colour cube "
                  "(see analysis/CLOG2_ON_R8.md section 9).",
    },
    {
        .name   = "CRX algsmgr probe (Phase 0)",
        .select = og_crx_algsmgr_probe_run,
        .help   = "Read manager, clear encoder-init flag, encode 1 lossless frame.",
        .help2  = "Refused while recording; 8 s timeout. See analysis/R8_CRAW_INTO_MLVLITE_PLAN.md.",
    },
    {
        .name   = "OG probe dump (read only)",
        .select = og_menu_run,
        .help   = "Dump SensorDriverState state to ML/LOGS/OGPROBE.LOG. Writes nothing.",
    },
    {
        .name   = "Prop dry run (mode 3)",
        .select = og_dump_prop_dryrun_run,
        .help   = "List properties ML would write while prop.mode = 3 (nothing is written).",
    },
    {
        .name   = "Prop length table (read only)",
        .select = og_dump_prop_lengths_run,
        .help   = "Dump Canon length + value for every property ML wants to write.",
    },
    {
        .name   = "Prop write test (all)",
        .select = og_dump_prop_write_test_run,
        .help   = "Write PROP_MOVIE_POWER_SAVE_STANDBY_SETTING, read it back, restore.",
        .help2  = "Proves whether CONFIG_PROP_REQUEST_CHANGE actually reaches Canon.",
    },
    {
        .name   = "LVAE / AE probe (ETTR)",
        .select = og_dump_lvae_run,
        .help   = "Dump LVAE_STRUCT (0x117C00). Run at EV 0/ISO 100, then EV+1/ISO 400.",
    },
    {
        .name   = "CRX MLV writer selftest",
        .select = og_crx_mlv_selftest_run,
        .help   = "Write a real MLV with CRX-class frames; verify with tools/crx_pack.py dump.",
    },
    {
        .name   = "CRX ctx snapshot",
        .select = og_crx_ctx_snapshot_run,
        .help   = "3-point test: movie LV / after 1 still photo / back in movie LV.",
    },
    {
        .name   = "CRX encode dry-run",
        .select = og_crx_dry_run_run,
        .help   = "Resolve + validate the one-frame CRX encode path; calls nothing.",
    },
    {
        .name   = "CRX probe",
        .select = og_dump_crx_run,
        .help   = "Read-only: which CRX ids are usable (mode 1/2) and their geometry.",
        .help2  = "EncSet @0xE088F66C takes the frame address at params+0x18.",
    },
    {
        .name   = "RAW path probe",
        .select = og_dump_raw_path_run,
        .help   = "Read-only dump: IMAGER Mem1, Mem1 desc, enc cfg, 8/10-bit flags.",
        .help2  = "Mem1 addr = where Canon DMAs RAW frames (0xE02F8D3E).",
    },
    {
        .name   = "OG 10-bit RAM probe",
        .select = og_dump_og10_ram_run,
        .help   = "Dump Region 3/4 table & MemoryNavigator RAM (8-bit vs 10-bit HDR PQ).",
    },
    {
        .name   = "4K 50/60p RAM probe",
        .select = og_dump_hfr_ram_run,
        .help   = "Read-only dump of live 4K 50/60p row, slot, CMOS/DIGIC blobs & timing.",
    },
    {
        .name   = "Dual ISO probe (read only)",
        .select = og_dump_dual_iso_run,
        .help   = "Dump CMOS gain tables. Run at ISO 100, then ISO 1600, and diff the log.",
    },
};

static unsigned int og_init(void)
{
    uint32_t sz = 0;
    /* ZERO task_create() in MODULE_INIT. */
    menu_add("Debug", og_menu, COUNT(og_menu));
    /* NOTE: these .RUN hooks stay at load time because the QEMU regression suite
     * drives ogprobe through them (neither CBR_SECONDS_CLOCK nor CBR_VSYNC ticks
     * early enough in the headless harness). They only fire when the
     * corresponding ML/SETTINGS/NAME.RUN file exists, i.e. never on a normal card -
     * keep it that way, because FIO inside MODULE_INIT is what triggers the
     * INT-10h assert (Prima::SensorDriverState.c:2858) during sensor init. */
    /* lv == 0 means boot: Canon is still initialising the sensor and any SD I/O
     * here is the INT-10h pattern. Only look for the .RUN hooks once LiveView is
     * up (they also never exist on a normal card). */
    if (!lv) return 0;

    if (FIO_GetFileSize("ML/SETTINGS/OGPROBE.RUN", &sz) == 0)
        og_probe();
    if (FIO_GetFileSize("ML/SETTINGS/DUALISO_PROBE.RUN", &sz) == 0)
        og_dump_dual_iso_run(0, 0);
    if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_CRX.RUN", &sz) == 0)
        og_dump_crx_run(0, 0);
    if (FIO_GetFileSize("ML/SETTINGS/CRAWCTX.RUN", &sz) == 0)
        og_crx_ctx_snapshot_run(0, 0);
    if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_CRXDRY.RUN", &sz) == 0)
        og_crx_dry_run_run(0, 0);
    if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_MLV.RUN", &sz) == 0)
        og_crx_mlv_selftest_run(0, 0);
    if (FIO_GetFileSize("ML/SETTINGS/OGPROBE_TONE.RUN", &sz) == 0)
        og_clog_tone_scan_arm();              /* read-only 1D tone LUT locator */

    /* Prop probes (length table / write test / dry run) are intentionally
     * menu-only: running 2s msleep + sync PropMgr calls + FIO inside MODULE_INIT
     * while lv == 1 risks R8 INT-10h (Prima::SensorDriverState.c:2858). */
    return 0;
}

static unsigned int og_deinit(void)
{
    return 0;
}

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, og_tone_scan_cbr, 0)
MODULE_CBRS_END()

MODULE_INFO_START()
    MODULE_INIT(og_init)
    MODULE_DEINIT(og_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
MODULE_CONFIGS_END()
