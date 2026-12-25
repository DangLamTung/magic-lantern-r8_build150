/** ogqpmax - narrow the encoder QP range for tall HEVC (Canon EOS R8, FW 1.5.0)
 *
 * Reduces the 64-row stripes in Open Gate 3840x2560 10-bit.
 * Background: qemu-r8/analysis/OGATE_HEVC_STRIPES.md, section 5 and 7.
 *
 * The encoder ("Sitter", an Xtensa core) runs its own firmware. Canon copies
 * that image once at boot from ROM 0xE1D11ECC to RAM (0xE0536E28, RAM address
 * kept at 0x12404) and starts the Sitter from the copy for every recording.
 *
 * QcInitParam (Xtensa 0x600406B8) computes the two QP limits that SetQcReg
 * (0x60042310) later writes to the hardware registers 0x3000300C / 0x30003010:
 *     [a2+4] = max = 6 * bitdepth + 3   (63 for 10 bit)
 *     [a2+8] = min = 4, or 5 for 4:2:2 10 bit
 * The register value is QP + 12 for 10 bit, so 5..63 means QP -7..51.
 *
 * Right after that come two argument checks that only print when a pointer is
 * NULL. Their 9 + 9 bytes are replaced with:
 *
 *   600407d4  movi    a14, MAX
 *   600407d7  movi.n  a12, MIN
 *   600407d9  l32i.n  a13, a3, 4          ; MbCountPerRow, 4 only if height > 2207
 *   600407db  nop.n
 *   ...
 *   600407f8  bnei    a13, 4, 60040801    ; not a 64-row unit -> keep Canon's
 *   600407fb  beqz.n  a11, 60040801       ; not HEVC          -> keep Canon's
 *   600407fd  s32i.n  a14, a2, 4
 *   600407ff  s32i.n  a12, a2, 8
 *
 * Rules this module follows:
 *  - RAM copy only; ROM and flash are never written.
 *  - Nothing is written unless image length, header and surrounding code all
 *    match FW 1.5.0, both in ROM and in RAM.
 *  - Nothing is written unless the encoder is stopped (use count AND event
 *    object zero, not recording) on two checks one second apart.
 *  - The range is in RAM only while Open Gate (ogate) is on. Otherwise Canon's
 *    code is put back, because HEIF photos can also be taller than 2207 rows.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <stdio.h>
#include <string.h>
#include <propvalues.h>
#include <fio-ml.h>

#define ROM_IMG_LEN_ADDR  0xE1D11EC8u
#define ROM_IMG           0xE1D11ECCu
#define IMG_LEN           0x5A5F8u
#define RAM_IMG_PTR       0x00012404u   /* set by 0xE0536E28 at boot */
#define ENC_USE_COUNT     0x00004F20u   /* 0xE05B7608 ++ / 0xE05B77B0 -- */
#define ENC_EVENT_OBJ     0x0001C888u   /* set 0xE05E1346 before start, cleared 0xE05E1372 after stop */

#define OG_SLOT_WORD      0xE1393CD0u   /* 6 = Canon, 0 = Open Gate (ogate.c) */
#define OG_SLOT_HFR_WORD  0xE1393CB4u   /* 6 = Canon, 0 = Open Gate 50/60p (ogate.c) */

#define OFF_CODE          0x406B8u      /* QcInitParam entry */
#define OFF_CODE_END      0x40980u
#define OFF_A             0x407D4u
#define OFF_B             0x407F8u
#define BLK_WORDS         3             /* 12 bytes; the last 3 of each stay Canon's */

/* First 12 bytes of the image; bytes 12..63 are zero. */
static const uint32_t img_head[3] = { 0x00000106, 0x60013FB0, 0xA0FFFF01 };

/* little-endian words of the original code */
static const uint32_t stock_a[BLK_WORDS] = { 0xC220D660, 0x41E19FA6, 0x5627B24A };
static const uint32_t stock_b[BLK_WORDS] = { 0xB14A38A1, 0x2F254A42, 0xC84168E7 };

struct qp_range { int8_t min, max; };
static const struct qp_range ranges[] = {
    { -7, 51 },     /* OFF: Canon's code */
    { 12, 20 },
    { 10, 24 },
    {  8, 28 },
};
#define NUM_RANGES ((int)(sizeof(ranges) / sizeof(ranges[0])))

enum {
    ST_CHECKING = -100,
    ST_BAD_ROM,         /* not the firmware this was written for */
    ST_NO_IMAGE,        /* Canon has not made the RAM copy (yet) */
    ST_BAD_RAM,         /* RAM copy differs from ROM outside our 18 bytes */
    ST_UNKNOWN,         /* our bytes are neither stock nor one of the ranges */
};

static CONFIG_INT("ogqpmax.range", ogq_range, 1);  /* menu; index into ranges[] */
static volatile int ogq_live = ST_CHECKING; /* what is really in RAM */
static volatile int ogq_waiting = 0;
static int ogq_idle_ticks = 0;
static int ogq_write_failed = 0;

static char ogq_logbuf[2048];
static int  ogq_loglen = 0;
static int  ogq_log_hold = 0;               /* seconds to wait before SD access */

static uint32_t rd32(uint32_t a) { return *(volatile uint32_t *)a; }
static void wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

/* RAM only. Written to the card by ogq_flush_log, never while recording. */
#define ogq_log(fmt, ...) do { \
    int room_ = (int)sizeof(ogq_logbuf) - ogq_loglen; \
    if (room_ > 200) \
        ogq_loglen += snprintf(ogq_logbuf + ogq_loglen, 200, \
                               "%d ms: " fmt "\n", (int)get_ms_clock(), ## __VA_ARGS__); \
} while (0)

static void ogq_flush_log(void)
{
    FILE *f;
    if (!ogq_loglen || RECORDING) return;
    if (ogq_log_hold > 0) { ogq_log_hold--; return; }
    f = FIO_CreateFileOrAppend("ML/LOGS/OGQPMAX.LOG");
    if (f)
    {
        FIO_WriteFile(f, ogq_logbuf, ogq_loglen);
        FIO_CloseFile(f);
    }
    ogq_loglen = 0;
}

static int enc_stopped(void)
{
    return rd32(ENC_USE_COUNT) == 0 && rd32(ENC_EVENT_OBJ) == 0;
}

static void make_patch(int idx, uint32_t a[BLK_WORDS], uint32_t b[BLK_WORDS])
{
    uint32_t mx, mn;
    int i;

    for (i = 0; i < BLK_WORDS; i++) { a[i] = stock_a[i]; b[i] = stock_b[i]; }
    if (idx == 0) return;

    mx = (uint32_t)(ranges[idx].max + 12);  /* 32..40, fits movi   */
    mn = (uint32_t)(ranges[idx].min + 12);  /* 20..24, fits movi.n */

    /* e2 a0 MX  | (0c|hi<<4) (lo<<4|c) | d8 13 | 3d f0 | b2 27 56 (Canon's) */
    a[0] = 0x0000A0E2u | (mx << 16) | ((0x0Cu | (mn & 0x70u)) << 24);
    a[1] = (((mn & 0x0Fu) << 4) | 0x0Cu) | (0x13D8u << 8) | (0x3Du << 24);
    a[2] = (stock_a[2] & 0xFFFFFF00u) | 0xF0u;

    /* 66 4d 05 | 8c 2b | e9 12 | c9 22 | 68 41 c8 (Canon's) */
    b[0] = 0x8C054D66u;
    b[1] = 0xC912E92Bu;
    b[2] = (stock_b[2] & 0xFFFFFF00u) | 0x22u;
}

static int words_equal(uint32_t addr, const uint32_t *w)
{
    int i;
    for (i = 0; i < BLK_WORDS; i++)
        if (rd32(addr + 4 * i) != w[i]) return 0;
    return 1;
}

static uint32_t ram_image(void)
{
    uint32_t p = rd32(RAM_IMG_PTR);
    /* must be Canon's uncached alias, otherwise our writes could stay in cache */
    if (p < 0x40000000u || p > 0x80000000u - IMG_LEN || (p & 0x1Fu)) return 0;
    return p;
}

/* Returns the index of the range that is really in RAM, or an ST_ code. */
static int read_state(void)
{
    uint32_t ram, o;
    uint32_t a[BLK_WORDS], b[BLK_WORDS];
    int i;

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

    for (i = 0; i < NUM_RANGES; i++)
    {
        make_patch(i, a, b);
        if (words_equal(ram + OFF_A, a) && words_equal(ram + OFF_B, b)) return i;
    }
    return ST_UNKNOWN;
}

static void log_bytes(const char *when, uint32_t ram)
{
    ogq_log("  %s [%08x]=%08x %08x %08x [%08x]=%08x %08x %08x", when,
            ram + OFF_A, rd32(ram + OFF_A), rd32(ram + OFF_A + 4), rd32(ram + OFF_A + 8),
            ram + OFF_B, rd32(ram + OFF_B), rd32(ram + OFF_B + 4), rd32(ram + OFF_B + 8));
}

/* Caller has seen a valid state (>= 0). Returns 1 if the write was done. */
static int write_range(int idx)
{
    uint32_t ram = ram_image();
    uint32_t a[BLK_WORDS], b[BLK_WORDS];
    uint32_t old;
    int i, ok = 0;

    if (!ram) return 0;
    make_patch(idx, a, b);
    log_bytes("before", ram);

    old = cli();
    if (enc_stopped() && !RECORDING)
    {
        for (i = 0; i < BLK_WORDS; i++)
        {
            wr32(ram + OFF_A + 4 * i, a[i]);
            wr32(ram + OFF_B + 4 * i, b[i]);
        }
        (void)rd32(ram + OFF_B + 4 * (BLK_WORDS - 1));
        ok = 1;
    }
    sei(old);

    log_bytes("after ", ram);
    return ok;
}

/* One line per recording, so each clip can be matched to what was in RAM. */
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
        ogq_log("REC ended: file_number=%d range at start=%d at end=%d "
                "(0=OFF 1=12-20 2=10-24 3=8-28) enc count=%d obj=%d",
                card ? card->file_number : -1, at_start, ogq_live, max_count, saw_obj);
        ogq_log_hold = 3;
    }
    was_rec = rec;
}

/* ogate moves the 4K 24-30p row (0xE1393CD0) from sensor slot 6 to 0 in all
 * slot-based 3:2 presets, and also moves the 50-60p row (0xE1393CB4) to 0 when
 * HFR Open Gate is enabled. Keep auto-activation off for 50-60p until tested. */
static int open_gate_on(void)
{
    return rd32(OG_SLOT_WORD) == 0 && rd32(OG_SLOT_HFR_WORD) != 0;
}

/* What should be in RAM now */
static int wanted_range(void)
{
    return open_gate_on() ? ogq_range : 0;
}

static void ogq_tick(void)
{
    int want = wanted_range();
    int live = read_state();

    if (live < 0 && live != ogq_live)
        ogq_log("state %d: nothing will be written", live);
    ogq_live = live;
    track_recording();

    if (want < 0 || want >= NUM_RANGES || live < 0 || live == want)
    {
        ogq_waiting = 0;
        ogq_idle_ticks = 0;
        if (live == want) ogq_write_failed = 0;
    }
    else if (RECORDING || !enc_stopped())
    {
        if (!ogq_waiting)
            ogq_log("waiting: encoder in use (count=%d obj=%x)",
                    rd32(ENC_USE_COUNT), rd32(ENC_EVENT_OBJ));
        ogq_waiting = 1;
        ogq_idle_ticks = 0;
    }
    else if (++ogq_idle_ticks >= 2)
    {
        ogq_idle_ticks = 0;
        ogq_waiting = 0;
        ogq_log("set range %d -> %d (QP %d..%d), image at %08x",
                live, want, ranges[want].min, ranges[want].max, ram_image());
        write_range(want);
        ogq_live = read_state();
        ogq_write_failed = (ogq_live != want);
        ogq_log("%s, encoder %s", ogq_write_failed ? "FAILED" : "verified",
                enc_stopped() ? "still stopped" : "STARTED MEANWHILE");
    }

    ogq_flush_log();
}

/* Own task instead of CBR_SECONDS_CLOCK: that callback never fires in QEMU, so
 * the module could not have been tested. This task is the only writer. */
static volatile int ogq_stop = 0;
static volatile int ogq_running = 0;

static void ogq_task(void *unused)
{
    (void)unused;
    msleep(5000);       /* leave Canon's boot alone */
    while (!ogq_stop)
    {
        ogq_tick();
        msleep(1000);
    }
    ogq_running = 0;
}

static MENU_UPDATE_FUNC(ogq_update)
{
    int live = ogq_live;

    if (live == ST_CHECKING)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "checking, wait a few seconds");
    else if (live == ST_NO_IMAGE)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "encoder image not in RAM yet, nothing changed");
    else if (live < 0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "refused: firmware check %d, nothing changed", live);
    else if (ogq_write_failed)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "write failed, do not record");
    else if (live != wanted_range())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING,
                         ogq_waiting ? "waiting: encoder in use" : "applying, wait 2-3 s");
    else if (live == 0)
        MENU_SET_WARNING(MENU_WARN_INFO, ogq_range ? "stock limit until Open Gate 24-30p is on"
                                                   : "stock limit (Canon's code is in RAM)");
    else
        MENU_SET_WARNING(MENU_WARN_INFO, "active from the next clip: QP %d-%d",
                         ranges[live].min, ranges[live].max);
}

static struct menu_entry ogq_menu[] = {
    {
        .name    = "OG 10-bit QP range",
        .priv    = &ogq_range,
        .update  = ogq_update,
        .max     = NUM_RANGES - 1,
        .choices = CHOICES("OFF", "QP 12-20", "QP 10-24", "QP 8-28"),
        .help    = "Fewer stripes in Open Gate 10-bit. Active only while Open Gate 24-30p is on.",
        .help2   = "Not auto-enabled for 50/60p. If a clip stops by itself, use a wider range. No HEIF while OG is on.",
    },
};

static unsigned int ogq_init(void)
{
    menu_add("Movie", ogq_menu, COUNT(ogq_menu));
    ogq_running = 1;
    task_create("ogqpmax", 0x1c, 0x2000, ogq_task, 0);
    return 0;
}

static unsigned int ogq_deinit(void)
{
    int i;
    ogq_stop = 1;
    for (i = 0; i < 15 && ogq_running; i++) msleep(100);
    if (!ogq_running && read_state() > 0 && enc_stopped() && !RECORDING)
        write_range(0);
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(ogq_init)
    MODULE_DEINIT(ogq_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(ogq_range)
MODULE_CONFIGS_END()
