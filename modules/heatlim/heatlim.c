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

#include "heat_calc.h"

#define HEAT_STATE_PTR  0x61DCu
#define NOTICE_SECONDS  60

static const int16_t raises[] = { 0, HEAT_C(3), HEAT_C(6), HEAT_C(10) };
#define PRESET_MAX (COUNT(raises) - 1)

static CONFIG_INT("heatlim.preset", heat_preset, 0);

static int rom_ok = 0;
static int applied = 0;         /* the raise that is in Canon's tables now */
static int blocked = 0;         /* unexpected values: hands off until the next start */
static int notice_in = 0;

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

static unsigned int heat_seconds_cbr(unsigned int ctx)
{
    set_raise(raise_of(heat_preset));

    volatile struct heat_state *s = heat_state();
    if (notice_in > 0) notice_in--;
    if (s && applied && !notice_in && heat_left(s, 0) <= 0)
    {
        NotifyBox(5000, "Hotter than Canon's limit\nDon't hold the camera");
        notice_in = NOTICE_SECONDS;
    }
    return 0;
}

static MENU_SELECT_FUNC(heat_select)
{
    heat_preset = MOD(heat_preset + delta, (int) COUNT(raises));
    set_raise(raise_of(heat_preset));
}

static MENU_UPDATE_FUNC(heat_update)
{
    volatile struct heat_state *s = heat_state();
    if (!rom_ok) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Needs EOS R8 firmware 1.5.0.");
    else if (blocked) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Unexpected values in Canon's memory. Limits not changed.");
    else if (!s) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Canon has not measured the temperature yet.");
    else if (heat_preset && heat_left(s, 0) <= 0) MENU_SET_WARNING(MENU_WARN_ADVICE, "Above Canon's limit. Going back to Canon switches the camera off.");
}

static MENU_UPDATE_FUNC(heat_left_update)
{
    volatile struct heat_state *s = heat_state();
    if (!s)
    {
        MENU_SET_VALUE("?");
        return;
    }
    int hottest = HEAT_C(-30);
    for (int i = 0; i < HEAT_CHANNELS; i++) hottest = MAX(hottest, s->now[i]);
    MENU_SET_VALUE("%d C", heat_left(s, applied) / 16);
    MENU_SET_RINFO("Canon %d C, max %d C", heat_left(s, 0) / 16, hottest / 16);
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
        .help2   = "Limits of the electronics stay. +10 C is off after a restart.",
    },
    {
        .name    = "Heat left",
        .update  = heat_left_update,
        .icon_type = IT_ALWAYS_ON,
        .help    = "Degrees left before the camera switches off.",
        .help2   = "Right: left before Canon's own limit, and the hottest sensor.",
    },
};

static unsigned int heat_init(void)
{
    rom_ok = check_rom();
    if (heat_preset < 0 || heat_preset >= (int) PRESET_MAX) heat_preset = 0;
    menu_add("Movie", heat_menu, COUNT(heat_menu));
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
