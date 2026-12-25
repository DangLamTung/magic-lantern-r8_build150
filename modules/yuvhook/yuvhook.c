/* yuvhook — in-shutter YUV hook for Canon EOS R8 1.5.0 (core, menu, lifecycle). */
#include "yh_internal.h"

const struct yh_global_desc yh_globals[YH_GL_N] =
{
    /* Resolved statically: SetJpegEncodePath is a thin wrapper that indexes this
     * table as *3 per path id and forwards (queue, table, code, param, tag) to
     * 0xE0BF60E8 - so the words here are the per-path message codes, and the
     * param our hook captures is exactly what the consumer will read. */
    { 0x00007528u, "jpeg path code table" },
    { 0x0002A530u, "per-plane descriptors" },
    { 0x0016BB78u, "develop context" },
    { 0x0016BAF8u, "StlPostDevelop request" },
    { 0x0003AF80u, "engine dispatch" },
};


CONFIG_INT("yuvhook.arm",  yh_autoarm, 0);
/* Test-only: run the trampoline self-test in MODULE_INIT and write one line to
 * ML/LOGS/YUVHOOK.LOG. This is the only place this module touches the card
 * before the menu is used, and it exists so the mechanics can be verified in the
 * headless QEMU harness (which cannot press menu entries). Keep it 0 on a card
 * that is used for actual photography. */
CONFIG_INT("yuvhook.selftest", yh_selftest_boot, 0);
/* NEON probe: grants CP10/CP11 and runs one vector instruction to see whether
 * this core can execute NEON at all. OFF by default - the QEMU cortex-a9 model
 * faults on it (the guest stops right after the log file is created), so it is
 * only meaningful on the body, and it must not run unless asked. */
CONFIG_INT("yuvhook.neonprobe", yh_neon_probe_on, 0);
/* Arming is refused while LiveView streams by default (that is the state the
 * first hardware attempt died in). The live-fire test proved patching during LV
 * works for another ROM page, so this knob allows trying the real site with the
 * stage log on. 0 = safe, 1 = allow arming in LiveView. */
CONFIG_INT("yuvhook.armlv", yh_arm_lv, 0);
CONFIG_INT("yuvhook.applyauto", yh_apply_auto_on, 0);
/* Test pattern: paint a 128x128 white/orange square at (64,64) of a candidate
 * UYVY buffer inside the hook. If that square shows up in the saved .JPG, the
 * address is the plane Canon's JPEG encoder reads. Writes go through the
 * uncached alias, so no cache maintenance is needed and it is a few KB only. */
CONFIG_INT("yuvhook.tpenable", yh_tp_on, 0);
CONFIG_INT("yuvhook.tpaddr",   yh_tp_addr, 0);
/* Second test: Canon's JPEG encoder may take the picture from the DRAM Ch3
 * buffer (param[8..9]) that has no CPU window. This puts a white bar into that
 * buffer with EDMAC from a RAM template, so one photo proves whether the saved
 * .JPG comes from there. */
/* 0 = grade the whole frame; N>0 = only the first N strips (diagnostics: find the
 * point where the LiveView pipeline starts to complain). */
CONFIG_INT("yuvhook.strips_max", yh_strips_max, 0);
/* The MEMIF dynamic window is a global resource and cli() only masks interrupts
 * on one core, so borrowing it while Canon runs on the other core is not proven
 * safe. Grading through it therefore needs an explicit opt-in. */
CONFIG_INT("yuvhook.win", yh_win_on, 0);
/* Copy engine: 0 = MEMIF window (CPU through device memory, slow), 1 = EDMAC
 * (hardware, ~2 GB/s). rd/wr are passed per copy so a channel pair Canon does
 * not use can be tried from the menu without rebuilding. Canon's own memory-to-
 * memory path 0 is rd 66 -> wr 9, which is why ML's default rd 66 collides. */
CONFIG_INT("yuvhook.copy",  yh_copy_m2m, 0);
CONFIG_INT("yuvhook.rdch",  yh_rdch, 67);
CONFIG_INT("yuvhook.wrch",  yh_wrch, 7);
CONFIG_INT("yuvhook.mode",  yh_m2m_mode, 2);
/* The trampoline execution self-test swaps SP and runs freshly built Thumb code
 * in a task. On the QEMU model that is fine; on the body the camera died at
 * exactly that step (the live-fire test, which patches and runs the real site,
 * passes on hardware). So executing the stub is now opt-in; arming relies on the
 * byte check of the trampoline instead. 1 = run the execution test. */
CONFIG_INT("yuvhook.armtest", yh_arm_test, 0);

/* ---- in-place apply path (Phase 3) ------------------------------------- *
 * Nothing is written unless every one of these is set and the buffer passes the
 * picture test. They exist so that once phase 1/2 identify the layout, the same
 * module can grade the frame with a cfg edit instead of a rebuild.
 *   yuvhook.apply   1 = grade the frame in place
 *   yuvhook.yaddr   absolute address of the UYVY plane (0 = use yuvhook.ptr_ofs)
 *   yuvhook.ptr_ofs byte offset inside the param_struct holding that pointer
 *   yuvhook.stride  0 = derive from width (2 * width)
 *   yuvhook.width   0 = refuse (geometry must be known before writing)
 *   yuvhook.height
 *   yuvhook.grain / hal / halradius / hal_tint_r|g|b / bars_num / bars_den
 */
CONFIG_INT("yuvhook.apply",    yh_apply_on,   0);
/* 0 = packed UYVY (U0 Y0 V0 Y1), 1 = NV12 (Y + UV at half height),
 * 2 = NV16 (Y + UV at full height). The read-only probe reports all of them. */
CONFIG_INT("yuvhook.fmt",      yh_fmt,        0);
CONFIG_INT("yuvhook.yaddr",    yh_yaddr,      0);
CONFIG_INT("yuvhook.ptr_ofs",  yh_ptr_ofs,   -1);
CONFIG_INT("yuvhook.stride",   yh_stride,     0);
CONFIG_INT("yuvhook.width",    yh_width,      0);
CONFIG_INT("yuvhook.height",   yh_height,     0);
CONFIG_INT("yuvhook.grain",    yh_grain,     18);
CONFIG_INT("yuvhook.hal",      yh_hal,       48);
CONFIG_INT("yuvhook.halradius",yh_hal_radius, 10);
CONFIG_INT("yuvhook.bars_num", yh_bars_num,   0);
CONFIG_INT("yuvhook.bars_den", yh_bars_den,   0);

/* The 8 bytes we replace; also the first 8 bytes of the trampoline. */
const uint8_t yh_orig[8] = { 0xF8, 0xB5, 0x0D, 0x00, 0x16, 0x46, 0x04, 0x46 };

/* Trampoline: 16 bytes, 8-aligned so that the `ldr.w pc,[pc,#0]` at +8 reads
 * its literal from +12 (Align(PC,4) == tramp+12). */
uint32_t yh_tramp[4] __attribute__((aligned(8)));

/* Live-fire site: Canon's own debug-log function. It is called constantly, its
 * prologue is `push {r0,r1,r2,r3}` + `stmdb sp!, {r4..r9,sl,fp,lr}` + `mov sl,r1`
 * (all position independent, and the 8 bytes end exactly on an instruction
 * boundary), so replaying it from RAM is semantically identical. Patching it
 * proves the whole mechanism - apply_patches, trampoline, handler entry and the
 * return path - on real Canon code, without a frame being taken. */
const uint8_t yh_test_orig[8] = { 0x0F, 0xB4, 0x2D, 0xE9, 0xF0, 0x4F, 0x8A, 0x46 };
uint32_t yh_ttramp[4] __attribute__((aligned(8)));
/* The handler resumes through whichever trampoline is currently installed. Only
 * one site is ever patched at a time, so a single pointer is enough. */
uint32_t *yh_cur_tramp = yh_tramp;

/* Synthetic frame shared by the self-tests — heap-allocated only when
 * yuvhook.selftest=1 runs (saves 353 KB of permanent BSS on real camera!). */
uint8_t *yh_st_frame;
uint8_t *yh_st_before;
uint32_t yh_st_nsample;

uint8_t  yh_hook_mem[8] __attribute__((aligned(8)));
struct function_hook_patch yh_fpatch;
struct patch yh_patch;

volatile int      yh_armed;
volatile int      yh_paused;      /* set while the menu dumps          */
volatile uint32_t yh_calls;       /* SetJpegEncodePath calls seen      */
volatile uint32_t yh_seen_pid;    /* last path id seen                 */
volatile uint32_t yh_seen_tag;    /* last tag pointer seen             */
volatile uint32_t yh_cpacr;       /* CPACR: CP10/CP11 (VFP/NEON) bits  */
volatile int      yh_selftest_rc = -1;   /* 0 = trampoline mechanics OK */
uint8_t          *yh_scratch;            /* alloc'd in arm(), never in handler */
uint32_t          yh_scratch_sz;
uint8_t          *yh_strip;              /* 32-row EDMAC staging buffer (384 KB) */
uint8_t          *yh_strip_alloc;        /* raw malloc pointer (yh_strip is 32-byte aligned) */
uint32_t          yh_strip_sz;
volatile uint32_t yh_last_ch3_lo;        /* dedup: avoid double-grading same shot */
volatile uint32_t yh_last_ch3_ms;
volatile uint32_t yh_applied;            /* frames graded                */
volatile uint32_t yh_apply_ms;           /* cost of the last frame       */
volatile uint32_t yh_ms_read;            /* EDMAC Ch3 -> strip, total    */
volatile uint32_t yh_ms_kernel;          /* grain/halation kernel, total */
volatile uint32_t yh_ms_write;           /* strip -> Ch3, total          */
volatile uint32_t yh_flushed_applied;   /* grade count already on SD */
volatile uint32_t yh_flushed_seen;      /* attempts already on SD     */
volatile uint32_t yh_win_desc;           /* L1 descriptor of the window  */
volatile uint32_t yh_win_base;
volatile int      yh_busy;               /* grade in progress right now */
/* Wall-clock budget for one frame. LiveView must keep getting the CPU: a grade that
 * runs for seconds starves SensorDriver and ends in Prima::SensorDriverState.c:2858
 * (INT-10h). Past this budget the halation passes are dropped for the frame and only
 * grain is applied. 0 = no limit (debug). */
CONFIG_INT("yuvhook.budget_ms", yh_budget_ms, 700);
/* 1 = apply halation per strip (one read of the frame) instead of building a full-frame
 * glow map first (two reads). The seamless version costs a whole extra 48 MB EDMAC pass -
 * measured 445 ms - which is what forced halation to be dropped every frame. The local
 * version can seam at strip boundaries, so it trades a little quality for being usable. */
CONFIG_INT("yuvhook.hal1pass", yh_hal1pass, 1);
/* Opt-in NEON kernels (yh_neon.c). OFF by default: the body reports
 * cpacr=0xC0000000, i.e. CP10/CP11 are not granted, and there is no proof DIGIC X has
 * NEON at all. With this at 1 the module still runs the CPACR/MVFR probe at arm time and
 * only uses the vector path if the probe says the unit is there and usable; otherwise it
 * logs the reason and stays scalar. */
CONFIG_INT("yuvhook.neon", yh_neon_on, 0);
/* After this many consecutive skipped frames, let halation through once as a probe so a
 * bad estimate cannot disable it for the rest of the session. */
int yh_tile_baked;                    /* noise tile already generated */
int yh_last_total_ms;                 /* previous frame, to predict this one */
int yh_base_ms;                       /* frame cost without halation        */
int yh_hal_extra_ms;                  /* measured halation surcharge        */
int yh_hal_skips_in_row;               /* consecutive skipped frames         */
volatile int      yh_neon_use;        /* NEON kernels proven usable at arm */
/* DryOS msleep(1) rounds up to the tick, which on this body can be ~10 ms. With one
 * yield every 4 strips a 4000-row frame has 21 yields, i.e. up to 210 ms of pure
 * sleeping - measured as the gap between last_ms and read+kernel+write. The tick is
 * measured once at arm and the yield interval follows from it. */
int               yh_sleep_tick_ms = 1;
uint32_t          yh_sleeps;          /* yields in the last frame */
uint32_t          yh_sleep_ms;        /* time spent yielding, last frame */
uint32_t          yh_hal_pass_ms;     /* duration of pass 1 (glow) */
uint32_t          yh_hal_skipped;     /* frames where halation was dropped */
uint32_t          yh_budget_hits;     /* frames cut short by the budget */
/* yh_neon.c (compiled with -mfpu=neon; every entry point checks yh_neon_ready()). */
extern void yh_neon_grain_cell2(uint8_t *strip, int stride, int w, int sh, int y0,
                                const uint8_t *tile, int amp, unsigned seed);
volatile int32_t  yh_apply_rc;           /* last result / refusal code   */
volatile uint32_t yh_apply_addr;         /* buffer that was graded       */
volatile uint32_t yh_apply_seen;         /* frames offered to the applier */


struct yh_cap yh_caps[YH_CAP_MAX];
volatile int yh_ncap;

/* The original SetJpegEncodePath signature: (path_id, &param_struct, tag). */


/* ------------------------------------------------------------------ */
/* menu                                                                */
/* ------------------------------------------------------------------ */

static MENU_SELECT_FUNC(yh_sel_arm)   { (void)priv; (void)delta; yh_arm("arm(menu)"); }
static MENU_SELECT_FUNC(yh_sel_test)
{
    (void)priv; (void)delta;
    yh_build_tramp();
    if (!yh_tramp_ok())
    {
        NotifyBox(4000, "yuvhook: trampoline bytes BAD");
        return;
    }
    /* Executing the stub is what killed the body before the L1 clean fix; it
     * stays opt-in and needs LiveView off (review F1/F3). */
    if (!yh_arm_test)
    {
        NotifyBox(4500, "yuvhook: trampoline bytes ok\n(execution test off: armtest=0)");
        return;
    }
    if (lv)
    {
        NotifyBox(4500, "yuvhook: turn LiveView off for the\nexecution test");
        return;
    }
    yh_selftest_rc = yh_selftest();
    if (yh_selftest_rc == 0)
        NotifyBox(4000, "yuvhook: trampoline OK\n(stack + flags + PC literal)");
    else
        NotifyBox(5000, "yuvhook: trampoline FAILED rc=%d", (int)yh_selftest_rc);
}
static MENU_SELECT_FUNC(yh_sel_disarm)
{
    (void)priv; (void)delta;
    yh_disarm();
    yh_free_buffers();      /* menu Disarm must actually give the 637 KB back */
}
/* Read-only: look at the configured buffer and report what it seems to be.
 * This is the phase-2 half that cannot damage anything, and it is what tells us
 * whether a candidate pointer is really the frame. */
/* Read-only report on a candidate address: both interpretations, because the
 * layout is exactly what phase 1/2 has to decide. Shared by the menu action and
 * the boot self-test so the same text is what the card produces. */
static void yh_picture_report_n(uint32_t addr, uint32_t probe, char *b, int sz)
{
    uint32_t st;
    int mc, md, sp;
    yh_plane pl;
    int pmc, pmd, psp, fmt;

    yh_uyvy_stats((const void *)(uintptr_t)addr, probe, &mc, &md, &sp);
    st = yh_uyvy_detect_stride((const void *)(uintptr_t)addr, probe, probe);

    fmt = (yh_fmt == YH_FMT_NV12) ? YH_FMT_NV12 : YH_FMT_NV16;
    memset(&pl, 0, sizeof pl);
    pl.fmt = fmt;
    pl.y = (uint8_t *)(uintptr_t)addr;
    pl.bytes = probe;
    /* The planar report needs a stride and a height to size its chroma plane; use
     * the operator's, else the packed detection divided by two, else assume the
     * width is a known still size and take the height from the table. */
    pl.y_stride = (yh_stride > 0 && yh_fmt != YH_FMT_UYVY) ? (int)yh_stride
                                                           : (int)(st ? st / 2u : 0u);
    if (pl.y_stride < 64) pl.y_stride = (int)probe / 4096;
    pl.uv = pl.y + (size_t)pl.y_stride * (size_t)(yh_height > 0 ? yh_height : 1024);
    pl.uv_stride = pl.y_stride;
    pl.w = pl.y_stride;
    pl.h = (yh_height > 0) ? (int)yh_height : yh_planar_plane_height((uint32_t)pl.y_stride);
    if (pl.h < 2) pl.h = 1024;
    yh_planar_stats(&pl, probe, &pmc, &pmd, &psp);

    snprintf(b, sz,
             "probe %08X\n"
             "UYVY: c%d d%d s%d stride %d %s\n"
             "%s: c%d d%d s%d %s",
             (unsigned)addr, mc, md, sp, (int)st,
             yh_uyvy_is_picture((const void *)(uintptr_t)addr, probe) ? "PICTURE" : "-",
             (fmt == YH_FMT_NV12) ? "NV12" : "NV16", pmc, pmd, psp,
             yh_planar_is_picture(&pl, probe) ? "PICTURE" : "-");
}

/* Probe window for the menu: the configured geometry when there is one, else the
 * biggest safe window. */
static uint32_t yh_probe_bytes(void)
{
    uint32_t probe = (uint32_t)yh_stride * (uint32_t)(yh_height > 0 ? yh_height : 2048);
    if (!probe || probe > (8u << 20)) probe = 8u << 20;
    return probe;
}

static void yh_picture_report(uint32_t addr, char *b, int sz)
{
    yh_picture_report_n(addr, yh_probe_bytes(), b, sz);
}

static MENU_SELECT_FUNC(yh_sel_probe)
{
    uint32_t addr = (uint32_t)yh_yaddr;
    char b[256];

    (void)priv; (void)delta;
    if (!addr) { NotifyBox(3000, "yuvhook: set yuvhook.yaddr first"); return; }

    yh_picture_report(addr, b, sizeof(b));
    NotifyBox(6000, "%s", b);
}

static MENU_SELECT_FUNC(yh_fmt_uyvy) { (void)priv; (void)delta; yh_fmt = YH_FMT_UYVY; NotifyBox(1500, "format: UYVY (packed)"); }
static MENU_SELECT_FUNC(yh_fmt_nv12) { (void)priv; (void)delta; yh_fmt = YH_FMT_NV12; NotifyBox(1500, "format: NV12"); }
static MENU_SELECT_FUNC(yh_fmt_nv16) { (void)priv; (void)delta; yh_fmt = YH_FMT_NV16; NotifyBox(1500, "format: NV16"); }

static MENU_SELECT_FUNC(yh_bars_off)   { (void)priv; (void)delta; yh_bars_num = 0; yh_bars_den = 0; NotifyBox(1500, "bars: off"); }
static MENU_SELECT_FUNC(yh_bars_xpan)  { (void)priv; (void)delta; yh_bars_num = 271; yh_bars_den = 100; NotifyBox(1500, "bars: 2.71:1 (XPan)"); }
static MENU_SELECT_FUNC(yh_bars_239)   { (void)priv; (void)delta; yh_bars_num = 239; yh_bars_den = 100; NotifyBox(1500, "bars: 2.39:1"); }
static MENU_SELECT_FUNC(yh_bars_169)   { (void)priv; (void)delta; yh_bars_num = 16;  yh_bars_den = 9;   NotifyBox(1500, "bars: 16:9"); }

static MENU_SELECT_FUNC(yh_sel_clear)
{
    (void)priv; (void)delta;
    yh_ncap = 0;
    yh_calls = 0;
    NotifyBox(2000, "yuvhook: capture cleared");
}


static MENU_SELECT_FUNC(yh_sel_dump)
{
    FILE *f;
    (void)priv; (void)delta;

    f = FIO_CreateFile("ML/LOGS/YUVHOOK.LOG");
    if (!f) { NotifyBox(3000, "yuvhook: cannot create YUVHOOK.LOG"); return; }

    yh_paused = 1;      /* stop capture so the buffer cannot change mid-dump */
    yh_dump_capture(f);
    yh_paused = 0;
    FIO_CloseFile(f);
    NotifyBox(4000, "yuvhook: %d capture(s) -> YUVHOOK.LOG", (int)yh_ncap);
}


static MENU_SELECT_FUNC(yh_sel_state)
{
    (void)priv; (void)delta;
    NotifyBox(6000, "yh:%s arm=%d calls=%d caps=%d\ngraded=%d %dms rc=%d win=%d",
              yh_armed ? "ARMED" : "off", (int)yh_armed, (int)yh_calls, (int)yh_ncap,
              (int)yh_applied, (int)yh_apply_ms, (int)yh_apply_rc, (int)yh_win_on);
}


/* Menu update runs in the menu task, so it is the safe place to persist the
 * results of the last shot without asking the user to press anything. */

static MENU_UPDATE_FUNC(yh_upd_state)
{
    /* Never perform SD FIO inside MENU_UPDATE_FUNC. */
    MENU_SET_VALUE("%s calls=%d caps=%d graded=%d %dms rc=%d",
                   yh_armed ? "ARMED" : "off", (unsigned)yh_calls, (int)yh_ncap,
                   (int)yh_applied, (int)yh_apply_ms, (int)yh_apply_rc);
}

static struct menu_entry yh_sub_menu[] =
{
    {
        .name = "STATUS (calls/graded/ms)",
        .select = yh_sel_state,
        .update = yh_upd_state,
        .help = "Press to show: armed, calls, captures, graded frames, last grade time in ms, last "
                "return code.",
    },
    {
        .name = "Arm hook (read-only)",
        .select = yh_sel_arm,
        .help = "Patch SetJpegEncodePath (0xE017280C) with the RAM trampoline and capture its "
                "param_struct. Image data is NOT modified in this phase.",
    },
    {
        .name = "Live test hook (log site)",
        .select = yh_sel_testhook,
        .help = "Patch Canon's debug-log function, call it three times through the hook, then restore "
                "it. Proves apply_patches + trampoline + handler entry against real Canon code "
                "without taking a photo. Writes ML/LOGS/YUVHOOK_TESTHOOK.LOG.",
    },
    {
        .name = "Self-test trampoline",
        .select = yh_sel_test,
        .help = "Runs the same 4 replayed instructions + PC literal against a 4-instruction "
                "stub and checks flags/stack. Never reaches Canon's function body.",
    },
    {
        .name = "Probe captured buffers -> SD",
        .select = yh_sel_probe_ibus,
        .help = "Follow the 64-bit (lo,hi) buffers Canon passed, map each DRAM channel to its CPU "
                "window (ch1 lo, ch2 lo+0x20000000, ch3 via exmem_dram3_read32) and measure "
                "picture stats + stride. Writes ML/LOGS/YUVHOOK_PROBE.LOG.",
    },
    {
        .name = "Disarm hook",
        .select = yh_sel_disarm,
        .help = "Restore the original 8 bytes at 0xE017280C.",
    },
    {
        .name = "Grade frame (Phase 3)",
        .priv = &yh_apply_on,
        .max = 1,
        .choices = (const char *[]) { "OFF", "ON" },
        .help = "Grade the configured YUV plane in place. Needs a buffer address (or ptr offset) "
                "and geometry; refuses anything that does not pass the picture test.",
    },
    {
        .name = "Grain level",
        .priv = &yh_grain,
        .min = 0,
        .max = 100,
    },
    {
        .name = "Halation level",
        .priv = &yh_hal,
        .min = 0,
        .max = 400,
    },
    {
        .name = "Halation radius",
        .priv = &yh_hal_radius,
        .min = 1,
        .max = 48,
    },
    {
        .name = "Buffer address",
        .priv = &yh_yaddr,
        .help = "Absolute address of the UYVY plane (decimal). 0 = use the pointer offset below.",
    },
    {
        .name = "Pointer offset in param",
        .priv = &yh_ptr_ofs,
        .help = "Byte offset inside SetJpegEncodePath's param_struct that holds the plane pointer "
                "(-1 = use the absolute address).",
    },
    {
        .name = "Test pattern (white/orange square)",
        .priv = &yh_tp_on,
        .max = 1,
        .choices = (const char *[]) { "OFF", "ON" },
        .help = "Paint a 128x128 square at (64,64) of the buffer below inside the hook, through the "
                "uncached alias. If it appears in the saved JPG, that buffer is the one the hardware "
                "JPEG encoder reads. A few KB, no cache flush, never while recording.",
    },
    {
        .name = "Test pattern address",
        .priv = &yh_tp_addr,
        .help = "CPU address of the candidate UYVY plane for the test square (decimal, e.g. 793460736 "
                "for 0x2F654000).",
    },
    {
        .name = "Use MEMIF window (unproven)",
        .priv = &yh_win_on,
        .max = 1,
        .choices = (const char *[]) { "OFF", "ON" },
        .help = "Grade DRAM Ch3 through a borrowed MEMIF dynamic window. OFF by default: the window "
                "is a global resource, cli() only masks one core, and this path has never completed "
                "a graded shot on the body yet.",
    },
    {
        .name = "Copy via EDMAC (else MEMIF window)",
        .priv = &yh_copy_m2m,
        .max = 1,
        .choices = (const char *[]) { "OFF", "ON" },
        .help = "ON moves the strip with hardware EDMAC instead of copying it through the MEMIF "
                "window, which is tens of times faster and is the only way a 24 MP frame fits in the "
                "time Canon's develop task tolerates.",
    },
    {
        .name = "EDMAC read channel",
        .priv = &yh_rdch,
        .min = 55,
        .max = 67,
        .help = "Esub1 read channel. Canon's memory-to-memory path 0 uses 66, so 67 is tried first.",
    },
    {
        .name = "EDMAC write channel",
        .priv = &yh_wrch,
        .min = 1,
        .max = 18,
        .help = "Esub1 write channel. Canon path 0 uses 9.",
    },
    {
        .name = "EDMAC transfer mode",
        .priv = &yh_m2m_mode,
        .min = 0,
        .max = 3,
        .help = "0 = 16-bit, 1 = 32-bit, 2 = 64-bit (fastest, 1.75-2 GB/s measured), 3 = 128-bit. "
                "Channels that do not support the mode are refused instead of asserting.",
    },
    {
        .name = "Max strips (0 = whole frame)",
        .priv = &yh_strips_max,
        .min = 0,
        .max = 130,
        .help = "Diagnostics: grade only the first N strips of 32 rows. 0 grades the whole frame. "
                "Start small if a full-frame pass ever shows a queue/assert error.",
    },
    {
        .name = "Stride",
        .priv = &yh_stride,
        .min = 0,
        .max = 16384,
        .help = "Bytes per row; 0 = derive from width, or detect it from the picture.",
    },
    {
        .name = "Width",
        .priv = &yh_width,
        .min = 0,
        .max = 8192,
    },
    {
        .name = "Height",
        .priv = &yh_height,
        .min = 0,
        .max = 8192,
    },
    {
        .name = "Format: UYVY",
        .select = yh_fmt_uyvy,
        .help = "The plane is packed U0 Y0 V0 Y1 at stride 2*width (the layout the 6D port "
                "confirmed). Picture test reports which layout this buffer looks like.",
    },
    {
        .name = "Format: NV12",
        .select = yh_fmt_nv12,
        .help = "Planar: Y plane, then interleaved UV at half height.",
    },
    {
        .name = "Format: NV16",
        .select = yh_fmt_nv16,
        .help = "Planar: Y plane, then interleaved UV at full height.",
    },
    {
        .name = "Bars: off",
        .select = yh_bars_off,
    },
    {
        .name = "Bars: 2.71:1 (XPan)",
        .select = yh_bars_xpan,
    },
    {
        .name = "Bars: 2.39:1",
        .select = yh_bars_239,
    },
    {
        .name = "Bars: 16:9",
        .select = yh_bars_169,
    },
    {
        .name = "Picture test (read-only)",
        .select = yh_sel_probe,
        .help = "Reads yuvhook.yaddr and reports chroma/detail/spread, the detected stride and "
                "whether it looks like a picture. Writes nothing.",
    },
    {
        .name = "Dump capture -> SD",
        .select = yh_sel_dump,
        .help = "Write the captured param_struct(s) to ML/LOGS/YUVHOOK.LOG.",
    },
    {
        .name = "Clear capture",
        .select = yh_sel_clear,
        .help = "Forget the captured param_struct(s); the hook stays installed.",
    },
    MENU_EOL,
};

static struct menu_entry yh_menu[] =
{
    {
        .name = "yuvhook",
        .select = menu_open_submenu,
        .help = "Phase 0/1: in-shutter YUV hook probe for grain/halation (read-only capture).",
        .children = yh_sub_menu,
    },
};

/* ------------------------------------------------------------------ */
/* module hooks                                                        */
/* ------------------------------------------------------------------ */

/* End-to-end capture test, used with yuvhook.selftest = 1.
 *
 * It builds a synthetic UYVY frame that passes the picture test, a fake
 * param_struct whose word 4 points at it (the shape we expect from the real
 * one), runs the REAL capture path, and dumps it through the REAL dump code into
 * YUVHOOK_CAP.LOG. scripts/analyze_yuvhook.py then has to find the address from
 * that file - which is the whole chain that will run on the card, verified here
 * without a camera.
 */

static void yh_selftest_capture(void)
{
    uint32_t param[YH_PARAM_WORDS];
    FILE *f;
    int x, y;

    /* a picture: horizontal luma gradient, mild chroma, some vertical detail */
    for (y = 0; y < YH_SELFTEST_FRAME_H; y++)
    {
        for (x = 0; x < YH_SELFTEST_FRAME_W; x++)
        {
            uint8_t *p = yh_st_frame + ((size_t)y * YH_SELFTEST_FRAME_W + x) * 2;
            p[0] = (uint8_t)((x * 5) & 0x1F);                 /* U: small, signed */
            p[1] = (uint8_t)(20 + (x * 200) / YH_SELFTEST_FRAME_W + (y & 15));
            if ((x & 1) == 0) p[2] = (uint8_t)((y * 3) & 0x1F);
        }
    }

    /* param_struct: junk everywhere, the frame at word 4, and a bogus pointer */
    for (y = 0; y < YH_PARAM_WORDS; y++) param[y] = 0xDEAD0000u + (uint32_t)y;
    param[4] = (uint32_t)(uintptr_t)yh_st_frame;
    param[7] = 0x12340000u;                  /* not a legal DRAM pointer here */

    yh_ncap = 0;
    yh_capture(0u, param, YH_TAG_SET);
    /* the "after" half: pretend Canon wrote the same pointer into word 12 */
    if (yh_ncap > 0)
    {
        int i;
        for (i = 0; i < YH_PARAM_WORDS; i++)
            yh_caps[0].w_after[i] = yh_caps[0].w[i];
        yh_caps[0].w_after[12] = (uint32_t)(uintptr_t)yh_st_frame;
    }

    f = FIO_CreateFile("ML/LOGS/YUVHOOK_CAP.LOG");
    if (f)
    {
        yh_dump_capture(f);
        FIO_CloseFile(f);
    }
    yh_ncap = 0;                              /* leave nothing behind */

    /* Same test again, but through the *apply* path the card will use: set the
     * cfg the way the menu would, point it at this synthetic frame, grade it and
     * report how much grain actually landed. This exercises yh_try_apply(),
     * including the picture test, the geometry checks and the ARMv7 kernel. */
    {
        uint32_t dbg_param[4] = { 0, 0, 0, 0 };
        int save_fmt = yh_fmt, save_w = yh_width, save_h = yh_height;
        int save_st = yh_stride, save_g = yh_grain, save_hal = yh_hal, save_on = yh_apply_on;
        uint32_t save_addr = yh_yaddr;
        uint8_t *save_scratch = yh_scratch;
        uint32_t save_ssz = yh_scratch_sz;
        int rc;
        long sum = 0, n = 0;
        int i;

        /* Keep the gradient: flattening the luma would drop `spread` to 0 and the
         * picture test would (correctly) refuse to touch the frame. Instead,
         * sample every 16th luma value before grading and compare afterwards. */
        {
            int npix = YH_SELFTEST_FRAME_W * YH_SELFTEST_FRAME_H;
            int sidx = 0;
            for (i = 0; i < npix && sidx < (int)YH_SELFTEST_BEFORE_SZ; i += 16)
                yh_st_before[sidx++] = yh_st_frame[(size_t)i * 2 + 1];
            yh_st_nsample = (uint32_t)sidx;
        }

        yh_fmt = YH_FMT_UYVY;
        yh_yaddr = (uint32_t)(uintptr_t)yh_st_frame;
        yh_stride = YH_SELFTEST_FRAME_W * 2;
        yh_width = YH_SELFTEST_FRAME_W;
        yh_height = YH_SELFTEST_FRAME_H;
        yh_grain = 30;
        yh_hal = 0;
        yh_apply_on = 1;
        yh_scratch = malloc(yh_uyvy_scratch_size(YH_SELFTEST_FRAME_W, YH_SELFTEST_FRAME_H));  /* freed with free() */
        yh_scratch_sz = yh_scratch ? yh_uyvy_scratch_size(YH_SELFTEST_FRAME_W, YH_SELFTEST_FRAME_H) : 0;

        rc = yh_try_apply(dbg_param);

        if (rc == 0)
        {
            int npix = YH_SELFTEST_FRAME_W * YH_SELFTEST_FRAME_H;
            int sidx = 0;
            for (i = 0; i < npix && sidx < (int)yh_st_nsample; i += 16)
            {
                int d = (int)yh_st_frame[(size_t)i * 2 + 1] - (int)yh_st_before[sidx++];
                if (d < 0) d = -d;
                sum += d;
                n++;
            }
        }

        if (yh_scratch) { free(yh_scratch); }   /* malloc'd above, not fio_malloc */
        yh_fmt = save_fmt; yh_width = save_w; yh_height = save_h;
        yh_stride = save_st; yh_grain = save_g; yh_hal = save_hal;
        yh_apply_on = save_on; yh_yaddr = save_addr;
        yh_scratch = save_scratch; yh_scratch_sz = save_ssz;

        f = FIO_CreateFile("ML/LOGS/YUVHOOK_APPLY.LOG");
        if (f)
        {
            char b[256];
            int len = snprintf(b, sizeof(b),
                               "yuvhook: apply selftest rc=%d mean_abs_delta_x16=%d "
                               "(expect 40..90 for grain 30) ms=%d\n",
                               rc, (int)(n ? (sum * 16) / n : 0), (int)yh_apply_ms);
            FIO_WriteFile(f, b, len);
            FIO_CloseFile(f);
        }
    }
}

static unsigned int yh_init(void)
{
    yh_cpacr = yh_cp15_cpacr();

    menu_add("Debug", yh_menu, COUNT(yh_menu));
#ifdef YUVHOOK_BOOT_RUN
    if (yh_selftest_boot)
    {
        FILE *f;
        char b[256];
        int n;
        yh_st_frame  = malloc(YH_SELFTEST_FRAME_W * YH_SELFTEST_FRAME_H * 2u);
        yh_st_before = malloc(YH_SELFTEST_BEFORE_SZ);
        yh_selftest_rc = yh_arm_test ? yh_selftest() : 0;
        f = FIO_CreateFile("ML/LOGS/YUVHOOK.LOG");
        if (f)
        {
            uint32_t ks = YH_NOISE_TILE * YH_NOISE_TILE + 2u * 16u * 16u + 256u;
            uint8_t *kf = malloc(128u * 64u * 2u);
            uint8_t *ksc = malloc(ks);
            int krn = yh_kernel_selftest(kf, ksc, ks);
            free(kf); free(ksc);
            uint32_t np[4] = { 0, 0, 0, 0 };
            int nrc = yh_neon_probe_on ? yh_kernel_neon_probe(np) : -99;
            /* Verdict from the raw words: CP10/CP11 are bits 23:20 of CPACR, and MVFR1
             * only reports NEON when A_INT/A_LDST are non-zero. Reading bits 7:0 was the
             * bug in the previous two rounds (R3-3). */
            int have_fp = ((np[0] >> 20) & 0xFu) == 0xFu;
            int have_neon = have_fp && ((np[3] >> 8) & 0xFFu) != 0u && np[2] != 0u;
            n = snprintf(b, sizeof(b),
                         "yuvhook: boot selftest rc=%d cpacr=%08X kernel=%d (expect 40..90)"
                         " neon_rc=%d (%s) cpacr_after=%08X cpacr_before=%08X mvfr0=%08X mvfr1=%08X\n",
                         (int)yh_selftest_rc, (unsigned)yh_cpacr, krn, nrc,
                         nrc == -99 ? "probe off"
                                    : (nrc != 0 ? "probe skipped"
                                                : (have_neon ? "NEON present"
                                                             : (have_fp ? "VFP only, no NEON"
                                                                        : "no FPU/NEON"))),
                         (unsigned)np[0], (unsigned)np[1], (unsigned)np[2], (unsigned)np[3]);
            if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
            FIO_WriteFile(f, b, n);
            n = snprintf(b, sizeof(b),
                         "yuvhook: tramp=%08X %08X %08X %08X stub=%08X %08X %08X %08X\n",
                         (unsigned)yh_test_tramp[0], (unsigned)yh_test_tramp[1],
                         (unsigned)yh_test_tramp[2], (unsigned)yh_test_tramp[3],
                         (unsigned)yh_test_resume[0], (unsigned)yh_test_resume[1],
                         (unsigned)yh_test_resume[2], (unsigned)yh_test_resume[3]);
            FIO_WriteFile(f, b, n);
            FIO_CloseFile(f);
        }
        if (yh_st_frame && yh_st_before)
        {
            yh_selftest_capture();                /* capture -> dump -> analyser chain */
            {
                /* Exercise the read-only report path too (the code the "Picture test"
                 * menu item runs), on the synthetic frame. */
                char pb[320];
                FILE *pf = FIO_CreateFile("ML/LOGS/YUVHOOK_PROBE.LOG");
                yh_picture_report_n((uint32_t)(uintptr_t)yh_st_frame,
                                    (uint32_t)(YH_SELFTEST_FRAME_W * YH_SELFTEST_FRAME_H * 2),
                                    pb, sizeof(pb));
                if (pf)
                {
                    FIO_WriteFile(pf, pb, (uint32_t)strlen(pb));
                    FIO_WriteFile(pf, "\n", 1);
                    FIO_CloseFile(pf);
                }
            }
        }
        if (yh_st_frame)  { free(yh_st_frame);  yh_st_frame = 0; }
        if (yh_st_before) { free(yh_st_before); yh_st_before = 0; }
        {
            /* Live-fire: patch Canon's log function, call it through the hook and
             * restore it. Only in selftest mode, because it touches real Canon
             * code; the result goes next to the other test logs. */
            int t0 = 0, t1 = 0, t2 = 0, t3 = 0, trc = yh_testhook_run(&t0, &t1, &t2, &t3);
            FILE *tf = FIO_CreateFile("ML/LOGS/YUVHOOK_TESTHOOK.LOG");
            if (tf)
            {
                char tb[220];
                int tn = snprintf(tb, sizeof(tb),
                                  "yuvhook: live-fire testhook rc=%d calls=%d ret=%d,%d,%d "
                                  "capture=%s restored=%08X %08X (orig 0FB42DE9 4F468A46)\n",
                                  trc, (int)yh_calls, t0, t1, t2,
                                  t3 ? "ok" : "MISSING",
                                  (unsigned)yh_rd32(YH_TEST_ADDR),
                                  (unsigned)yh_rd32(YH_TEST_ADDR + 4u));
                FIO_WriteFile(tf, tb, tn);
                FIO_CloseFile(tf);
            }
        }
    }

    if (yh_autoarm && yh_selftest_boot)
    {
        int arm_rc = yh_arm("arm(init)");
        if (yh_selftest_boot)
        {
            /* Test mode: record what the ROM page contains after the patch and
             * after disarming, then leave the hook off. This is what proves the
             * MMU patch path end to end inside the QEMU harness. */
            FILE *f;
            char b[256];
            int n;
            f = FIO_CreateFile("ML/LOGS/YUVHOOK_ARM.LOG");
            if (f)
            {
                n = snprintf(b, sizeof(b),
                             "yuvhook: arm rc=%d hook=%08X %08X %08X %08X target=%08X\n",
                             arm_rc, (unsigned)yh_rd32(YH_HOOK_ADDR),
                             (unsigned)yh_rd32(YH_HOOK_ADDR + 4u),
                             (unsigned)yh_rd32(YH_HOOK_ADDR + 8u),
                             (unsigned)yh_rd32(YH_HOOK_ADDR + 12u),
                             (unsigned)(uintptr_t)&yh_entry);
                FIO_WriteFile(f, b, n);
                yh_disarm();
                yh_free_buffers();
                n = snprintf(b, sizeof(b),
                             "yuvhook: disarm hook=%08X %08X (expected words 000DB5F8 46044616 "
                             "= bytes F8B50D00 16460446)\n",
                             (unsigned)yh_rd32(YH_HOOK_ADDR),
                             (unsigned)yh_rd32(YH_HOOK_ADDR + 4u));
                FIO_WriteFile(f, b, n);
                FIO_CloseFile(f);
            }
        }
    }
#endif
    return 0;
}

static unsigned int yh_deinit(void)
{
    int i;
    for (i = 0; i < 60 && yh_busy; i++) msleep(50);
    if (yh_busy) return 0; /* avoid unloading while Canon develop hook is inside module */
    if (!RECORDING)
        yh_disarm();
    yh_free_buffers();
    yh_release_pending();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(yh_init)
    MODULE_DEINIT(yh_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SHOOT_TASK, yh_shoot_cbr, 0)
    MODULE_CBR(CBR_SECONDS_CLOCK, yh_seconds_cbr, 0)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(yh_autoarm)
    MODULE_CONFIG(yh_selftest_boot)
    MODULE_CONFIG(yh_neon_probe_on)
    MODULE_CONFIG(yh_neon_on)
    MODULE_CONFIG(yh_budget_ms)
    MODULE_CONFIG(yh_hal1pass)
    MODULE_CONFIG(yh_arm_lv)
    MODULE_CONFIG(yh_apply_auto_on)
    MODULE_CONFIG(yh_tp_on)
    MODULE_CONFIG(yh_tp_addr)
    MODULE_CONFIG(yh_strips_max)
    MODULE_CONFIG(yh_win_on)
    MODULE_CONFIG(yh_copy_m2m)
    MODULE_CONFIG(yh_rdch)
    MODULE_CONFIG(yh_wrch)
    MODULE_CONFIG(yh_m2m_mode)
    MODULE_CONFIG(yh_arm_test)
    MODULE_CONFIG(yh_apply_on)
    MODULE_CONFIG(yh_fmt)
    MODULE_CONFIG(yh_yaddr)
    MODULE_CONFIG(yh_ptr_ofs)
    MODULE_CONFIG(yh_stride)
    MODULE_CONFIG(yh_width)
    MODULE_CONFIG(yh_height)
    MODULE_CONFIG(yh_grain)
    MODULE_CONFIG(yh_hal)
    MODULE_CONFIG(yh_hal_radius)
    MODULE_CONFIG(yh_bars_num)
    MODULE_CONFIG(yh_bars_den)
MODULE_CONFIGS_END()
