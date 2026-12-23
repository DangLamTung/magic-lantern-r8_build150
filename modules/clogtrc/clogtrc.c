/** Canon Log 3 curve experiment, Canon EOS R8 1.5.0.
 *
 * With Canon Log on, 0xE0B313A8 copies two 25-knot gamma curves from ROM into
 * the live view "DevelopReg" struct; the engine code loads that struct into the
 * demosaic block ("Kaito") for every frame:
 *
 *   curve A  ROM base+0xD450 + 0x84 * row  -> DevelopReg+0x7B0
 *   curve B  ROM base+0xDA60 + 0x84 * row  -> DevelopReg+0x954
 *   base = *(0x1845C) = 0xE146966C, row = ISO step 0..9
 *   one row = 25 knots (0..2047) + 8 words for the part near black
 *
 * In ROM both curves are equal and follow the CLog3 formula. This module edits
 * them, so a recorded clip shows whether they make the recorded curve:
 * a clamp puts a hard ceiling on the picture at a known level.
 */
#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <patch.h>
#include <propvalues.h>
#include <fio-ml.h>
#include <string.h>
#include <stdio.h>
#include "clog2_rows.h"

#define BASE_PTR        0x0001845Cu
#define BASE_150        0xE146966Cu
#define OFS_A           0xD450u
#define OFS_B           0xDA60u
#define ROWS            10
#define KNOTS           25
#define ROW_WORDS       33
#define TBL_BYTES       (ROWS * ROW_WORDS * 4)

/* DevelopReg = *(*(0x238A0) + 0x88) */
#define LV_COLOR_PTR    0x000238A0u
#define DEV_CURVE_A     0x7B0u
#define DEV_CURVE_B     0x954u
#define DEV_CUBE_ON     0x1574u
#define DEV_CUBE_GRID   0x157Cu

#define LOG_FILE        "ML/LOGS/CLOGTRC.LOG"
#define RD32(a)         (*(volatile uint32_t *)(a))

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

static CONFIG_INT("clogtrc.edit", ct_edit, 0);
static CONFIG_INT("clogtrc.curve", ct_curve, 0);

enum { EDIT_OFF, EDIT_CLAMP_1024, EDIT_CLAMP_768, EDIT_CLOG2 };
enum { CURVE_BOTH, CURVE_A, CURVE_B };
enum { ST_STOCK, ST_ACTIVE, ST_BAD_FW, ST_FAILED };
static const char * const st_text[] = {
    "Canon curve", "edited curve in place", "not R8 1.5.0", "patch refused",
};
static int st = ST_STOCK;
static int st_edit = 0, st_curve = 0;   /* menu values that st describes */
static int patched;                     /* bit 0 = curve A, bit 1 = curve B */

static uint32_t tbl_old[ROWS * ROW_WORDS];
static uint32_t tbl_new[ROWS * ROW_WORDS];

static uint32_t tbl_addr(int curve)
{
    return BASE_150 + (curve ? OFS_B : OFS_A);
}

/* Only called while nothing is patched. */
static int fw_ok(void)
{
    const uint32_t *a = (const uint32_t *)tbl_addr(0);
    const uint32_t *b = (const uint32_t *)tbl_addr(1);
    return RD32(BASE_PTR) == BASE_150 && a[0] == 155 && a[24] == 1222 &&
           a[9 * ROW_WORDS] == 577 && a[9 * ROW_WORDS + 24] == 1894 &&
           memcmp(a, b, TBL_BYTES) == 0;
}

static int ct_restore(void)
{
    for (int i = 0; i < 2; i++)
    {
        if (!(patched & (1 << i))) continue;
        if (unpatch_memory(tbl_addr(i))) return ST_FAILED;
        patched &= ~(1 << i);
    }
    return ST_STOCK;
}

static int ct_apply(int edit, int curve)
{
    struct patch p[2];
    int n = 0, mask = 0;

    if (ct_restore() != ST_STOCK) return ST_FAILED;
    if (!fw_ok()) return ST_BAD_FW;
    if (edit == EDIT_OFF) return ST_STOCK;

    memcpy(tbl_old, (const void *)tbl_addr(0), TBL_BYTES);
    memcpy(tbl_new, tbl_old, TBL_BYTES);
    for (int r = 0; r < ROWS; r++)
        for (int k = 0; k < KNOTS; k++)
        {
            uint32_t *y = &tbl_new[r * ROW_WORDS + k];
            if (edit == EDIT_CLOG2) *y = clog2_rows[r][k];
            else *y = MIN(*y, edit == EDIT_CLAMP_1024 ? 1024u : 768u);
        }

    memset(p, 0, sizeof(p));
    for (int i = 0; i < 2; i++)
    {
        if (curve == (i ? CURVE_A : CURVE_B)) continue;
        p[n].addr = (uint8_t *)tbl_addr(i);
        p[n].old_values = (uint8_t *)tbl_old;
        p[n].new_values = (uint8_t *)tbl_new;
        p[n].size = TBL_BYTES;
        p[n].keep_rom_memtype = 1;
        p[n].description = i ? "CLog curve B" : "CLog curve A";
        mask |= 1 << i;
        n++;
    }
    if (mmu_reserve_pages_for_patches(p, n) || apply_patches(p, n)) return ST_FAILED;
    patched = mask;
    for (int i = 0; i < 2; i++)
        if ((mask & (1 << i)) && memcmp((const void *)tbl_addr(i), tbl_new, TBL_BYTES))
        {
            ct_restore();
            return ST_FAILED;
        }
    return ST_ACTIVE;
}

/* ---- what the camera uses right now (read only) ---- */

static int is_ram(uint32_t p)
{
    p &= ~0x40000000u;
    return p >= 0x1000 && p < 0x3F000000 && !(p & 3);
}

static uint32_t develop_reg(void)
{
    uint32_t lv = RD32(LV_COLOR_PTR);
    if (!is_ram(lv)) return 0;
    uint32_t dev = RD32(lv + 0x88);
    return is_ram(dev) ? dev : 0;
}

/* ISO row the live curve came from, -1 = none of the rows (Canon Log off). */
static int live_row(uint32_t dev, int curve)
{
    const void *live = (const void *)(dev + (curve ? DEV_CURVE_B : DEV_CURVE_A));
    for (int r = 0; r < ROWS; r++)
        if (!memcmp(live, (const void *)(tbl_addr(curve) + r * ROW_WORDS * 4), KNOTS * 4))
            return r;
    return -1;
}

static int row_a = -1, row_b = -1;
static char log_buf[2048];
static int log_len;

static void ct_watch(void)
{
    static uint32_t last_key = 0xFFFFFFFF;
    uint32_t dev = develop_reg();
    if (!dev) { row_a = row_b = -1; return; }

    row_a = live_row(dev, 0);
    row_b = live_row(dev, 1);
    uint32_t grid = RD32(dev + DEV_CUBE_GRID);
    uint32_t key = (row_a + 1) | (row_b + 1) << 4 | (grid & 0xFF) << 8 |
                   st << 16 | st_edit << 20 | st_curve << 24 | !!RECORDING << 28;
    if (key == last_key || log_len > (int)sizeof(log_buf) - 200) return;
    last_key = key;

    const uint32_t *a = (const uint32_t *)(dev + DEV_CURVE_A);
    const uint32_t *b = (const uint32_t *)(dev + DEV_CURVE_B);
    log_len += snprintf(log_buf + log_len, sizeof(log_buf) - log_len,
        "t=%d rec=%d edit=%d curve=%d state=%d rowA=%d rowB=%d cube=%d/%d A=%d,%d,%d B=%d,%d,%d\n",
        get_seconds_clock(), !!RECORDING, st_edit, st_curve, st, row_a, row_b,
        (int)RD32(dev + DEV_CUBE_ON), (int)grid,
        (int)a[0], (int)a[8], (int)a[24], (int)b[0], (int)b[8], (int)b[24]);
}

static void ct_log_flush(void)
{
    if (!log_len) return;
    FILE *f = FIO_OpenFile(LOG_FILE, O_WRONLY | O_APPEND | O_CREAT);
    if (!f) f = FIO_CreateFile(LOG_FILE);
    if (f)
    {
        FIO_WriteFile(f, log_buf, log_len);
        FIO_CloseFile(f);
    }
    log_len = 0;
}

static unsigned int ct_seconds_cbr(unsigned int ctx)
{
    static int ticks;
    (void)ctx;
    if (++ticks < 5) return 0;          /* stay out of Canon's start-up */
    int edit = COERCE(ct_edit, 0, EDIT_CLOG2);
    int curve = COERCE(ct_curve, 0, CURVE_B);
    if (!RECORDING && (edit != st_edit || curve != st_curve))
    {
        st = ct_apply(edit, curve);     /* one attempt per menu change */
        st_edit = edit;
        st_curve = curve;
    }
    ct_watch();
    if (!RECORDING) ct_log_flush();
    return 0;
}

static MENU_UPDATE_FUNC(ct_update)
{
    int pending = st_edit != ct_edit || st_curve != ct_curve;
    if (pending)
        MENU_SET_WARNING(MENU_WARN_ADVICE, RECORDING ? "Stop recording first." : "applying...");
    else if (st > ST_ACTIVE)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "%s", st_text[st]);
    else if (row_a < 0 && row_b < 0)
        MENU_SET_WARNING(MENU_WARN_INFO, "%s. Not in use now: Canon Log off, or change ISO once.", st_text[st]);
    else
        MENU_SET_WARNING(MENU_WARN_INFO, "%s. In use now: A row %d, B row %d.", st_text[st], row_a, row_b);
}

static struct menu_entry ct_menu[] = {
    {
        .name = "CLog3 curve test",
        .priv = &ct_edit,
        .update = ct_update,
        .max = EDIT_CLOG2,
        .choices = CHOICES("OFF", "Clamp 1024", "Clamp 768", "CLog2 shape"),
        .help = "TEST: edits Canon's CLog3 gamma to prove where the curve is made.",
        .help2 = "Movie mode with Canon Log on. OFF puts Canon's curve back.",
    },
    {
        .name = "CLog3 test on",
        .priv = &ct_curve,
        .update = ct_update,
        .max = CURVE_B,
        .choices = CHOICES("Curves A+B", "Curve A", "Curve B"),
        .help = "Which of the two copies of the curve is edited.",
    },
    /* no MENU_EOL: "Debug" is already populated, see menu.c:1384 */
};

static unsigned int ct_init(void)
{
    menu_add("Debug", ct_menu, COUNT(ct_menu));
    return 0;
}

static unsigned int ct_deinit(void)
{
    ct_restore();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(ct_init)
    MODULE_DEINIT(ct_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(ct_edit)
    MODULE_CONFIG(ct_curve)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, ct_seconds_cbr, 0)
MODULE_CBRS_END()
