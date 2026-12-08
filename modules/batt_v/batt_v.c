/** batt_v — Real LP-E17 Battery Percentage (0-100%) & Health for Canon EOS R8 (1.5.0)
 *
 * Verified directly on real Canon EOS R8 (1.5.0) hardware via PROP_BATTERY_REPORT (96 B):
 *   r8_batt_rpt[1] & 0xFF        = exact battery percentage (0..100, e.g. 0x64 = 100%)
 *   (r8_batt_rpt[1] >> 8) & 0xFF = recharge performance / health (0..3)
 *   battery_level_bars           = Canon native bar level (PROP_BATTERY_POWER)
 *
 * Draws a clean color-coded percentage readout on LiveView (even on INFO screens
 * where Canon hides percentage on LP-E17 bodies).
 */

#include <module.h>
#include <dryos.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <stdio.h>
#include <fio-ml.h>

extern volatile int battery_level_bars;
extern volatile int r8_batt_check;
extern volatile uint32_t r8_batt_rpt[8];
extern volatile uint32_t r8_batt_rpt_len;

static CONFIG_INT("batt_v.enabled", batt_v_enabled, 1);
static CONFIG_INT("batt_v.pos", batt_v_pos, 0);       /* 0=TR 1=TL 2=BR 3=BL */
static CONFIG_INT("batt_v.raw", batt_v_show_raw, 0);

static volatile int batt_logged = 0;

static int batt_pct(void)
{
    if (r8_batt_rpt_len >= 8)
    {
        int p = (int)(r8_batt_rpt[1] & 0xFFu);
        if (p >= 0 && p <= 100) return p;
    }
    return -1;
}

static int batt_health(void)
{
    if (r8_batt_rpt_len >= 8)
        return (int)((r8_batt_rpt[1] >> 8) & 0xFFu);
    return -1;
}

static void batt_v_dump_log(void)
{
    char b[256];
    int n = snprintf(b, sizeof(b),
        "pct=%d health=%d bars=%d chk=0x%x rpt_len=%d\nrpt=%x %x %x %x %x %x %x %x\n",
        batt_pct(), batt_health(), (int)battery_level_bars,
        (unsigned)r8_batt_check, (int)r8_batt_rpt_len,
        (unsigned)r8_batt_rpt[0], (unsigned)r8_batt_rpt[1], (unsigned)r8_batt_rpt[2], (unsigned)r8_batt_rpt[3],
        (unsigned)r8_batt_rpt[4], (unsigned)r8_batt_rpt[5], (unsigned)r8_batt_rpt[6], (unsigned)r8_batt_rpt[7]);
    FILE *f = FIO_CreateFile("ML/BATT_V.LOG");
    if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
}

static unsigned int batt_v_draw_cbr(unsigned int ctx)
{
    (void)ctx;
    /* Do not write ML/BATT_V.LOG from LiveView draw CBR: synchronous FAT32
     * writes while lv==1 (50 fps) starve Prima::SensorDriverState INT-10h. */
    if (!batt_v_enabled || gui_menu_shown())
        return 0;

    int pct = batt_pct();
    int bars = (int)battery_level_bars;
    int fg;
    if (pct >= 0)
        fg = (pct >= 40) ? COLOR_GREEN2 : (pct >= 15) ? COLOR_YELLOW : COLOR_RED;
    else
        fg = (bars >= 2) ? COLOR_GREEN2 : (bars == 1) ? COLOR_YELLOW : COLOR_RED;

    uint32_t fnt = FONT(FONT_SMALL, fg, COLOR_BLACK);

    int x = 620, y = 8;
    switch (batt_v_pos)
    {
        case 1: x = 12;  y = 8;   break; /* Top-Left */
        case 2: x = 620; y = 452; break; /* Bottom-Right */
        case 3: x = 12;  y = 452; break; /* Bottom-Left */
        default: x = 620; y = 8;  break; /* Top-Right */
    }

    if (batt_v_show_raw)
    {
        bmp_printf(fnt, x - 110, y, "%d%% B:%d R1:%x",
                   pct, bars, (unsigned)r8_batt_rpt[1]);
    }
    else if (pct >= 0)
    {
        bmp_printf(fnt, x, y, " %d%% ", pct);
    }
    else
    {
        bmp_printf(fnt, x, y, " B:%d ", bars);
    }
    return 0;
}

static MENU_UPDATE_FUNC(batt_v_update)
{
    int pct = batt_pct();
    if (pct >= 0)
        MENU_SET_VALUE("%d%%", pct);
    else
        MENU_SET_VALUE("Bars %d", (int)battery_level_bars);
}

static struct menu_entry batt_v_sub_menu[] = {
    {
        .name = "Position",
        .priv = &batt_v_pos,
        .max  = 3,
        .choices = (const char *[]) {"Top-Right", "Top-Left", "Bottom-Right", "Bottom-Left"},
        .help = "Corner of LiveView where battery % is drawn.",
    },
    {
        .name = "Debug Hex",
        .priv = &batt_v_show_raw,
        .max  = 1,
        .choices = (const char *[]) {"OFF", "ON"},
        .help = "Show raw PROP_BATTERY_REPORT debug values.",
    },
    MENU_EOL
};

static struct menu_entry batt_v_menu[] = {
    {
        .name = "Battery % (LP-E17)",
        .priv = &batt_v_enabled,
        .max  = 1,
        .choices = (const char *[]) {"OFF", "ON"},
        .update = batt_v_update,
        .children = batt_v_sub_menu,
        .help = "Show exact LP-E17 battery % on LiveView. Press Q for options.",
    },
};

static unsigned int batt_v_init(void)
{
    menu_add("Overlay", batt_v_menu, COUNT(batt_v_menu));
    return 0;
}

static unsigned int batt_v_deinit(void)
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(batt_v_init)
    MODULE_DEINIT(batt_v_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(batt_v_enabled)
    MODULE_CONFIG(batt_v_pos)
    MODULE_CONFIG(batt_v_show_raw)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, batt_v_draw_cbr, 0)
MODULE_CBRS_END()
