/** heatlim - raise Canon's limit for the housing temperature (Canon EOS R8, firmware 1.5.0)
 *
 * TemperatureSvc (ROM 0xE02F7BA4) reads six sensors every 5 s and takes the smaller of two reserves: the electronics
 * (device limit, fixed) and the housing (cover limit, outside temperature + allowed rise). This module changes only
 * the housing limits, in RAM. The device limits, the 66 degree check outside movie mode (0xE02FDF72) and
 * the shutdown stay Canon's.
 * After a restart without the module everything is Canon's again.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <bmp.h>
#include <string.h>
#include <propvalues.h>
#include <lvinfo.h>

#include "heat_calc.h"

#define HEAT_STATE_PTR  0x61DCu
#define NOTICE_SECONDS  60
#define BATTERY_WIDTH   100     /* batt_v always draws at x = 620 of the 720 wide bar */
#define TENTHS(t) ((t) * 10 / 16)      /* 1/16 C to 0.1 C */

static const int16_t raises[] = { 0, HEAT_C(3), HEAT_C(6), HEAT_C(10) };
#define PRESET_MAX (COUNT(raises) - 1)

static CONFIG_INT("heatlim.preset", heat_preset, 0);

static int rom_ok = 0;
static int applied = 0;         /* the raise that is in Canon's tables now */
static int blocked = 0;         /* unexpected values: hands off until the next start */
static int notice_in = 0;
static int level = 0;           /* heat_level() of the last second */

static int raise_of(int preset)
{
    return preset > 0 && preset <= (int) PRESET_MAX ? raises[preset] : 0;
}

/* The code that calculates and uses the tables, as in firmware 1.5.0 */
static int check_rom(void)
{
    static const uint8_t derive[] = { 0x70, 0xB5, 0x00, 0x24 };
    static const uint8_t compare[] = { 0x2D, 0xE9, 0xF0, 0x41, 0x06, 0x46 };
    return is_camera("R8", "1.5.0")
        && memcmp((void *) 0xE02FE1F0, derive, sizeof(derive)) == 0
        && memcmp((void *) 0xE02FE26C, compare, sizeof(compare)) == 0;
}

static volatile struct heat_state *heat_state(void)
{
    uint32_t p = *(volatile uint32_t *) HEAT_STATE_PTR;
    if (!rom_ok || p < 0x100000 || p >= 0x40000000 || (p & 3)) return 0;
    volatile struct heat_state *s = (void *) p;
    return heat_state_ok(s) ? s : 0;
}

static void set_raise(int raise)
{
    volatile struct heat_state *s = heat_state();
    if (!s || blocked) return;
    if (heat_apply(s, raise, applied) < 0)
    {
        blocked = 1;
        return;
    }
    applied = raise;
}

/* "45.6/48.6 C": the sensor closest to its limit, and where the camera switches off */
static void print_heat(char *buf, int size, struct heat_nearest n)
{
    int now = TENTHS(MAX(n.now, 0)), limit = TENTHS(n.limit);
    snprintf(buf, size, "%d.%d/%d.%d" SYM_DEGREE "C", now / 10, now % 10, limit / 10, limit % 10);
}

static unsigned int heat_seconds_cbr(unsigned int ctx)
{
    set_raise(raise_of(heat_preset));

    volatile struct heat_state *s = heat_state();
    if (!s) return 0;

    int left = heat_left(s, applied), previous = level;
    level = heat_level(left, previous);
    if (level > previous)
    {
        NotifyBox(5000, "Hot: %d C left\nThe camera switches off at 0 C", MAX(left, 0) / 16);
        lens_display_set_dirty();
    }

    if (notice_in > 0) notice_in--;
    if (applied && !notice_in && level <= previous && heat_left(s, 0) <= 0)
    {
        NotifyBox(5000, "Hotter than Canon's limit\nDon't hold the camera");
        notice_in = NOTICE_SECONDS;
    }
    return 0;
}

static MENU_SELECT_FUNC(heat_select)
{
    if (gui_menu_shown())
    {
        volatile struct heat_state *s = heat_state();
        int left = s ? heat_left(s, raise_of(heat_preset - 1)) : HEAT_NONE;
        int next = heat_step(heat_preset, delta, PRESET_MAX, left);
        if (next == heat_preset && delta < 0 && next > 0) NotifyBox(4000, "Too hot for a lower limit\nLet the camera cool down first");
        heat_preset = next;
    }
    else
    {
        /* menu_set_str_value_from_script() only counts up until the value fits */
        heat_preset = MOD(heat_preset + delta, (int) COUNT(raises));
    }
    set_raise(raise_of(heat_preset));
}

static MENU_UPDATE_FUNC(heat_update)
{
    volatile struct heat_state *s = heat_state();
    if (!rom_ok) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Needs EOS R8 firmware 1.5.0.");
    else if (blocked) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Unexpected values in Canon's memory. Limits not changed.");
    else if (!s) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Canon has not measured the temperature yet.");
    else if (heat_preset && heat_left(s, 0) <= 0) MENU_SET_WARNING(MENU_WARN_ADVICE, "Above Canon's limit. Don't hold the camera.");
    if (!s) return;

    char text[24];
    print_heat(text, sizeof(text), heat_nearest(s, applied));
    MENU_SET_RINFO("%s", text);
}

static struct menu_entry heat_menu[] = {
    {
        .name    = "Heat limit",
        .priv    = &heat_preset,
        .select  = heat_select,
        .update  = heat_update,
        .max     = PRESET_MAX,
        .choices = CHOICES("Canon", "+3 C", "+6 C", "+10 C"),
        .help    = "Housing may get warmer, for longer recording. Use a tripod.",
        .help2   = "Shows temperature / switch-off. +10 C is off after a restart.",
    },
};

/* Only "45.6" and the degree sign in a small font, in a box that turns orange and red. The bar's own colours would fill half the gaps too. */
static LVINFO_UPDATE_FUNC(heat_info)
{
    LVINFO_BUFFER(12);
    volatile struct heat_state *s = heat_state();
    if (!s) return;

    struct heat_nearest n = heat_nearest(s, applied);
    int warn = heat_level(n.limit - n.now, level), now = TENTHS(MAX(n.now, 0));
    int bg = warn == 2 ? COLOR_RED : warn ? COLOR_ORANGE : item->color_bg;
    int font = FONT(FONT_MONO_20, warn == 1 ? COLOR_BLACK : COLOR_WHITE, bg);
    snprintf(buffer, sizeof(buffer), "%d.%d" SYM_DEGREE, now / 10, now % 10);
    item->custom_drawing = 1;
    int width = bmp_string_width(font, buffer) + 6;
    item->width = width + BATTERY_WIDTH;
    item->height = fontspec_font(font)->height + 2;
    if (!can_draw) return;

    int x = item->x - item->width / 2;
    if (warn) bmp_fill(bg, x, item->y, width, item->height);
    bmp_printf(font, x + 3, item->y + 1, "%s", buffer);
}

static struct lvinfo_item heat_info_items[] = {
    {
        .name = "Heat",
        .which_bar = LV_TOP_BAR_ONLY,
        .update = heat_info,
        .preferred_position = 60,
        .priority = 10,
    },
};

static unsigned int heat_init(void)
{
    rom_ok = check_rom();
    if (heat_preset < 0 || heat_preset >= (int) PRESET_MAX) heat_preset = 0;
    menu_add("Movie", heat_menu, COUNT(heat_menu));
    lvinfo_add_items(heat_info_items, COUNT(heat_info_items));
    return 0;
}

static unsigned int heat_deinit(void)
{
    set_raise(0);
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(heat_init)
    MODULE_DEINIT(heat_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, heat_seconds_cbr, 0)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(heat_preset)
MODULE_CONFIGS_END()
