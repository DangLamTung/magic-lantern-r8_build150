/* EOS R8 1.5.0 0xC5 touch input handling for fsgui (Film Shelf / Aspect /
 * WB Shift / Tools / Colour Creator).
 *
 * Verified in R8 1.5.0 ROM (rom0.bin):
 *   ev->param == 0xC5, ev->obj is a 12-byte _AllocateMemory(12) packet:
 *     +0x00 u16 raw_x (0..900)  -> x = raw_x * 720 / 900
 *     +0x02 u16 raw_y (0..600)  -> y = raw_y * 480 / 600
 *     +0x04 u32 is_touch (!= 0 down/move, 0 release)
 *     +0x08 u8  finger_id
 *
 * Zero-leak invariant: whenever fsgui swallows 0xC5 (returns FSGUI_KEY_EATEN),
 * it MUST free ev->obj via __priv_FreeMemory(). Whenever it returns
 * FSGUI_KEY_PASS, it MUST NOT free ev->obj (Canon frees it at 0xE0A01248).
 */
#include "fsgui_internal.h"

#ifndef FSGUI_HOST_TEST
extern void __priv_FreeMemory(void *ptr);
#else
extern void fsg_host_free(void *ptr);
#define __priv_FreeMemory fsg_host_free
#endif

#define FSG_EV_R8_TOUCH     0xC5
#define FSG_TOUCH_GRACE_MS  600
#define FSG_DRAG_PX         16
#define FSG_SHELF_STEP_PX   72
#define FSG_WHEEL_STEP_PX   48

/* Colour Creator wheel geometry (matches gui/fsg_creator.c) */
#define FSG_CR_CX           194
#define FSG_CR_CY           252
#define FSG_CR_R_IN         54
#define FSG_CR_R_HIT        165

/* WB grid geometry (matches gui/fsg_wb.c) */
#define FSG_WB_GX           71
#define FSG_WB_GY           98
#define FSG_WB_CELL         15
#define FSG_WB_GRID_PX      (19 * FSG_WB_CELL)

enum {
    Z_NONE = 0,
    Z_SHELF_BODY,
    Z_WB_GRID,
    Z_WB_KELVIN,
    Z_CR_WHEEL,
    Z_CR_SLIDER0,
    Z_CR_SLIDER1,
    Z_CR_SLIDER2,
    Z_CR_TONE_SH,
    Z_CR_TONE_HI,
    Z_CR_GRAPH,
    Z_CR_FX0,
    Z_CR_FX1,
    Z_CR_FX2,
    Z_CR_FX3,
    Z_CR_FX4,
    Z_LV_HEADER_BTN,
    Z_LV_CAROUSEL,
    Z_LV_WB_KELVIN,
    Z_LV_WB_PAD,
};

static struct {
    int     down;
    uint8_t fid;
    int     owner;      /* 0 idle, 1 fsgui, 2 Canon, 3 close-grace swallow,
                         * 4 LV [FILM] pill, 5 LV Film Bar */
    int     drag;
    int     x0, y0;
    int     lx, ly;
    int     zone;
    int     screen0;
    int     cr_screen0;
    int     lv_tab0;
    int     drag_steps;
    int     close_ms;
    int     close_n;
} fsg_t;

static int clamp_i(int v, int lo, int hi)
{
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static int abs_i(int v)
{
    return (v < 0) ? -v : v;
}

static int round_step(int v, int step, int lo, int hi)
{
    int s;
    if (v >= 0) s = ((v + step / 2) / step) * step;
    else        s = -(((-v + step / 2) / step) * step);
    return clamp_i(s, lo, hi);
}

static int map_range_step(int x, int x0, int w, int lo, int hi, int step)
{
    int dx = clamp_i(x - x0, 0, w);
    int v = lo + (dx * (hi - lo)) / w;
    return round_step(v, step, lo, hi);
}

static int fsg_ptr_ok(uint32_t p, uint32_t len)
{
#ifdef FSGUI_HOST_TEST
    (void)len;
    return p != 0;
#else
    if (p & 3u) return 0;
    if (p >= 0x1000u && p + len < 0x40000000u) return 1;
    if (p >= 0x40001000u && p + len < 0x7F000000u) return 1;
    return 0;
#endif
}

static int fsg_decode_c5(struct event *ev, int *x, int *y, int *is_touch,
                         uint8_t *fid)
{
    uintptr_t obj = (uintptr_t)(ev ? ev->obj : 0);
    if (!fsg_ptr_ok((uint32_t)obj, 12)) return 0;
#ifdef FSGUI_HOST_TEST
    const uint8_t *b = (const uint8_t *)obj;
    uint16_t raw_x = (uint16_t)(b[0] | (b[1] << 8));
    uint16_t raw_y = (uint16_t)(b[2] | (b[3] << 8));
    uint32_t td = (uint32_t)(b[4] | (b[5] << 8) | (b[6] << 16) | (b[7] << 24));
    *is_touch = td ? 1 : 0;
    *fid = b[8];
#else
    uint16_t raw_x = *(volatile uint16_t *)(obj + 0x00);
    uint16_t raw_y = *(volatile uint16_t *)(obj + 0x02);
    *is_touch = *(volatile uint32_t *)(obj + 0x04) ? 1 : 0;
    *fid = *(volatile uint8_t *)(obj + 0x08);
#endif
    *x = clamp_i(((int)raw_x * 720) / 900, 0, 719);
    *y = clamp_i(((int)raw_y * 480) / 600, 0, 479);
    return 1;
}

static int fsg_touch_grace(void)
{
    if (fsg_t.close_n == 0) return 0;
    return (uint32_t)(get_ms_clock() - fsg_t.close_ms) < (uint32_t)FSG_TOUCH_GRACE_MS;
}

void fsgui_touch_reset(void)
{
    fsg_t.down = 0;
    fsg_t.fid = 0;
    fsg_t.owner = 0;
    fsg_t.drag = 0;
    fsg_t.drag_steps = 0;
    fsg_t.zone = Z_NONE;
}

void fsgui_touch_mark_close(void)
{
    fsg_t.close_ms = get_ms_clock();
    fsg_t.close_n++;
}

static void fsg_close_now(void)
{
    fsg_run = 0;
    fsgui_touch_mark_close();
}

static void fsg_shelf_step(int delta)
{
    int cnt = fsg_shelf.count;
    int cur;
    if (cnt <= 0) return;
    cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
    cur = (cur + delta) % cnt;
    if (cur < 0) cur += cnt;
    fsg_sel_req = cur;
}

static void fsg_shelf_apply(void)
{
    if (!fsg_apply_busy && fsg_shelf.count > 0)
    {
        fsg_set_count++;
        fsg_apply_req = 1;
    }
}

static void fsg_wb_set_xy(int x, int y)
{
    int dx = x - FSG_WB_GX;
    int dy = y - FSG_WB_GY;
    int col = (dx < 0) ? 0 : (dx / FSG_WB_CELL);
    int row = (dy < 0) ? 0 : (dy / FSG_WB_CELL);
    if (col > 18) col = 18;
    if (row > 18) row = 18;
    fsg_wb.r = col - 9;
    fsg_wb.b = 9 - row;
    fsg_wb.moved = 1;
    fsg_wb.applied = 0;
    fsg_wb.saved_rec = 0;
}

static void fsg_wb_set_kelvin_x(int x)
{
    fsg_wb.kelvin = map_range_step(x, 500, 126, FSG_WB_K_MIN, FSG_WB_K_MAX,
                                   FSG_WB_K_STEP);
    fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
    fsg_wb.moved = 1;
    fsg_wb.applied = 0;
    fsg_wb.saved_rec = 0;
}

static void fsg_cr_set_slider(int tab, int x)
{
    int fld = fs_creator_tab_field[tab];
    fsg_cr.field = fld;
    if (fld == 0)
        fsg_cr.sat[fsg_cr.sel] = map_range_step(x, 410, 274, 0, 200, 10);
    else if (fld == 1)
        fsg_cr.rot[fsg_cr.sel] = map_range_step(x, 410, 274, -180, 180, 15);
    else
        fsg_cr.lum[fsg_cr.sel] = map_range_step(x, 410, 274, 0, 200, 10);
    fsg_cr.dirty = 1;
    fsg_cr.saved = 0;
}

static void fsg_cr_set_tone_bar(int is_hi, int x)
{
    int v = map_range_step(x, 446, 238, -60, 60, 2);
    fsg_cr.field = is_hi ? 1 : 0;
    if (is_hi) fsg_cr.highlight = v;
    else       fsg_cr.shadow = v;
    fsg_cr.dirty = 1;
    fsg_cr.saved = 0;
}

static void fsg_cr_set_graph(int x, int y)
{
    const int gx = 42, gy = 96, gw = 348, gh = 308;
    const int span = 90;
    if (x < gx + gw / 2)
    {
        /* Shadow (in = 51): higher value lifts curve UP */
        int y_neutral = gy + gh - 2 - (51 * (gh - 4)) / 255;
        int dy = y_neutral - y;
        fsg_cr.field = 0;
        fsg_cr.shadow = round_step((dy * 60) / span, 2, -60, 60);
    }
    else
    {
        /* Highlight (in = 204): higher value pulls curve DOWN */
        int y_neutral = gy + gh - 2 - (204 * (gh - 4)) / 255;
        int dy = y - y_neutral;
        fsg_cr.field = 1;
        fsg_cr.highlight = round_step((dy * 60) / span, 2, -60, 60);
    }
    fsg_cr.dirty = 1;
    fsg_cr.saved = 0;
}

static void fsg_cr_set_fx(int idx, int x)
{
    int *dst;
    fsg_cr.field = idx;
    switch (idx)
    {
    case 0: dst = &fsg_cr.grain; break;
    case 1: dst = &fsg_cr.grain_size; break;
    case 2: dst = &fsg_cr.halation; break;
    case 3: dst = &fsg_cr.chrome; break;
    default: dst = &fsg_cr.fx_blue; break;
    }
    if (idx <= 2)
        *dst = map_range_step(x, 24, 640, 0, 100, 2);
    else
        *dst = map_range_step(x, 24, 640, 0, 2, 1);
    fsg_cr.dirty = 1;
    fsg_cr.saved = 0;
}

static int fsg_cr_wheel_wedge_delta(int x, int y)
{
    static const int sin30[12] = {
        0, 500, 866, 1000, 866, 500, 0, -500, -866, -1000, -866, -500
    };
    int dx = x - FSG_CR_CX;
    int dy = y - FSG_CR_CY;
    int best_k = 0;
    int best_dot = -2000000000;
    int k;
    for (k = 0; k < 12; k++)
    {
        /* wedge_angle(sel+k) = k*300 + 900 -> screen unit vector:
         * ux = cos(k*30 + 90) = -sin30[k],
         * uy = -sin(k*30 + 90) = -sin30[(k+3)%12]. */
        int ux = -sin30[k];
        int uy = -sin30[(k + 3) % 12];
        int dot = dx * ux + dy * uy;
        if (dot > best_dot)
        {
            best_dot = dot;
            best_k = k;
        }
    }
    return best_k;
}

static int fsg_zone_at(int scr, int cr_scr, int x, int y)
{
    if (scr == 0)
    {
        if (y >= 48 && y <= 447) return Z_SHELF_BODY;
        return Z_NONE;
    }
    if (scr == 2)
    {
        if (x >= FSG_WB_GX - 15 && x <= FSG_WB_GX + FSG_WB_GRID_PX + 15 &&
            y >= FSG_WB_GY - 15 && y <= FSG_WB_GY + FSG_WB_GRID_PX + 15)
            return Z_WB_GRID;
        if (x >= 500 && x <= 626 && y >= 140 && y <= 178)
            return Z_WB_KELVIN;
        return Z_NONE;
    }
    if (scr == 4)
    {
        if (cr_scr == 0)
        {
            int dx = x - FSG_CR_CX;
            int dy = y - FSG_CR_CY;
            int d2 = dx * dx + dy * dy;
            if (x >= 410 && x <= 684)
            {
                if (y >= 112 && y <= 166) return Z_CR_SLIDER0;
                if (y >= 168 && y <= 222) return Z_CR_SLIDER1;
                if (y >= 224 && y <= 278) return Z_CR_SLIDER2;
            }
            if (d2 > FSG_CR_R_IN * FSG_CR_R_IN && d2 <= FSG_CR_R_HIT * FSG_CR_R_HIT)
                return Z_CR_WHEEL;
        }
        else if (cr_scr == 1)
        {
            if (x >= 446 && x <= 684)
            {
                if (y >= 114 && y <= 196) return Z_CR_TONE_SH;
                if (y >= 198 && y <= 280) return Z_CR_TONE_HI;
            }
            if (x >= 42 && x <= 390 && y >= 96 && y <= 404)
                return Z_CR_GRAPH;
        }
        else if (cr_scr == 2)
        {
            if (x >= 20 && x <= 680)
            {
                int i;
                for (i = 0; i < 5; i++)
                {
                    int y0 = 116 + i * 52;
                    if (y >= y0 && y <= y0 + 50)
                        return Z_CR_FX0 + i;
                }
            }
        }
    }
    return Z_NONE;
}

static void fsg_apply_live_zone(int zone, int x, int y)
{
    if (zone == Z_WB_GRID)
    {
        fsg_wb_set_xy(x, y);
        return;
    }
    if (zone == Z_WB_KELVIN)
    {
        fsg_wb_set_kelvin_x(x);
        return;
    }
    if (zone >= Z_CR_SLIDER0 && zone <= Z_CR_SLIDER2)
    {
        fsgui_creator_ensure();
        fsg_cr_set_slider(zone - Z_CR_SLIDER0, x);
        return;
    }
    if (zone == Z_CR_TONE_SH || zone == Z_CR_TONE_HI)
    {
        fsgui_creator_ensure();
        fsg_cr_set_tone_bar(zone == Z_CR_TONE_HI, x);
        return;
    }
    if (zone == Z_CR_GRAPH)
    {
        fsgui_creator_ensure();
        fsg_cr_set_graph(x, y);
        return;
    }
    if (zone >= Z_CR_FX0 && zone <= Z_CR_FX4)
    {
        fsgui_creator_ensure();
        fsg_cr_set_fx(zone - Z_CR_FX0, x);
    }
}

static void fsg_handle_drag(int x, int y)
{
    int z = fsg_t.zone;
    if (z == Z_SHELF_BODY)
    {
        while (fsg_t.lx - x >= FSG_SHELF_STEP_PX)
        {
            fsg_shelf_step(1);
            fsg_t.lx -= FSG_SHELF_STEP_PX;
            fsg_t.drag_steps++;
        }
        while (x - fsg_t.lx >= FSG_SHELF_STEP_PX)
        {
            fsg_shelf_step(-1);
            fsg_t.lx += FSG_SHELF_STEP_PX;
            fsg_t.drag_steps++;
        }
        return;
    }
    if (z == Z_CR_WHEEL)
    {
        fsgui_creator_ensure();
        while (fsg_t.lx - x >= FSG_WHEEL_STEP_PX)
        {
            fsg_cr.sel = (fsg_cr.sel + 1) % FS_CREATOR_WEDGES;
            fsg_t.lx -= FSG_WHEEL_STEP_PX;
            fsg_t.drag_steps++;
        }
        while (x - fsg_t.lx >= FSG_WHEEL_STEP_PX)
        {
            fsg_cr.sel = (fsg_cr.sel + FS_CREATOR_WEDGES - 1) % FS_CREATOR_WEDGES;
            fsg_t.lx += FSG_WHEEL_STEP_PX;
            fsg_t.drag_steps++;
        }
        return;
    }
    fsg_apply_live_zone(z, x, y);
}

static void fsg_handle_tap(int x, int y)
{
    int scr = fsg_t.screen0;
    if (scr == 0)
    {
        if (y < 48)
        {
            if (x >= 560) fsg_close_now();
            else          fsg_screen = (fsg_screen + 1) % 4;
            return;
        }
        if (y >= 448)
        {
            if (x < 340)      fsg_screen = (fsg_screen + 1) % 4;
            else if (x < 520) fsg_shelf_apply();
            else              fsg_close_now();
            return;
        }
        if (y >= 352)
        {
            if (x >= 302 && x <= 418) fsg_shelf_apply();
            else if (x < 302)
            {
                if (x >= 190)     fsg_shelf_step(-1);
                else if (x >= 96) fsg_shelf_step(-2);
                else              fsg_shelf_step(-3);
            }
            else
            {
                if (x <= 530)      fsg_shelf_step(1);
                else if (x <= 624) fsg_shelf_step(2);
                else               fsg_shelf_step(3);
            }
            return;
        }
        /* Main card: only the ACTIVE LOOK pill applies; margins browse; body ignores taps */
        if (x >= 336 && x <= 502 && y >= 276 && y <= 340)
            fsg_shelf_apply();
        else if (x < 220)
            fsg_shelf_step(-1);
        else if (x > 502)
            fsg_shelf_step(1);
        return;
    }

    if (scr == 1)
    {
        int i;
        if (y < 44)
        {
            if (x >= 560)      fsg_close_now();
            else if (x < 120)  fsg_screen = 0;
            else if (x < 240)  fsg_screen = 1;
            else if (x < 334)  fsg_screen = 2;
            else if (x < 444)  fsg_screen = 3;
            else               fsg_screen = (fsg_screen + 1) % 4;
            return;
        }
        if (y >= 446)
        {
            if (x < 360)      fsg_aspect_req = fsg_aspect_sel + 1;
            else if (x < 560) fsg_screen = (fsg_screen + 1) % 4;
            else              fsg_close_now();
            return;
        }
        if (x >= 20 && x <= 396)
        {
            for (i = 0; i < FSG_LV_ASPECT_N; i++)
            {
                int ry = 58 + i * 52;
                if (y >= ry && y <= ry + 46)
                {
                    fsg_aspect_sel = i;
                    fsg_aspect_req = i + 1;
                    return;
                }
            }
        }
        if (x >= 416 && x <= 700)
        {
            if (y >= 266 && y <= 312)
                fsg_xpan_lv_req = 1;
            else if (y >= 324 && y <= 370)
                fsg_aspect_req = fsg_aspect_sel + 1;
        }
        return;
    }

    if (scr == 2)
    {
        if (y < 44)
        {
            if (x >= 560) fsg_close_now();
            else          fsg_screen = (fsg_screen + 1) % 4;
            return;
        }
        if (y >= 444)
        {
            if (x < 400)      fsg_wb_req = 1;
            else if (x < 560) fsg_screen = (fsg_screen + 1) % 4;
            else              fsg_close_now();
            return;
        }
        if (fsg_t.zone == Z_WB_GRID)
        {
            fsg_wb_set_xy(x, y);
            return;
        }
        if (x >= 424 && y >= 54 && y <= 439)
        {
            if (y >= 80 && y <= 120)
            {
                int m = fsg_wb.wb_mode + ((x < 563) ? -1 : 1);
                if (m < 0) m = FSG_WB_MODE_COUNT - 1;
                if (m >= FSG_WB_MODE_COUNT) m = 0;
                fsg_wb.wb_mode = m;
                if (m == FSG_WB_MODE_KELVIN &&
                    (fsg_wb.kelvin < FSG_WB_K_MIN || fsg_wb.kelvin > FSG_WB_K_MAX))
                    fsg_wb.kelvin = 5500;
                fsg_wb.moved = 1;
                fsg_wb.applied = 0;
                fsg_wb.saved_rec = 0;
            }
            else if (y >= 136 && y <= 182)
            {
                if (x < 500 || x > 626)
                {
                    int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                            ? fsg_wb.kelvin : 5500;
                    k += (x > 626) ? FSG_WB_K_STEP : -FSG_WB_K_STEP;
                    fsg_wb.kelvin = clamp_i(k, FSG_WB_K_MIN, FSG_WB_K_MAX);
                    fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
                    fsg_wb.moved = 1;
                    fsg_wb.applied = 0;
                    fsg_wb.saved_rec = 0;
                }
                else
                {
                    fsg_wb_set_kelvin_x(x);
                }
            }
            else if (y >= 188 && y <= 250)
            {
                fsg_wb.r = 0;
                fsg_wb.b = 0;
                fsg_wb.moved = 1;
                fsg_wb.applied = 0;
                fsg_wb.saved_rec = 0;
            }
            else if (y >= 314 && y <= 358)
            {
                fsg_wb_req = 1;
            }
            else if (y >= 360 && y <= 410)
            {
                fsg_wb_save_req = 1;
            }
        }
        return;
    }

    if (scr == 3)
    {
        int i;
        if (y < 44)
        {
            if (x >= 560) fsg_close_now();
            else          fsg_screen = (fsg_screen + 1) % 4;
            return;
        }
        if (y >= 440)
        {
            if (x < 340)      fsg_tool_req = fsg_tool_sel + 1;
            else if (x < 560) fsg_screen = (fsg_screen + 1) % 4;
            else              fsg_close_now();
            return;
        }
        if (x >= 20 && x <= 700)
        {
            for (i = 0; i < FSGUI_TOOL_N; i++)
            {
                int ry = 60 + i * 46;
                if (y >= ry && y <= ry + 40)
                {
                    fsg_tool_sel = i;
                    fsg_tool_req = i + 1;
                    return;
                }
            }
        }
        return;
    }

    if (scr == 4)
    {
        int cr_scr = fsg_t.cr_screen0;
        fsgui_creator_ensure();
        if (y < 44)
        {
            if (x >= 520) fsg_close_now();
            else          fs_creator_step(&fsg_cr, 6); /* A_Q: next panel */
            return;
        }
        if (y >= 444)
        {
            if (x < 420)
            {
                if (fsg_cr.screen == 3) fsgui_creator_set_slot(fsg_cr.slot_pick);
                fsg_cr_save_req = 1;
            }
            else if (x < 580)
            {
                fs_creator_step(&fsg_cr, 6);
            }
            else
            {
                fsg_close_now();
            }
            return;
        }
        if (cr_scr == 0)
        {
            int dx = x - FSG_CR_CX;
            int dy = y - FSG_CR_CY;
            int d2 = dx * dx + dy * dy;
            if (y >= 52 && y <= 82)
            {
                if (x >= 18 && x <= 134)       fsg_cr.field = 0; /* Sat */
                else if (x >= 136 && x <= 254) fsg_cr.field = 2; /* Lum */
                else if (x >= 256 && x <= 374) fsg_cr.field = 1; /* Hue */
                return;
            }
            if (x >= 410 && x <= 684 && y >= 352 && y <= 424)
            {
                fsg_cr_save_req = 1;
                return;
            }
            if (fsg_t.zone >= Z_CR_SLIDER0 && fsg_t.zone <= Z_CR_SLIDER2)
            {
                fsg_cr_set_slider(fsg_t.zone - Z_CR_SLIDER0, x);
                return;
            }
            if (d2 <= FSG_CR_R_IN * FSG_CR_R_IN)
            {
                fs_creator_step(&fsg_cr, 5); /* A_SET: cycle series */
                return;
            }
            if (d2 <= FSG_CR_R_HIT * FSG_CR_R_HIT)
            {
                int k = fsg_cr_wheel_wedge_delta(x, y);
                fsg_cr.sel = (fsg_cr.sel + k) % FS_CREATOR_WEDGES;
            }
            return;
        }
        if (cr_scr == 1)
        {
            if (x >= 446 && x <= 684 && y >= 350 && y <= 424)
            {
                fsg_cr_save_req = 1;
                return;
            }
            fsg_apply_live_zone(fsg_t.zone, x, y);
            return;
        }
        if (cr_scr == 2)
        {
            if (y >= 380 && y <= 426)
            {
                fsg_cr_save_req = 1;
                return;
            }
            fsg_apply_live_zone(fsg_t.zone, x, y);
            return;
        }
        if (cr_scr == 3)
        {
            int i;
            if (y >= 380 && y <= 426)
            {
                fsgui_creator_set_slot(fsg_cr.slot_pick);
                fsg_cr_save_req = 1;
                return;
            }
            for (i = 0; i < FS_CREATOR_SLOTS; i++)
            {
                int col = i / 5;
                int row = i % 5;
                int x0 = 16 + col * 352;
                int y0 = 134 + row * 52;
                if (x >= x0 && x <= x0 + 336 && y >= y0 && y <= y0 + 44)
                {
                    fsg_cr.slot_pick = i;
                    fsg_cr.slot_request = 1;
                    return;
                }
            }
        }
    }
}

static int fsg_lv_zone_at(int tab, int x, int y)
{
    if (y >= FSG_LV_BAR_Y && y < FSG_LV_BODY_Y)
        return Z_LV_HEADER_BTN;
    if (y >= FSG_LV_BODY_Y && y < FSG_LV_FTR_Y)
    {
        if (tab == 2)
            return Z_NONE;
        if (tab == 1)
        {
            if (x >= FSG_LV_WB_K_SLD_X0 && x <= FSG_LV_WB_K_SLD_X1 &&
                y >= FSG_LV_WB_K_Y0 && y <= FSG_LV_WB_K_Y1)
                return Z_LV_WB_KELVIN;
            if (x >= FSG_LV_WB_PAD_X0 && x <= FSG_LV_WB_PAD_X1 &&
                y >= FSG_LV_WB_PAD_Y0 && y <= FSG_LV_WB_PAD_Y1)
                return Z_LV_WB_PAD;
            return Z_NONE;
        }
        return Z_LV_CAROUSEL;
    }
    return Z_NONE;
}

static void fsg_lv_apply_wb_zone(int zone, int x, int y)
{
    if (zone == Z_LV_WB_KELVIN)
    {
        int sw = FSG_LV_WB_K_SLD_X1 - FSG_LV_WB_K_SLD_X0;
        fsg_wb.kelvin = map_range_step(x, FSG_LV_WB_K_SLD_X0, sw,
                                       FSG_WB_K_MIN, FSG_WB_K_MAX, FSG_WB_K_STEP);
        fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
        fsg_wb.moved = 1;
        fsg_wb.saved_rec = 0;
        fsgui_lv_schedule_wb(120);
        return;
    }
    if (zone == Z_LV_WB_PAD)
    {
        int r = map_range_step(x, FSG_LV_WB_PAD_X0 + 8, FSG_LV_WB_PAD_W - 16, -9, 9, 1);
        int b = -map_range_step(y, FSG_LV_WB_PAD_Y0 + 8, FSG_LV_WB_PAD_H - 16, -9, 9, 1);
        fsg_wb.r = clamp_i(r, -9, 9);
        fsg_wb.b = clamp_i(b, -9, 9);
        fsg_wb.moved = 1;
        fsg_wb.saved_rec = 0;
        fsgui_lv_schedule_wb(120);
    }
}

static void fsg_lv_handle_tap(int x, int y)
{
    if (y >= FSG_LV_BAR_Y && y < FSG_LV_BODY_Y)
    {
        if (x >= FSG_LV_BTN_FILM_X0 && x <= FSG_LV_BTN_FILM_X1)
        {
            fsg_lv_tab = 0;
            fsg_lv_dirty = 1;
        }
        else if (x >= FSG_LV_BTN_WB_X0 && x <= FSG_LV_BTN_WB_X1)
        {
            fsg_lv_tab = 1;
            fsg_lv_dirty = 1;
        }
        else if (x >= FSG_LV_BTN_RATIO_X0 && x <= FSG_LV_BTN_RATIO_X1)
        {
            fsg_lv_tab = 2;
            fsg_lv_dirty = 1;
        }
        else if (x >= FSG_LV_BTN_FULL_X0 && x <= FSG_LV_BTN_FULL_X1)
        {
            fsg_lv_open_full_req = 1;
            fsgui_lv_close();
        }
        else if (x >= FSG_LV_BTN_CLOSE_X0 && x <= FSG_LV_BTN_CLOSE_X1)
        {
            fsgui_lv_close();
        }
        return;
    }
    if (y < FSG_LV_BODY_Y || y >= FSG_LV_FTR_Y)
        return;

    if (fsg_t.lv_tab0 == 0)
    {
        int cnt = fsg_shelf.count;
        if (cnt <= 0) return;
        if (x < 28)
        {
            fsgui_lv_step(-1, 80);
            return;
        }
        if (x > 692)
        {
            fsgui_lv_step(1, 80);
            return;
        }
        int dx = x - 360;
        int offset = (dx >= 0) ? (dx + FSG_LV_CARD_PITCH / 2) / FSG_LV_CARD_PITCH
                               : -((-dx + FSG_LV_CARD_PITCH / 2) / FSG_LV_CARD_PITCH);
        fsgui_lv_step(offset, 60);
        return;
    }

    if (fsg_t.lv_tab0 == 2)
    {
        if (y >= FSG_LV_ASP_CARD_Y0 && y <= FSG_LV_ASP_CARD_Y1)
        {
            for (int i = 0; i < FSG_LV_ASPECT_N; i++)
            {
                int px0 = FSG_LV_ASP_CARD_X0 + i * (FSG_LV_ASP_CARD_W + FSG_LV_ASP_CARD_GAP);
                if (x >= px0 && x <= px0 + FSG_LV_ASP_CARD_W)
                {
                    fsgui_lv_select_aspect(i, 0);
                    return;
                }
            }
            return;
        }
        if (y >= FSG_LV_ASP_ACT_Y0 && y <= FSG_LV_ASP_ACT_Y1)
        {
            if (x >= FSG_LV_ASP_LV_X0 && x <= FSG_LV_ASP_LV_X1)
            {
                fsg_lv_xpan_lv_req = 1;
                fsg_lv_dirty = 1;
                return;
            }
            if (x >= FSG_LV_ASP_RST_X0 && x <= FSG_LV_ASP_RST_X1)
            {
                fsgui_lv_select_aspect(0, 0);
                return;
            }
        }
        return;
    }

    /* WB sub-tab taps */
    if (y >= FSG_LV_WB_PILL_Y0 && y <= FSG_LV_WB_PILL_Y1)
    {
        int i;
        for (i = 0; i < FSG_LV_WB_PILL_N; i++)
        {
            int px0 = FSG_LV_WB_PILL_X0 + i * (FSG_LV_WB_PILL_W + FSG_LV_WB_PILL_GAP);
            if (x >= px0 && x <= px0 + FSG_LV_WB_PILL_W)
            {
                fsg_wb.wb_mode = fsgui_lv_wb_mode_from_pill(i);
                if (fsg_wb.wb_mode == FSG_WB_MODE_KELVIN &&
                    (fsg_wb.kelvin < FSG_WB_K_MIN || fsg_wb.kelvin > FSG_WB_K_MAX))
                    fsg_wb.kelvin = 5500;
                fsg_wb.moved = 1;
                fsg_wb.saved_rec = 0;
                fsgui_lv_schedule_wb(80);
                return;
            }
        }
    }
    if (y >= FSG_LV_WB_K_Y0 && y <= FSG_LV_WB_K_Y1)
    {
        if (x >= FSG_LV_WB_K_MIN_X0 && x <= FSG_LV_WB_K_MIN_X1)
        {
            int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                    ? fsg_wb.kelvin : 5500;
            fsg_wb.kelvin = clamp_i(k - FSG_WB_K_STEP, FSG_WB_K_MIN, FSG_WB_K_MAX);
            fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(80);
            return;
        }
        if (x >= FSG_LV_WB_K_PLS_X0 && x <= FSG_LV_WB_K_PLS_X1)
        {
            int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                    ? fsg_wb.kelvin : 5500;
            fsg_wb.kelvin = clamp_i(k + FSG_WB_K_STEP, FSG_WB_K_MIN, FSG_WB_K_MAX);
            fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(80);
            return;
        }
    }
    if (y >= FSG_LV_WB_ACT_Y0 && y <= FSG_LV_WB_ACT_Y1)
    {
        if (x >= FSG_LV_WB_RST_X0 && x <= FSG_LV_WB_RST_X1)
        {
            fsg_lv_wb_reset_req = 1;
            return;
        }
        if (x >= FSG_LV_WB_SAV_X0 && x <= FSG_LV_WB_SAV_X1)
        {
            fsg_lv_wb_save_req = 1;
            return;
        }
    }
}

int fsgui_touch_c5(struct event *ev)
{
    int x = 0, y = 0, is_touch = 0;
    uint8_t fid = 0;
    int kind; /* 1 down, 2 move, 3 up */
    int take;

    if (!ev || ev->param != FSG_EV_R8_TOUCH)
        return FSGUI_KEY_PASS;
    if (!fsg_decode_c5(ev, &x, &y, &is_touch, &fid))
        return FSGUI_KEY_PASS; /* malformed: pass untouched, never free */

    /* Clear stale close-grace ownership if ML Menu intervened before UP */
    if (!fsg_run && !fsg_lv_open && !fsg_touch_grace() && fsg_t.owner == 3)
    {
        fsg_t.owner = 0;
        fsg_t.down = 0;
    }
    /* Never track Canon LiveView touches when closed and pill hidden */
    if (!fsg_run && !fsg_lv_open && !fsg_lv_pill_shown && !fsg_touch_grace() && fsg_t.owner == 0)
        return FSGUI_KEY_PASS;

    if (is_touch)
    {
        if (!fsg_t.down)
        {
            fsg_t.down = 1;
            fsg_t.fid = fid;
            kind = 1;
        }
        else if (fid == fsg_t.fid)
        {
            kind = 2;
        }
        else
        {
            /* 2nd finger: swallow + free if fsgui owns gesture, else pass */
            if (fsg_t.owner == 1 || fsg_t.owner == 3 ||
                fsg_t.owner == 4 || fsg_t.owner == 5)
            {
                __priv_FreeMemory(ev->obj);
                return FSGUI_KEY_EATEN;
            }
            return FSGUI_KEY_PASS;
        }
    }
    else
    {
        if (fsg_t.down && fid == fsg_t.fid)
        {
            fsg_t.down = 0;
            kind = 3;
        }
        else
        {
            if (fsg_t.owner == 1 || fsg_t.owner == 3 ||
                fsg_t.owner == 4 || fsg_t.owner == 5)
            {
                __priv_FreeMemory(ev->obj);
                return FSGUI_KEY_EATEN;
            }
            return FSGUI_KEY_PASS;
        }
    }

    if (kind == 1 || fsg_t.owner == 0)
    {
        if (fsg_run)
        {
            fsg_t.owner = 1;
        }
        else if (fsg_lv_open)
        {
            if (y < FSG_LV_BAR_Y)
            {
                /* Tap above the bottom bar dismisses it and swallows the whole gesture. */
                fsgui_lv_close();
                fsg_t.owner = 3;
            }
            else
            {
                fsg_t.owner = 5;
            }
        }
        else if (fsg_lv_pill_shown &&
                 x >= FSG_LV_PILL_HIT_X0 && x <= FSG_LV_PILL_HIT_X1 &&
                 y >= FSG_LV_PILL_HIT_Y0 && y <= FSG_LV_PILL_HIT_Y1)
        {
            fsg_t.owner = 4;
        }
        else if (fsg_touch_grace())
        {
            fsg_t.owner = 3;
        }
        else
        {
            fsg_t.owner = 2;
        }
    }
    take = (fsg_t.owner == 1 || fsg_t.owner == 3 ||
            fsg_t.owner == 4 || fsg_t.owner == 5);

    if (fsg_t.owner == 4)
    {
        if (kind == 1)
        {
            fsg_t.x0 = x;
            fsg_t.y0 = y;
        }
        else if (kind == 3)
        {
            if (abs_i(x - fsg_t.x0) <= 48 && abs_i(y - fsg_t.y0) <= 48)
                fsgui_lv_open(0);
        }
    }
    else if (fsg_t.owner == 5 && fsg_lv_open)
    {
        if (kind == 1)
        {
            fsg_t.drag = 0;
            fsg_t.x0 = x;
            fsg_t.y0 = y;
            fsg_t.lx = x;
            fsg_t.ly = y;
            fsg_t.lv_tab0 = fsg_lv_tab;
            fsg_t.zone = fsg_lv_zone_at(fsg_t.lv_tab0, x, y);
            if (fsg_t.zone == Z_LV_WB_KELVIN || fsg_t.zone == Z_LV_WB_PAD)
                fsg_lv_apply_wb_zone(fsg_t.zone, x, y);
        }
        else if (kind == 2)
        {
            if (fsg_t.zone == Z_LV_CAROUSEL)
            {
                if (!fsg_t.drag && abs_i(x - fsg_t.x0) > 12)
                    fsg_t.drag = 1;
                if (fsg_t.drag)
                {
                    fsg_lv_drag_active = 1;
                    fsg_lv_drag_px = x - fsg_t.x0;
                    fsg_lv_dirty = 1;
                }
            }
            else if (fsg_t.zone == Z_LV_WB_KELVIN || fsg_t.zone == Z_LV_WB_PAD)
            {
                fsg_lv_apply_wb_zone(fsg_t.zone, x, y);
            }
        }
        else
        {
            if (fsg_t.drag && fsg_t.zone == Z_LV_CAROUSEL)
            {
                int dx = x - fsg_t.x0;
                int d = -dx;
                int step = (d >= 0) ? (d + FSG_LV_CARD_PITCH / 2) / FSG_LV_CARD_PITCH
                                    : -((-d + FSG_LV_CARD_PITCH / 2) / FSG_LV_CARD_PITCH);
                if (step == 0 && abs_i(dx) >= 24)
                    step = (dx < 0) ? 1 : -1;
                /* fsg_lv_drag_px stays: the bar moves its strip by it, then clears it */
                fsgui_lv_step(step, 80);
                fsg_lv_drag_active = 0;
            }
            else if (!fsg_t.drag)
            {
                fsg_lv_handle_tap(x, y);
            }
            else if (fsg_t.zone == Z_LV_WB_KELVIN || fsg_t.zone == Z_LV_WB_PAD)
            {
                fsg_lv_apply_wb_zone(fsg_t.zone, x, y);
            }
            fsg_t.zone = Z_NONE;
            fsg_t.drag = 0;
        }
    }
    else if (fsg_t.owner == 1 && fsg_run)
    {
        if (kind == 1)
        {
            fsg_t.drag = 0;
            fsg_t.drag_steps = 0;
            fsg_t.x0 = x;
            fsg_t.y0 = y;
            fsg_t.lx = x;
            fsg_t.ly = y;
            fsg_t.screen0 = fsg_screen;
            fsg_t.cr_screen0 = fsg_cr.screen;
            fsg_t.zone = fsg_zone_at(fsg_t.screen0, fsg_t.cr_screen0, x, y);
            /* Immediate response for direct manipulation zones */
            if (fsg_t.zone != Z_NONE && fsg_t.zone != Z_SHELF_BODY &&
                fsg_t.zone != Z_CR_WHEEL)
            {
                fsg_apply_live_zone(fsg_t.zone, x, y);
            }
        }
        else if (kind == 2)
        {
            if (!fsg_t.drag &&
                (abs_i(x - fsg_t.x0) > FSG_DRAG_PX ||
                 abs_i(y - fsg_t.y0) > FSG_DRAG_PX))
            {
                fsg_t.drag = 1;
            }
            if (fsg_t.drag)
                fsg_handle_drag(x, y);
        }
        else
        {
            if (!fsg_t.drag)
                fsg_handle_tap(x, y);
            else if (fsg_t.drag_steps == 0 &&
                     (fsg_t.zone == Z_SHELF_BODY || fsg_t.zone == Z_CR_WHEEL) &&
                     abs_i(x - fsg_t.x0) >= 24 &&
                     abs_i(x - fsg_t.x0) > abs_i(y - fsg_t.y0))
            {
                if (fsg_t.zone == Z_SHELF_BODY)
                {
                    fsg_shelf_step(x < fsg_t.x0 ? 1 : -1);
                }
                else
                {
                    fsgui_creator_ensure();
                    fsg_cr.sel = (fsg_cr.sel +
                                  (x < fsg_t.x0 ? 1 : FS_CREATOR_WEDGES - 1)) %
                                 FS_CREATOR_WEDGES;
                }
            }
            else if (fsg_t.zone != Z_SHELF_BODY && fsg_t.zone != Z_CR_WHEEL &&
                     fsg_t.zone != Z_NONE)
                fsg_apply_live_zone(fsg_t.zone, x, y);
            fsg_t.zone = Z_NONE;
            fsg_t.drag = 0;
            fsg_t.drag_steps = 0;
        }
    }

    if (kind == 3)
        fsg_t.owner = 0;

    if (take)
    {
        __priv_FreeMemory(ev->obj);
        return FSGUI_KEY_EATEN;
    }
    return FSGUI_KEY_PASS;
}
