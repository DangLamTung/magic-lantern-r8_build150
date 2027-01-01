/** ogqpmax - narrow the encoder QP range for tall HEVC (Canon EOS R8, FW 1.5.0)
 *
 * Applies only when:
 *  - Movie mode is active and Open Gate slot0 is live, 24-30p or 50/60p (never Photo HEIF).
 *  - User explicitly opts in (ogqpmax.range defaults to 0 = OFF).
 *  - Encoder is stopped (use count AND event object zero, not recording) on two checks.
 *  - ROM & RAM image integrity match FW 1.5.0.
 *
 * R8 safety invariants:
 *  - ZERO task_create() and ZERO FIO in MODULE_INIT.
 *  - Lazy worker start guarded by cli()/sei(); sliced sleeps so deinit joins cleanly.
 *  - Safe r8_strbuf logging; buffer cleared only on successful FIO write.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <stdio.h>
#include <string.h>
#include <propvalues.h>
#include <fio-ml.h>

#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_strbuf.h"

#define ROM_IMG_LEN_ADDR  0xE1D11EC8u
#define ROM_IMG           0xE1D11ECCu
#define IMG_LEN           0x5A5F8u
#define RAM_IMG_PTR       0x00012404u   /* set by 0xE0536E28 at boot */
#define ENC_USE_COUNT     0x00004F20u   /* 0xE05B7608 ++ / 0xE05B77B0 -- */
#define ENC_EVENT_OBJ     0x0001C888u   /* set 0xE05E1346 before start, cleared 0xE05E1372 after stop */

/* Open Gate state words verified by ogate */
#define OG_SLOT0_MODE_ADDR  0xE1393CD0u

#define OFF_CODE          0x406B8u      /* QcInitParam entry */
#define OFF_CODE_END      0x40980u
#define OFF_A             0x407D4u
#define OFF_B             0x407F8u
#define BLK_WORDS         3             /* 12 bytes; the last 3 of each stay Canon's */

static const uint32_t img_head[3] = { 0x00000106, 0x60013FB0, 0xA0FFFF01 };
static const uint32_t stock_a[BLK_WORDS] = { 0xC220D660, 0x41E19FA6, 0x5627B24A };
static const uint32_t stock_b[BLK_WORDS] = { 0xB14A38A1, 0x2F254A42, 0xC84168E7 };

struct qp_range { int8_t min, max; };
static const struct qp_range ranges[] = {
    { -7, 51 },     /* 0 = OFF: Canon's stock code */
    { 12, 20 },     /* 1 = QP 12-20 */
    { 10, 24 },     /* 2 = QP 10-24 */
    {  8, 28 },     /* 3 = QP 8-28 */
    { 12, 16 },     /* 4 = QP 12-16 */
    { 16, 20 },     /* 5 = QP 16-20 */
    { 20, 24 },     /* 6 = QP 20-24 */
};
#define NUM_RANGES ((int)(sizeof(ranges) / sizeof(ranges[0])))
#define RANGE_CUSTOM NUM_RANGES     /* menu choice after the fixed ranges */
#define RANGE_CHOICES  (NUM_RANGES + 1)

/* Canon's own limits; min and max stay at least QP_MIN_GAP apart. */
#define QP_LO       (-7)
#define QP_HI       51
#define QP_MIN_GAP  2

/* A state >= 0 is 0 for Canon's stock code, else the live range. */
#define QP_CODE(min, max)   ((((min) + 12) << 8) | ((max) + 12))
#define CODE_MIN(c)         ((((c) >> 8) & 0xFF) - 12)
#define CODE_MAX(c)         (((c) & 0xFF) - 12)

enum {
    ST_CHECKING = -100,
    ST_BAD_ROM,
    ST_NO_IMAGE,
    ST_BAD_RAM,
    ST_UNKNOWN,
};

/* Explicit opt-in: default OFF so users never silently alter encoder QP. */
static CONFIG_INT("ogqpmax.range", ogq_range, 0);
static CONFIG_INT("ogqpmax.min", ogq_min, 12);
static CONFIG_INT("ogqpmax.max", ogq_max, 16);

static volatile int ogq_live = ST_CHECKING;
static volatile int ogq_waiting = 0;
static volatile int ogq_stop = 0;
static volatile int ogq_running = 0;
static int ogq_idle_ticks = 0;
static int ogq_write_failed = 0;

static char ogq_logbuf[2048];
static struct r8_strbuf ogq_sb = { ogq_logbuf, (int)sizeof(ogq_logbuf), 0, 0 };
static int ogq_log_hold = 0;

static inline uint32_t rd32(uint32_t a) { return r8_rd32((uintptr_t)a); }
static inline void wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }

#define ogq_log(fmt, ...) \
    r8_sb_printf(&ogq_sb, "%d ms: " fmt "\n", (int)get_ms_clock(), ## __VA_ARGS__)

static void ogq_flush_log(void)
{
    FILE *f;
    if (ogq_sb.len <= 0 || RECORDING) return;
    if (ogq_log_hold > 0) { ogq_log_hold--; return; }
    f = FIO_CreateFileOrAppend("ML/LOGS/OGQPMAX.LOG");
    if (f)
    {
        if (FIO_WriteFile(f, ogq_sb.buf, ogq_sb.len) == ogq_sb.len)
        {
            r8_sb_init(&ogq_sb, ogq_logbuf, (int)sizeof(ogq_logbuf));
        }
        FIO_CloseFile(f);
    }
}

static int enc_stopped(void)
{
    return rd32(ENC_USE_COUNT) == 0 && rd32(ENC_EVENT_OBJ) == 0;
}

static int clamp_range(int r)
{
    if (r < 0 || r >= RANGE_CHOICES) return 0;
    return r;
}

/* Require Movie mode so Photo-mode HEIF is never touched while slot0 is live. */
static int open_gate_on(void)
{
    return is_movie_mode() &&
           rd32(OG_SLOT0_MODE_ADDR) == 0;
}

static int clamp_int(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static int custom_code(void)
{
    int mn = clamp_int(ogq_min, QP_LO, QP_HI - QP_MIN_GAP);
    int mx = clamp_int(ogq_max, mn + QP_MIN_GAP, QP_HI);
    return QP_CODE(mn, mx);
}

static int wanted_range(void)
{
    int r = clamp_range(ogq_range);
    if (r == 0 || !open_gate_on()) return 0;
    if (r == RANGE_CUSTOM) return custom_code();
    return QP_CODE(ranges[r].min, ranges[r].max);
}

static void make_patch(int code, uint32_t a[BLK_WORDS], uint32_t b[BLK_WORDS])
{
    uint32_t mx, mn;
    int i;

    for (i = 0; i < BLK_WORDS; i++) { a[i] = stock_a[i]; b[i] = stock_b[i]; }
    if (code <= 0) return;

    mx = (uint32_t)(CODE_MAX(code) + 12);
    mn = (uint32_t)(CODE_MIN(code) + 12);

    a[0] = 0x0000A0E2u | (mx << 16) | ((0x0Cu | (mn & 0x70u)) << 24);
    a[1] = (((mn & 0x0Fu) << 4) | 0x0Cu) | (0x13D8u << 8) | (0x3Du << 24);
    a[2] = (stock_a[2] & 0xFFFFFF00u) | 0xF0u;

    b[0] = 0x8C054D66u;
    b[1] = 0xC912E92Bu;
    b[2] = (stock_b[2] & 0xFFFFFF00u) | 0x22u;
}

/* The range a patched first block holds, 0 if it cannot be one of ours. */
static int patch_code(const uint32_t a[BLK_WORDS])
{
    int mx = (int)((a[0] >> 16) & 0xFFu) - 12;
    int mn = (int)(((a[0] >> 24) & 0x70u) | ((a[1] >> 4) & 0x0Fu)) - 12;

    if (mn < QP_LO || mx > QP_HI || mx - mn < QP_MIN_GAP) return 0;
    return QP_CODE(mn, mx);
}

static int words_equal(uint32_t addr, const uint32_t *w)
{
    int i;
    for (i = 0; i < BLK_WORDS; i++)
        if (rd32(addr + 4u * (uint32_t)i) != w[i]) return 0;
    return 1;
}

static uint32_t ram_image(void)
{
    uint32_t p = rd32(RAM_IMG_PTR);
    if (p < 0x40000000u || p > 0x80000000u - IMG_LEN || (p & 0x1Fu)) return 0;
    return p;
}

static int read_state(void)
{
    uint32_t ram, o;
    uint32_t a[BLK_WORDS], b[BLK_WORDS];
    int i, code;

    if (rd32(ROM_IMG_LEN_ADDR) != IMG_LEN ||
        !words_equal(ROM_IMG, img_head) ||
        !words_equal(ROM_IMG + OFF_A, stock_a) ||
        !words_equal(ROM_IMG + OFF_B, stock_b))
        return ST_BAD_ROM;

    ram = ram_image();
    if (!ram) return ST_NO_IMAGE;

    for (o = 0; o < 64; o += 4)
        if (rd32(ram + o) != rd32(ROM_IMG + o)) return ST_BAD_RAM;
    for (o = OFF_CODE; o < OFF_CODE_END; o += 4)
    {
        if (o >= OFF_A && o < OFF_A + 4 * BLK_WORDS) continue;
        if (o >= OFF_B && o < OFF_B + 4 * BLK_WORDS) continue;
        if (rd32(ram + o) != rd32(ROM_IMG + o)) return ST_BAD_RAM;
    }

    if (words_equal(ram + OFF_A, stock_a) && words_equal(ram + OFF_B, stock_b)) return 0;

    for (i = 0; i < BLK_WORDS; i++) a[i] = rd32(ram + OFF_A + 4u * (uint32_t)i);
    code = patch_code(a);
    if (!code) return ST_UNKNOWN;
    make_patch(code, a, b);
    if (words_equal(ram + OFF_A, a) && words_equal(ram + OFF_B, b)) return code;
    return ST_UNKNOWN;
}

static void log_bytes(const char *when, uint32_t ram)
{
    ogq_log("  %s [%08x]=%08x %08x %08x [%08x]=%08x %08x %08x", when,
            ram + OFF_A, rd32(ram + OFF_A), rd32(ram + OFF_A + 4), rd32(ram + OFF_A + 8),
            ram + OFF_B, rd32(ram + OFF_B), rd32(ram + OFF_B + 4), rd32(ram + OFF_B + 8));
}

static int write_range(int code)
{
    uint32_t ram = ram_image();
    uint32_t a[BLK_WORDS], b[BLK_WORDS];
    uint32_t old;
    int i, ok = 0;

    if (!ram) return 0;
    make_patch(code, a, b);
    log_bytes("before", ram);

    old = cli();
    if (enc_stopped() && !RECORDING)
    {
        for (i = 0; i < BLK_WORDS; i++)
        {
            wr32(ram + OFF_A + 4u * (uint32_t)i, a[i]);
            wr32(ram + OFF_B + 4u * (uint32_t)i, b[i]);
        }
        r8_dmb();
        (void)rd32(ram + OFF_B + 4u * (BLK_WORDS - 1));
        ok = 1;
    }
    sei(old);

    log_bytes("after ", ram);
    return ok;
}

static void track_recording(void)
{
    static int was_rec = 0, at_start, max_count, saw_obj;
    int rec = RECORDING ? 1 : 0;

    if (rec)
    {
        int c = (int)rd32(ENC_USE_COUNT);
        if (!was_rec) { at_start = ogq_live; max_count = 0; saw_obj = 0; }
        if (c > max_count) max_count = c;
        if (rd32(ENC_EVENT_OBJ)) saw_obj = 1;
    }
    else if (was_rec)
    {
        struct card_info *card = get_shooting_card();
        ogq_log("REC ended: file_number=%d range at start=%04x at end=%04x enc count=%d obj=%d",
                card ? card->file_number : -1, at_start, ogq_live, max_count, saw_obj);
        ogq_log_hold = 3;
    }
    was_rec = rec;
}

static void ogq_tick(void)
{
    int want = wanted_range();
    int live = read_state();

    if (live < 0 && live != ogq_live)
        ogq_log("state %d: nothing will be written", live);
    ogq_live = live;
    track_recording();

    if (live < 0 || live == want)
    {
        ogq_waiting = 0;
        ogq_idle_ticks = 0;
        if (live == want) ogq_write_failed = 0;
    }
    else if (RECORDING || !enc_stopped())
    {
        if (!ogq_waiting)
            ogq_log("waiting: encoder in use (count=%d obj=%x)",
                    (int)rd32(ENC_USE_COUNT), rd32(ENC_EVENT_OBJ));
        ogq_waiting = 1;
        ogq_idle_ticks = 0;
    }
    else if (++ogq_idle_ticks >= 2)
    {
        ogq_idle_ticks = 0;
        ogq_waiting = 0;
        ogq_log("set range %04x -> %04x (QP %d..%d), image at %08x",
                live, want, want ? CODE_MIN(want) : QP_LO, want ? CODE_MAX(want) : QP_HI, ram_image());
        write_range(want);
        ogq_live = read_state();
        ogq_write_failed = (ogq_live != want);
        ogq_log("%s, encoder %s", ogq_write_failed ? "FAILED" : "verified",
                enc_stopped() ? "still stopped" : "STARTED MEANWHILE");
    }

    ogq_flush_log();
}

static int sleep_slice(int total_ms)
{
    int rem = total_ms;
    while (rem > 0 && !ogq_stop)
    {
        int step = (rem > 100) ? 100 : rem;
        msleep(step);
        rem -= step;
    }
    return ogq_stop;
}

static void ogq_task(void *unused)
{
    (void)unused;
    if (!sleep_slice(5000))
    {
        while (!ogq_stop)
        {
            ogq_tick();
            sleep_slice(1000);
        }
    }
    ogq_running = 0;
}

static void ogq_ensure_task(void)
{
    uint32_t old = cli();
    if (!ogq_running && !ogq_stop)
    {
        ogq_running = 1;
        sei(old);
        if (!task_create("ogqpmax", 0x1c, 0x2000, ogq_task, 0))
        {
            ogq_running = 0;
        }
        return;
    }
    sei(old);
}

static unsigned int ogq_seconds_cbr(unsigned int ctx)
{
    (void)ctx;
    if (clamp_range(ogq_range) != 0 && !ogq_running)
        ogq_ensure_task();
    return 0;
}

static MENU_SELECT_FUNC(ogq_select)
{
    (void)priv;
    int r = clamp_range(ogq_range) + delta;
    if (r < 0) r = RANGE_CHOICES - 1;
    if (r >= RANGE_CHOICES) r = 0;
    ogq_range = r;
    if (r != 0)
        ogq_ensure_task();
}

static MENU_UPDATE_FUNC(ogq_update)
{
    int want = wanted_range();
    int live = ogq_live;

    if (clamp_range(ogq_range) != 0 && !ogq_running)
        ogq_ensure_task();

    if (clamp_range(ogq_range) == 0 && live == 0)
        MENU_SET_WARNING(MENU_WARN_INFO, "OFF (stock Canon QP range)");
    else if (clamp_range(ogq_range) != 0 && !open_gate_on())
        MENU_SET_WARNING(MENU_WARN_INFO, "armed for Movie Open Gate (inactive now)");
    else if (live == ST_CHECKING)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "checking, wait a few seconds");
    else if (live == ST_NO_IMAGE)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "encoder image not in RAM yet, nothing changed");
    else if (live < 0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "refused: firmware check %d, nothing changed", live);
    else if (ogq_write_failed)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "write failed, do not record");
    else if (live != want)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING,
                         ogq_waiting ? "waiting: encoder in use" : "applying, wait 2-3 s");
    else if (live == 0)
        MENU_SET_WARNING(MENU_WARN_INFO, "stock limit (Canon's code is in RAM)");
    else
        MENU_SET_WARNING(MENU_WARN_INFO, "active from next clip: QP %d-%d",
                         CODE_MIN(live), CODE_MAX(live));
}

/* Changing a custom value also selects Custom. */
static void ogq_custom_changed(void)
{
    ogq_range = RANGE_CUSTOM;
    ogq_ensure_task();
}

static MENU_SELECT_FUNC(ogq_min_select)
{
    (void)priv;
    ogq_min = clamp_int(ogq_min + delta, QP_LO, QP_HI - QP_MIN_GAP);
    ogq_max = clamp_int(ogq_max, ogq_min + QP_MIN_GAP, QP_HI);
    ogq_custom_changed();
}

static MENU_SELECT_FUNC(ogq_max_select)
{
    (void)priv;
    ogq_max = clamp_int(ogq_max + delta, QP_LO + QP_MIN_GAP, QP_HI);
    ogq_min = clamp_int(ogq_min, QP_LO, ogq_max - QP_MIN_GAP);
    ogq_custom_changed();
}

static MENU_UPDATE_FUNC(ogq_custom_update)
{
    int code = custom_code();
    int mn = CODE_MIN(code), mx = CODE_MAX(code);

    MENU_SET_VALUE("%d", entry->priv == &ogq_min ? mn : mx);
    MENU_SET_ENABLED(clamp_range(ogq_range) == RANGE_CUSTOM);
    if (mx < 16)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "QP %d-%d: very high data rate, REC may stop", mn, mx);
    else if (mx - mn > 8)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "QP %d-%d: wide range, stripes may come back", mn, mx);
    else if (mx > 24)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "QP %d-%d: small files, soft or blocky detail", mn, mx);
}

static struct menu_entry ogq_menu[] = {
    {
        .name    = "OG 10-bit QP range",
        .priv    = &ogq_range,
        .select  = ogq_select,
        .update  = ogq_update,
        .max     = RANGE_CHOICES - 1,
        .choices = CHOICES("OFF", "QP 12-20", "QP 10-24", "QP 8-28", "QP 12-16", "QP 16-20", "QP 20-24", "Custom"),
        .help    = "Narrow HEVC QP range for 10-bit Movie Open Gate. Default OFF.",
        .help2   = "Auto-disables outside Movie Open Gate (safe for Photo HEIF).",
    },
    {
        .name    = "OG custom QP best",
        .priv    = &ogq_min,
        .select  = ogq_min_select,
        .update  = ogq_custom_update,
        .help    = "Lowest QP, -7 to 49. Higher = smaller files.",
        .help2   = "Changing it selects Custom in OG 10-bit QP range.",
    },
    {
        .name    = "OG custom QP worst",
        .priv    = &ogq_max,
        .select  = ogq_max_select,
        .update  = ogq_custom_update,
        .help    = "Highest QP, -5 to 51. Lower = better weak rows, more data.",
        .help2   = "Keep it within 4-8 of the best value to avoid stripes.",
    },
};

static unsigned int ogq_init(void)
{
    /* ZERO task_create() and ZERO FIO in MODULE_INIT. */
    r8_sb_init(&ogq_sb, ogq_logbuf, (int)sizeof(ogq_logbuf));
    ogq_range = clamp_range(ogq_range);
    menu_add("Movie", ogq_menu, COUNT(ogq_menu));
    return 0;
}

static unsigned int ogq_deinit(void)
{
    int i;
    ogq_stop = 1;
    for (i = 0; i < 25 && ogq_running; i++) msleep(100);
    if (!ogq_running && read_state() > 0 && enc_stopped() && !RECORDING)
    {
        write_range(0);
    }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(ogq_init)
    MODULE_DEINIT(ogq_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(ogq_range)
    MODULE_CONFIG(ogq_min)
    MODULE_CONFIG(ogq_max)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, ogq_seconds_cbr, 0)
MODULE_CBRS_END()
