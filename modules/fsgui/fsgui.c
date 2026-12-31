/* Film Shelf / Colour Creator / White Balance GUI module for Canon EOS R8. */
#include "fsgui_internal.h"

fsg_shelf_t    fsg_shelf;
fs_wb_t        fsg_wb;
static fs_spring_t    fsg_spring;
char           fsg_paths[FSG_MAX_LABELS][96];
char           fsg_names[FSG_MAX_LABELS][36];
int            fsg_real_files;

volatile int   fsg_run;
static volatile int   fsg_task_alive;     /* draw task has not finished its cleanup */
static void          *fsg_draw_stack;
extern WEAK_FUNC(ret_0) uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                                       void *entry, void *arg, void **stack_mem);
volatile int   fsg_screen;        /* 0 shelf, 1 aspect, 2 wb,
                                   * 3 tools, 4 colour creator      */
fs_creator_t   fsg_cr;             /* the 12-wedge wheel's state     */
/* In-shutter grain/halation switch. Lives in the menu only: yuvhook re-reads the
 * bridge file on demand, so persisting it here is not required. */
int            fsg_photo_look_on;
int            fsg_hal_radius_from_recipe = 16;
int            fsg_cr_ready;
volatile int   fsg_cr_save_req;    /* PLAY pressed on the wheel      */
char           fsg_slot_names[FS_CREATOR_SLOTS][24];

/* Cheap signature of everything the creator screen draws, so the 30 ms loop can
 * skip a full 720x480 repaint when nothing changed (review F22). A periodic
 * refresh still happens in case Canon's overlay drew over us. */
static uint32_t fsgui_creator_sig(void)
{
    uint32_t h = 2166136261u;
    int i;
#define YH_MIX(v) do { h ^= (uint32_t)(v); h *= 16777619u; } while (0)
    YH_MIX(fsg_cr.sel); YH_MIX(fsg_cr.field); YH_MIX(fsg_cr.screen);
    YH_MIX(fsg_cr.slot_cur); YH_MIX(fsg_cr.slot_pick);
    YH_MIX(fsg_cr.dirty); YH_MIX(fsg_cr.saved); YH_MIX(fsg_cr.save_err);
    YH_MIX(fsg_cr.shadow); YH_MIX(fsg_cr.highlight);
    YH_MIX(fsg_cr.grain); YH_MIX(fsg_cr.grain_size); YH_MIX(fsg_cr.halation);
    YH_MIX(fsg_cr.chrome); YH_MIX(fsg_cr.fx_blue);
    for (i = 0; i < FS_CREATOR_WEDGES; i++)
    {
        YH_MIX(fsg_cr.sat[i]); YH_MIX(fsg_cr.rot[i]); YH_MIX(fsg_cr.lum[i]);
    }
#undef YH_MIX
    return h;
}

static uint32_t fsg_cr_sig_last;
int      fsg_cr_sig_valid;
static int      fsg_cr_refresh;

volatile int   fsg_sel_req = -1;  /* requested selection from keys */
volatile int   fsg_apply_req;     /* 1 = SET pressed, apply selected */
volatile int   fsg_apply_busy;
static volatile int   fsg_dump_req;      /* 1 = dump User Def 1 blob to SD */
volatile int   fsg_wb_req;        /* 1 = SET pressed on the WB screen */
volatile int   fsg_wb_save_req;   /* 1 = PLAY pressed on the WB screen */
/* 0=OFF, 1=REC (Photo LV), 2=* AE-Lock, 3=AF Point [ ], 4=TRASH (hold=ML) */
static CONFIG_INT("fsgui.shortcut_btn", fsg_shortcut_btn, 1);
/* 0=OFF, 1=LiveView Film Bar, 2=Next film (instant) */
static CONFIG_INT("fsgui.mfn_cycle", fsg_mfn_cycle, 1);
/* 0=OFF, 1=ON (Photo LV floating [FILM] touch pill) */
CONFIG_INT("fsgui.lv_pill", fsg_lv_pill, 1);
static volatile int fsg_mfn_eat_up;
static volatile int fsg_quick_busy;
static volatile int fsg_quick_pending;
static void *fsg_quick_stack;
static volatile int fsg_trash_down;
static volatile int fsg_trash_task_active;
static void *fsg_trash_stack;
static volatile int fsg_shortcut_eat_up;
volatile int   fsg_aspect_req;    /* 1..FSG_LV_ASPECT_N = aspect idx+1 to apply */
volatile int   fsg_xpan_lv_req;   /* 1 = cycle xpan_mmu Native LV mode */
volatile int   fsg_tool_req;      /* 1..3 = tool index+1 requested */
volatile int   fsg_lens_req;      /* 1 = inject a fake RF lens for testing */

int            fsg_set_count;
static int            fsg_last_rc = -999;
uint32_t       fsg_last_len;
static char           fsg_status[96];

/* ---- .REC recipe side-car support (ML/FILM/<NAME>.REC) ---- */

fsg_rec_t      fsg_recs[FSG_MAX_LABELS];
unsigned char  fsg_group[FSG_MAX_LABELS];   /* FSG_GRP_* of each film, in shelf order */
int            fsg_active_idx = -1;
char           fsg_active_name[40];

static int            fsg_last_key;         /* diagnostics: last module key code */
static volatile int   fsg_last_raw_key = -1; /* diagnostics: last raw event->param (never wiped) */
static volatile int   fsg_key_hist[4] = { -1, -1, -1, -1 }; /* last 4 raw params (< 0x9F) */
static volatile int   fsg_key_log[32];      /* user button/dial params (< 0x9F) for FSGUI_KEYS.LOG */
static volatile int   fsg_key_log_n;

/* Codes above half-shutter are Canon's own events. The buttons are below it: Canon's
 * switch table (0xE010C2B6) gives each button one code, LEFT is 0x3E. In LiveView
 * idle a cross key with a job in Canon's "Customize buttons" sends none at all.
 * Keep the ones that are not in the list below, so that FSGUI_KEYS.LOG and the status
 * line can tell which code a key that does nothing sends. */
static volatile int   fsg_odd_key[8];
static volatile int   fsg_odd_key_n;
static volatile int   fsg_odd_key_last = -1;

static int fsg_is_background_event(int p)
{
    return p == 0xAA || p == 0xAB || p == 0xBB || p == 0xC5 || p == 0xC7 || p == 0xF9;
}

static void fsg_note_odd_key(int p)
{
    int i;
    if (p <= 0x9F || p > 0xFF || fsg_is_background_event(p)) return;
    fsg_odd_key_last = p;
    for (i = 0; i < fsg_odd_key_n; i++)
        if (fsg_odd_key[i] == p) return;
    if (fsg_odd_key_n < 8) fsg_odd_key[fsg_odd_key_n++] = p;
}
static volatile int   fsg_close_req;        /* 1 = SET applied, return to LiveView */

/* ---- Aspect Ratio picker (screen 1). The numeric PropMgr id for the
 * Canon "Cropping/aspect ratio" setting is NOT proven for R8 1.5.0, so the
 * module never guesses it: it records the desired ratio and tells the user
 * where to apply it. XPan 2.71:1 additionally needs the ROM ratio patch. ---- */

const fsg_aspect_t fsg_aspects[FSGUI_ASPECT_N] =
{
    { "3:2  Full Frame",  "Canon 16:9 slot = OFF",           0 },
    { "XPan 2.71:1",      "needs ROM patch @0xE066CC8A",     7 },
    { "16:9 Cinema",      "Canon 16:9 slot, stock ratio",    7 },
    { "4:3  Medium",      "Canon 4:3 slot",                  2 },
    { "1:1  Square",      "Canon 1:1 slot",                  1 },
};

int            fsg_aspect_sel;
int            fsg_aspect_saved = -1;

/* ---- Tools screen (screen 3) ---- */
int            fsg_tool_sel;
static const char    *fsg_tool_labels[FSGUI_TOOL_N] =
{
    "Dump User Def 1 -> SD",
    "Reload ML/FILM/ from SD",
    "Reset WB Shift to 0/0",
};

/* Captured User Def 1 blob header from Canon PropMgr (for read-only dump).
 * NEVER allocate here: a PropMgr handler runs inside DryOS's own task and a
 * 400+ KB fio_malloc() there starves AllocateMemory and crashes the camera
 * (verified on hardware: "ASSERT: nullptr at Prima::SensorDriverState.c"). */
/* Static 83,036-byte capture buffer in module .bss (ZERO malloc inside PropMgr
 * task, 100% crash-safe!). Captures the full PROP_PC_FLAVOR1_PARAM blob when
 * DryOS delivers it on module registration. */
/* Reuse ML core's r8_flavor1_hdr (populated by src/propvalues.c) instead of
 * keeping a duplicate 83 KB BSS copy or second PROP_HANDLER in fsgui.mo. */

/* Diagnostic: PTP_SetPictureStylePCFlavorParam (0xE048E45E) posts msg[0] =
 * 0x04010000, while ML names the property 0x04010001. Watch BOTH so the
 * write path can be identified empirically instead of guessed. */
static volatile uint32_t fsg_f0_len;
static volatile char     fsg_f0_name[16];

PROP_HANDLER(0x04010000)
{
    fsg_f0_len = len;
    if (buf && len > 6)
        memcpy((void *)fsg_f0_name, (char *)buf + 6, 15);
}

/* ---------- screen 1: NATIVE ASPECT RATIO picker ---------- */
static const struct {
    const char *label;
    const char *detail;
    int h;
} fsg_xpan_items[FSG_LV_ASPECT_N] = {
    { "16:9  Stock (OFF)", "6000x3368  Canon 16:9 slot", 3368 },
    { "65:24 XPan",        "6000x2208  Hasselblad pano", 2208 },
    { "2.39:1 Scope",      "6000x2512  Anamorphic wide", 2512 },
    { "2.35:1 Cinema",     "6000x2560  Classic scope",   2560 },
    { "2.00:1 Univisium",  "6000x3008  Modern cinema",   3008 },
    { "1.85:1 Flat",       "6000x3248  Theatrical flat", 3248 },
    { "3:1   Pano (6x17)", "6000x2000  Ultra wide pano", 2000 },
};

static void fsgui_draw_aspect(void)
{
    int present = xpan_api_present();
    int active = present ? xpan_api_mode() : -1;
    int lv_m = present ? xpan_api_lv_mode() : 0;
    int sel = fsg_aspect_sel;
    if (sel < 0 || sel >= FSG_LV_ASPECT_N) sel = 0;

    fsg_fill(0, 0, FSG_W, FSG_H, FSG_BG);

    /* Header bar matching Film Shelf chrome */
    fsg_fill(0, 0, FSG_W, 43, FSG_BG_DEEP);
    fsg_fill(0, 43, FSG_W, 1, FSG_RED);
    static const struct { int x0, x1; const char *lbl; int on; } tabs[4] = {
        {  14, 116, "FILM",   0 },
        { 122, 236, "ASPECT", 1 },
        { 242, 330, "WB",     0 },
        { 336, 438, "TOOLS",  0 },
    };
    for (int t = 0; t < 4; t++)
    {
        int bg = tabs[t].on ? FSG_RED : FSG_PANEL;
        int fg = tabs[t].on ? FSG_WHITE : FSG_GREY;
        fsg_fill(tabs[t].x0, 7, tabs[t].x1 - tabs[t].x0, 29, bg);
        fsg_text(tabs[t].x0 + 18, 12, FSG_T_SMALL, fg, bg, "%s", tabs[t].lbl);
    }
    fsg_fill(612, 7, 94, 29, FSG_PANEL_HI);
    fsg_text(632, 12, FSG_T_SMALL, FSG_WHITE, FSG_PANEL_HI, "CLOSE");

    /* Left list: 7 native aspect presets */
    for (int i = 0; i < FSG_LV_ASPECT_N; i++)
    {
        int y = 58 + i * 52;
        int is_sel = (i == sel);
        int is_act = (present && i == active);
        int bg = is_sel ? FSG_PANEL_HI : FSG_PANEL;
        int bd = is_sel ? FSG_AMBER : FSG_LINE_DIM;

        fsg_fill(20, y, 376, 46, bd);
        fsg_fill(22, y + 2, 372, 42, bg);
        if (is_sel)
            fsg_fill(22, y + 2, 4, 42, FSG_RED);
        else if (is_act)
            fsg_fill(22, y + 2, 4, 42, FSG_GREEN);

        fsg_text(34, y + 6, FSG_T_MED, is_sel ? FSG_WHITE : FSG_GREY, bg,
                 "%s", fsg_xpan_items[i].label);
        fsg_text(34, y + 26, FSG_T_SMALL, is_act ? FSG_GREEN : FSG_GREY_DIM, bg,
                 "%s", fsg_xpan_items[i].detail);
        if (is_act)
            fsg_text(336, y + 15, FSG_T_SMALL, FSG_GREEN, bg, "LIVE");
    }

    /* Right panel: proportional sensor crop visualizer */
    fsg_fill(416, 58, 284, 194, FSG_LINE_DIM);
    fsg_fill(418, 60, 280, 190, FSG_PANEL_DARK);
    {
        int fw = 228, fh = 152; /* 3:2 full-frame sensor box */
        int fx = 418 + (280 - fw) / 2;
        int fy = 60 + 10;
        int ch = (fh * fsg_xpan_items[sel].h) / 4000;
        int cy = fy + (fh - ch) / 2;
        int crop_col = (present && sel == active) ? FSG_GREEN_DARK : FSG_BG2;
        int edge_col = (present && sel == active) ? FSG_GREEN : FSG_AMBER;

        fsg_fill(fx, fy, fw, fh, FSG_LINE);
        fsg_fill(fx + 1, fy + 1, fw - 2, fh - 2, FSG_BG_DEEP);
        fsg_fill(fx + 1, cy, fw - 2, ch, crop_col);
        fsg_fill(fx + 1, cy, fw - 2, 2, edge_col);
        fsg_fill(fx + 1, cy + ch - 2, fw - 2, 2, edge_col);
        fsg_text(fx + 52, cy + ch / 2 - 7, FSG_T_MED, edge_col, crop_col,
                 "6000x%d", fsg_xpan_items[sel].h);
    }
    fsg_text(432, 226, FSG_T_SMALL, FSG_GREY, FSG_PANEL_DARK,
             "%s", fsg_xpan_items[sel].label);

    /* [LV NATIVE] button */
    {
        const char *lv_txt = (lv_m == 1) ? "LV NATIVE: MAIN ROWS"
                           : (lv_m == 2) ? "LV NATIVE: ALT ROWS"
                           :               "LV NATIVE: OFF";
        int bg = (lv_m > 0 && present) ? FSG_GREEN_DARK : FSG_PANEL;
        int bd = (lv_m > 0 && present) ? FSG_GREEN : FSG_LINE;
        int fg = (lv_m > 0 && present) ? FSG_GREEN : FSG_GREY;
        fsg_fill(416, 266, 284, 46, bd);
        fsg_fill(418, 268, 280, 42, bg);
        fsg_text(448, 281, FSG_T_MED, fg, bg, "%s", lv_txt);
    }

    /* [APPLY ASPECT] button */
    fsg_fill(416, 324, 284, 46, FSG_RED_HI);
    fsg_fill(418, 326, 280, 42, FSG_RED);
    fsg_text(476, 339, FSG_T_MED, FSG_WHITE, FSG_RED,
             (present && sel == active) ? "ACTIVE NOW" : "APPLY ASPECT");

    /* Status / Canon hint */
    fsg_text(418, 384, FSG_T_SMALL, FSG_GREY, FSG_BG,
             present ? "Set Canon Cropping = 16:9" : "xpan_mmu.mo not loaded");
    if (fsg_status[0])
        fsg_text(418, 404, FSG_T_SMALL, FSG_AMBER, FSG_BG, "%s", fsg_status);
    else if (present && active >= 0)
        fsg_text(418, 404, FSG_T_SMALL, FSG_GREEN, FSG_BG,
                 "Now: %s", xpan_api_name(active));

    /* Footer */
    fsg_fill(0, 446, FSG_W, 34, FSG_BG_DEEP);
    fsg_fill(0, 446, FSG_W, 1, FSG_LINE_DIM);
    fsg_text(18, 456, FSG_T_SMALL, FSG_GREY, FSG_BG_DEEP,
             "UP/DN: Pick   SET/Tap: Apply   PLAY: LV   INFO: Screen   MENU: Close");
}

/* ---------- screen 3: TOOLS ---------- */
/* Live framing overlay state, from the ML core (cropmarks.c).
 * ML modules cannot link to another module's symbols, so the audio module's
 * state is not shown here - it has its own menu under "Audio". */
extern int cropmark_active_index(void);

static const char *fsgui_cropmark_text(void)
{
    static char buf[48];
    int idx = cropmark_active_index();

    if (idx < 0) return "OFF";
    snprintf(buf, sizeof(buf), "index %d (%s)", idx,
             idx == 0 ? "solid bars" : idx == 1 ? "thin framelines" : "custom");
    return buf;
}

static void fsgui_draw_tools(void)
{
    bmp_fill(COLOR_BLACK, 0, 0, 720, 480);

    bmp_fill(COLOR_RED, 0, 0, 720, 34);
    bmp_printf(FONT_LARGE, 16, 6, "FILM SIM / TOOLS");

    for (int i = 0; i < FSGUI_TOOL_N; i++)
    {
        int y = 60 + i * 46;
        int sel = (i == fsg_tool_sel);

        bmp_fill(sel ? COLOR_WHITE : 0x35353Cu, 20, y, 680, 40);
        bmp_printf(FONT_MED, 32, y + 10, "%s%s", sel ? "> " : "  ",
                   fsg_tool_labels[i]);
    }

    bmp_printf(FONT_SMALL, 20, 222, "films on card : %d", fsg_shelf.count);
    bmp_printf(FONT_SMALL, 20, 242, "active film   : %s",
               fsg_active_idx >= 0 ? fsg_active_name : "(none applied yet)");
    bmp_printf(FONT_SMALL, 20, 262, "aspect target : %s",
               xpan_api_present() ? xpan_api_name(xpan_api_mode())
             : fsg_aspect_saved >= 0 ? fsg_aspects[fsg_aspect_saved].label
                                     : "(not saved)");
    bmp_printf(FONT_SMALL, 20, 282, "User Def 1 buf: %d bytes",
               (unsigned)fsg_flavor1_len);
    bmp_printf(FONT_SMALL, 20, 302, "WB live       : BA=%d GM=%d",
               fsg_wb.ba, fsg_wb.gm);
    bmp_printf(FONT_SMALL, 20, 322, "SET count     : %d", fsg_set_count);
    bmp_printf(FONT_SMALL, 20, 342, "XPan cropmark : %s",
               fsgui_cropmark_text());

    if (fsg_status[0])
    {
        bmp_printf(FONT_SMALL, 20, 452, "%s", fsg_status);
    }
    else
    {
        bmp_printf(FONT_SMALL, 20, 452,
                   "UP/DOWN choose   SET run   Q screen   MENU exit");
    }
}

static void fsgui_draw_task(void *unused)
{
    (void)unused;
    memset(&fsg_shelf, 0, sizeof(fsg_shelf));
    memset(&fsg_spring, 0, sizeof(fsg_spring));

    fsg_shelf.title = "FILM SHELF";
    fsg_shelf.grain = 0;
    fsg_shelf.strength = 100;
    fsg_shelf.hint_l = "Swipe/Tap: Film   Q: Screen";
    fsg_shelf.hint_r = "SET/Tap: Apply   MENU: Close";

    fsgui_scan_films();

    /* One-shot bake trigger, run from this task rather than a clock callback:
     * CBR_SECONDS_CLOCK does not tick in the QEMU model, and file writes belong
     * in a task either way. ML/SETTINGS/FSGUI_BAKE.RUN is consumed. */
    {
        uint32_t bsz = 0;
        if (FIO_GetFileSize("ML/SETTINGS/FSGUI_BAKE.RUN", &bsz) == 0)
        {
            char msg[64];
            int brc;
            msg[0] = 0;
            brc = fsgui_bake_wheel(msg, sizeof msg);
            fsgui_log_line("bake rc=%d %s", brc, msg);
            FIO_RemoveFile("ML/SETTINGS/FSGUI_BAKE.RUN");
        }
    }

    /* Restore the currently active film whenever Film Shelf opens (memset above
     * cleared fsg_shelf.sel to 0). */
    fsgui_ensure_films();
    if (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
    {
        fsg_shelf.sel = fsg_active_idx;
    }
    fsg_sel_req = -1;
    fsgui_update_stock_meta();
    fsgui_sync_wb_from_camera();
    fsg_aspect_sel = xpan_api_present() ? xpan_api_mode() : 0;
    if (fsg_aspect_sel < 0 || fsg_aspect_sel >= FSG_LV_ASPECT_N)
        fsg_aspect_sel = 0;
    fsg_spring.x = fsg_shelf.sel * 65536;

    /* Optional canister artwork pack */
    fsg_can_load(FSGUI_CAN_PATH);
    fsg_shelf_load(FSG_SHELF_PATH);

    /* Wait for ML menu to finish closing before capturing inputs and switching
     * Canon GUI mode, so menu_close() cannot leave fsgui_draw_task parked with
     * ml_ui_capture_inputs == 1 swallowing all buttons. */
    for (int w = 0; w < 40 && gui_menu_shown() && fsg_run; w++)
        msleep(20);
    if (gui_menu_shown() && fsg_run)
    {
        gui_stop_menu();
        for (int w = 0; w < 20 && gui_menu_shown() && fsg_run; w++)
            msleep(20);
    }
    int fsg_exited_via_close = 0;
    int gui_mode_lost = 0;
    if (!fsg_run || gui_menu_shown())
    {
        fsg_run = 0;
        ml_ui_capture_inputs = 0;
        goto fsg_cleanup;
    }
    ml_ui_capture_inputs = 1;

    /* Put Canon into the EXACT same piggyback GUI mode as ML Menu
     * (menu.c:5642: GUIMODE_ML_MENU = 0xC053 in LV, 0x2003 otherwise) so
     * Canon's LiveView IDLE shortcuts (AF mode on UP, custom C.Fn on LEFT)
     * are suspended and all 4 D-pad arrows + half-shutter work identically to
     * ML Menu. Wait 120 ms so close_canon_menu() from gui_stop_menu() finishes
     * first. */
    msleep(120);
    int gui_mode = lv ? FSGUI_CANON_GUIMODE_LV : FSGUI_CANON_GUIMODE_MENU;
    int gui_mode_check = get_ms_clock();
    SetGUIRequestMode(gui_mode);
    fsg_odd_key_n = 0;
    fsg_odd_key_last = -1;

    while (fsg_run)
    {
        msleep(30);

        /* Half-shutter backup check in addition to fsgui_keypress_raw(0x9F) */
        if (get_halfshutter_pressed())
        {
            fsg_run = 0;
            fsgui_touch_mark_close();
            break;
        }

        /* Canon can leave this mode by itself after about a second (the ML menu had
         * the same problem, see menu_ensure_canon_dialog). LEFT and UP then get their
         * Canon jobs back, so ask again, but only a few times. */
        if (get_ms_clock() - gui_mode_check > 1000)
        {
            gui_mode_check = get_ms_clock();
            if (get_gui_mode() != gui_mode && gui_mode_lost < 5 && !gui_menu_shown())
            {
                gui_mode_lost++;
                SetGUIRequestMode(gui_mode);
            }
        }

        /* Pause drawing while ML menu is on top */
        if (gui_menu_shown())
        {
            continue;
        }

        if (fsg_sel_req >= 0 && fsg_sel_req < fsg_shelf.count)
        {
            int half = fsg_shelf.count * 32768;
            fsg_shelf.sel = fsg_sel_req;
            fsg_sel_req = -1;
            if (fsg_screen == 0) fsg_status[0] = '\0';   /* it was about the last film */
            fsgui_update_stock_meta();

            /* The strip is a ring: go from the last film to the first over the
             * edge, not back through all the others. */
            if (fsg_shelf.count >= FSG_RING_MIN)
            {
                int d = fsg_shelf.sel * 65536 - fsg_spring.x;
                if (d > half)       fsg_spring.x += 2 * half;
                else if (d < -half) fsg_spring.x -= 2 * half;
            }
        }

        fsg_chrome_init();
        fsg_shelf.tick += 30;
        fs_spring_step(&fsg_spring, fsg_shelf.sel * 65536, 30);
        fsg_shelf.scroll = fsg_spring.x >> 8;

        switch (fsg_screen)
        {
        case 1:
            fsgui_draw_aspect();
            break;
        case 2:
            fsg_draw_wb(&fsg_wb);
            break;
        case 3:
            fsgui_draw_tools();
            break;
        case 4:
        {
            uint32_t sig;
            fsgui_creator_ensure();
            sig = fsgui_creator_sig();
            if (!fsg_cr_sig_valid || sig != fsg_cr_sig_last || ++fsg_cr_refresh >= 15)
            {
                fsg_cr_refresh = 0;
                fsg_cr_sig_valid = 1;
                fsg_cr_sig_last = sig;
                switch (fsg_cr.screen)
                {
                case 1:  fsg_draw_tone(&fsg_cr); break;
                case 2:  fsg_draw_fx(&fsg_cr); break;
                case 3:  fsgui_creator_scan_slots(); fsg_draw_slots(&fsg_cr); break;
                default: fsg_draw_creator(&fsg_cr); break;
                }
            }
            if (fsg_cr_save_req)
            {
                fsg_cr_save_req = 0;
                fsgui_creator_save();
            }
            if (fsg_cr.slot_request)
            {
                fsg_cr.slot_request = 0;
                fsgui_creator_load_slot();
            }
            break;
        }
        default:
            fsg_pal(fsg_shelf.stock.palette, FSG_NSLOT);
            /* Grain and halation are set in the ML menu ("Grain + Halation");
             * the shelf only displays the live values. */
            fsg_shelf.grain = fsg_cr.grain;
            fsg_shelf.halation = fsg_cr.halation;
            fsg_shelf.active = fsg_active_idx;
            if (fsg_active_name[0])
            {
                static char badge_buf[48];
                snprintf(badge_buf, sizeof(badge_buf), "ACTIVE: %s", fsg_active_name);
                badge_buf[36] = '\0';
                fsg_shelf.badge = badge_buf;
            }
            fsg_shelf.hint_l = fsg_status[0] ? fsg_status
                             : "INFO: Screen  L/R: Film  UP/DOWN: Group";
            fsg_shelf.hint_r = "SET: Apply  MENU: Close";
            fsg_draw_shelf(&fsg_shelf);
            break;
        }

        /* Explicit SET press: worker reads .BIN from SD and updates PropMgr */
        if (fsg_apply_req)
        {
            int idx = fsg_shelf.sel;
            fsg_apply_req = 0;
            fsg_apply_busy = 1;
            fsg_last_rc = fsgui_apply_film(idx);
            fsg_apply_busy = 0;
            {
                int ba = fsg_recs[idx].valid ? fsg_recs[idx].wb_ba : 0;
                int gm = fsg_recs[idx].valid ? fsg_recs[idx].wb_gm : 0;

                if (fsg_last_rc != 0)
                {
                    snprintf(fsg_status, sizeof(fsg_status), "Not applied: %s",
                             fsgui_apply_error(fsg_last_rc));
                }
                else if (ba || gm)
                {
                    snprintf(fsg_status, sizeof(fsg_status),
                             "APPLIED: %s (WB %s%d/%s%d) rc=%d",
                             fsg_names[idx], fsg_sgn(ba), ba,
                             fsg_sgn(gm), gm, fsg_last_rc);
                }
                else
                {
                    snprintf(fsg_status, sizeof(fsg_status),
                             "SET x%d [%s] rc=%d len=%d",
                             fsg_set_count, fsg_names[idx], fsg_last_rc,
                             (unsigned)fsg_last_len);
                }

                /* Persist the choice + record it, then return to LiveView. */
                if (fsg_last_rc == 0 && fsg_screen == 0)
                {
                    fsgui_log_line("ACTIVE: %s (%s, %d B, rc=%d)\n",
                                   fsg_active_name,
                                   fsg_paths[idx], (int)fsg_last_len,
                                   fsg_last_rc);
                    fsgui_cfg_save();
                    fsg_close_req = 1;
                }
                else if (fsg_last_rc != 0)
                {
                    fsgui_log_line("FAILED: %s (%s, rc=%d)\n",
                                   fsg_names[idx], fsg_paths[idx], fsg_last_rc);
                }
            }
        }

        if (fsg_wb_req)
        {
            fsg_wb_req = 0;
            fsgui_apply_wb();
            fsgui_cfg_save();
            if (fsg_wb.wb_mode == FSG_WB_MODE_KELVIN)
            {
                snprintf(fsg_status, sizeof(fsg_status),
                         "WB: %dK (R%s%d B%s%d)",
                         fsg_wb.kelvin,
                         fsg_sgn(fsg_wb.r), fsg_wb.r, fsg_sgn(fsg_wb.b), fsg_wb.b);
            }
            else
            {
                snprintf(fsg_status, sizeof(fsg_status),
                         "WB: %s (R%s%d B%s%d)",
                         fsg_wb_mode_name(fsg_wb.wb_mode),
                         fsg_sgn(fsg_wb.r), fsg_wb.r, fsg_sgn(fsg_wb.b), fsg_wb.b);
            }
        }

        if (fsg_wb_save_req)
        {
            int target = (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
                         ? fsg_active_idx : fsg_shelf.sel;
            int rc;
            fsg_wb_save_req = 0;
            rc = fsgui_save_wb_rec(target);
            if (rc == 0 && target >= 0 && target < fsg_shelf.count)
                snprintf(fsg_status, sizeof(fsg_status),
                         "SAVED WB -> %s.REC (rc=%d)", fsg_names[target], rc);
            else
                snprintf(fsg_status, sizeof(fsg_status),
                         "SAVE WB FAILED (rc=%d)", rc);
        }

        if (fsg_aspect_req)
        {
            int sel = fsg_aspect_req - 1;
            fsg_aspect_req = 0;
            if (!RECORDING && sel >= 0 && sel < FSG_LV_ASPECT_N)
            {
                if (xpan_api_present())
                {
                    int rc = xpan_api_set(sel, 1);
                    if (rc == 0)
                        snprintf(fsg_status, sizeof(fsg_status),
                                 "APPLIED: %s", xpan_api_name(sel));
                    else
                        snprintf(fsg_status, sizeof(fsg_status),
                                 "ASPECT FAILED (rc=0x%x)", (unsigned)rc);
                }
                else
                {
                    snprintf(fsg_status, sizeof(fsg_status),
                             "Load xpan_mmu.mo to apply Native Aspect");
                }
            }
        }

        if (fsg_xpan_lv_req)
        {
            fsg_xpan_lv_req = 0;
            if (!RECORDING && xpan_api_present())
            {
                int next = (xpan_api_lv_mode() + 1) % 3;
                xpan_api_set_lv_mode(next);
                snprintf(fsg_status, sizeof(fsg_status),
                         "LV NATIVE: %s",
                         next == 1 ? "MAIN ROWS" : next == 2 ? "ALT ROWS" : "OFF");
            }
        }

        if (fsg_lens_req)
        {
            const char *nm = "";
            fsg_lens_req = 0;
            fsgui_inject_test_lens(&nm);
            snprintf(fsg_status, sizeof(fsg_status),
                     "LENS: '%s' id=%04x %d-%dmm exist=%d",
                     nm, lens_info.lens_id,
                     lens_info.lens_focal_min, lens_info.lens_focal_max,
                     lens_info.lens_exists);
        }

        if (fsg_dump_req)
        {
            fsg_dump_req = 0;
            int drc = fsgui_dump_flavor1();
            snprintf(fsg_status, sizeof(fsg_status),
                     "DUMP UserDef1 rc=%d len=%d",
                     drc, (unsigned)fsg_flavor1_len);
        }

        if (fsg_tool_req)
        {
            int tool = fsg_tool_req - 1;
            fsg_tool_req = 0;
            switch (tool)
            {
            case 0:
            {
                int drc = fsgui_dump_flavor1();
                snprintf(fsg_status, sizeof(fsg_status),
                         "DUMP UserDef1 rc=%d len=%d",
                         drc, (unsigned)fsg_flavor1_len);
                break;
            }
            case 1:
                fsgui_scan_films();
                fsgui_update_stock_meta();
                snprintf(fsg_status, sizeof(fsg_status),
                         "RELOAD: %d film(s) found", fsg_shelf.count);
                break;
            case 2:
            {
                int z = 0;
                prop_request_change_unfiltered(0x80000011u, &z, 4);
                prop_request_change_unfiltered(0x80000010u, &z, 4);
                fsg_wb.b = 0;
                fsg_wb.r = 0;
                fsg_wb.ba = 0;
                fsg_wb.gm = 0;
                fsg_wb.moved = 1;
                snprintf(fsg_status, sizeof(fsg_status), "WB RESET -> 0/0");
                break;
            }
            default:
                break;
            }
        }

        /* SET was applied: drop the overlay and hand LiveView straight back,
         * then force Canon's ISP to re-read User Def 1 from PropMgr. Without
         * this the shelf just closed and LiveView kept the previous look
         * until the user toggled Picture Style by hand. */
        if (fsg_close_req)
        {
            fsg_close_req = 0;
            fsg_run = 0;
            fsg_exited_via_close = 1;
            fsgui_touch_mark_close();
            gui_stop_menu();
            clrscr();
            SetGUIRequestMode(0);
            ml_ui_capture_inputs = 0;   /* hand controls back before ISP toggle */
            msleep(120);
            {
                int s_std = 0x81;              /* PROP_PICSTYLE_STANDARD */
                int s_ud1 = FSGUI_FILM_STYLE;  /* USER1_ID */
                prop_request_change_unfiltered(FSGUI_STYLE_PROP, &s_std, 4);
                msleep(150);
                prop_request_change_unfiltered(FSGUI_STYLE_PROP, &s_ud1, 4);
            }
            NotifyBox(1500, "Film: %s", fsg_active_name[0] ? fsg_active_name : "(none)");
            break;
        }

        if (fsg_odd_key_last >= 0)
        {
            bmp_printf(FONT_SMALL, 390, 452, "key %02X", fsg_odd_key_last);
        }
        if (fsg_status[0] && fsg_screen != 0)
        {
            bmp_printf(FONT_SMALL, 20, 452, "%s", fsg_status);
        }
    }

fsg_cleanup:
    if (!fsg_exited_via_close)
    {
        clrscr();
        SetGUIRequestMode(0);       /* exit GUIMODE_ML_MENU back to LiveView IDLE */
    }
    ml_ui_capture_inputs = 0;   /* hand the camera back to Canon */
    fsg_can_unload();
    fsg_shelf_unload();
    fsg_pal_reset();
    fsg_chrome_reset();
    fsgui_touch_mark_close();

    /* Save captured raw keycodes to ML/LOGS/FSGUI_KEYS.LOG for diagnosis. */
    if (fsg_key_log_n > 0 || fsg_odd_key_n > 0)
    {
        char kb[256];
        int pos = snprintf(kb, sizeof(kb), "n=%d sel=%d cnt=%d keys:",
                           fsg_key_log_n, fsg_shelf.sel, fsg_shelf.count);
        int i;
        for (i = 0; i < fsg_key_log_n && pos < (int)sizeof(kb) - 8; i++)
        {
            pos += snprintf(kb + pos, sizeof(kb) - (size_t)pos, " %02X",
                            fsg_key_log[i] & 0xFF);
        }
        pos += snprintf(kb + pos, sizeof(kb) - (size_t)pos, " | mode lost %d, other:",
                        gui_mode_lost);
        for (i = 0; i < fsg_odd_key_n && pos < (int)sizeof(kb) - 8; i++)
            pos += snprintf(kb + pos, sizeof(kb) - (size_t)pos, " %02X", fsg_odd_key[i]);
        if (pos < (int)sizeof(kb) - 2)
        {
            kb[pos++] = '\n';
            kb[pos] = '\0';
        }
        FILE *kf = FIO_CreateFile("ML/LOGS/FSGUI_KEYS.LOG");
        if (kf)
        {
            FIO_WriteFile(kf, kb, pos);
            FIO_CloseFile(kf);
        }
        fsg_key_log_n = 0;
    }
    fsg_task_alive = 0;
}

/* ---- LiveView propvalues include (CBR_VSYNC HUD removed for R5 safety) ---- */
#include <propvalues.h>

void fsgui_open(int screen)
{
    int menu_was_open;
    if (fsg_lv_open)
        fsgui_lv_close();
    fsg_screen = screen;
    if (fsg_run)
    {
        return;
    }
    if (fsg_task_alive)
    {
        /* The last overlay is still freeing its artwork; a second task would
         * share those buffers. */
        NotifyBox(1500, "Film: still closing, try again");
        return;
    }
    fsgui_touch_reset();
    /* Close the ML menu first so ML's menu_redraw_task does not draw over
     * fsgui_draw_task or swallow keys while Film Shelf is open. If the ML menu
     * was open, defer ml_ui_capture_inputs until fsgui_draw_task confirms it
     * has closed. */
    menu_was_open = gui_menu_shown();
    gui_stop_menu();
    if (!menu_was_open)
        ml_ui_capture_inputs = 1;   /* Canon must not act on dials/arrows now */
    fsg_task_alive = 1;
    fsg_run = 1;
    if (fsg_draw_stack) { free(fsg_draw_stack); fsg_draw_stack = NULL; }
    if (!task_create_own_stack("fsgui_draw", 0x1e, 0x2000, fsgui_draw_task, 0, &fsg_draw_stack))
    {
        fsg_run = 0;
        fsg_task_alive = 0;
        ml_ui_capture_inputs = 0;
        NotifyBox(2500, "Film: task_create failed");
    }
}

void fsgui_sel_shelf(void *p, int s)   { (void)p; (void)s; fsgui_open(0); }
void fsgui_sel_lvbar(void *p, int s)   { (void)p; (void)s; gui_stop_menu(); fsgui_lv_open_after_menu(0); }
static void fsgui_sel_off(void *p, int s)
{
    int rc;
    (void)p; (void)s;
    rc = fsg_apply_busy ? -20 : fsgui_film_off();
    if (rc == 0) fsgui_cfg_save();
    NotifyBox(2000, rc ? "Not done: %s" : "No film", fsgui_apply_error(rc));
}
void fsgui_sel_creator(void *p, int s) { (void)p; (void)s; fsgui_open(1); }
void fsgui_sel_wb(void *p, int s)      { (void)p; (void)s; fsgui_open(2); }
void fsgui_sel_tools(void *p, int s)   { (void)p; (void)s; fsgui_open(3); }

/* Cycle to the next film, apply it immediately and return to LiveView. */
static void fsgui_sel_next(void *p, int s)
{
    (void)p; (void)s;
    if (fsg_shelf.count <= 0)
    {
        NotifyBox(1500, "No films in ML/FILM/");
        return;
    }
    fsg_shelf.sel = (fsg_shelf.sel + 1) % fsg_shelf.count;
    fsg_sel_req = fsg_shelf.sel;
    if (!fsg_apply_busy)
    {
        fsg_set_count++;
        fsg_apply_req = 1;
    }
    if (!fsg_run)
    {
        fsgui_open(0);
    }
}

static void fsgui_sel_reload(void *p, int s)
{
    (void)p; (void)s;
    fsgui_scan_films();
    fsgui_update_stock_meta();
    NotifyBox(1500, "Reloaded: %d film(s)", fsg_shelf.count);
}

static void fsgui_sel_dump2(void *p, int s)
{
    int drc;
    int dlen;
    (void)p; (void)s;
    drc = fsgui_dump_flavor1();
    dlen = (fsg_flavor1_len > 0) ? (int)fsg_flavor1_len : (int)r8_flavor1_len;
    NotifyBox(2000, "Backup UserDef1: rc=%d (%d B)", drc, dlen);
}

static void fsgui_sel_apply(void *p, int s)
{
    (void)p; (void)s;
    if (!fsg_run)
    {
        fsgui_open(0);
    }
    if (!fsg_apply_busy)
    {
        fsg_set_count++;
        fsg_apply_req = 1;
    }
}

static void fsgui_sel_lens(void *p, int s)
{
    (void)p; (void)s;
    if (!fsg_run)
    {
        fsgui_open(0);
    }
    fsg_lens_req = 1;
}

static void fsgui_sel_dump(void *p, int s)
{
    (void)p; (void)s;
    if (!fsg_run)
    {
        int drc = fsgui_dump_flavor1();
        int dlen = (fsg_flavor1_len > 0) ? (int)fsg_flavor1_len : (int)r8_flavor1_len;
        NotifyBox(2000, "Dump UserDef1: rc=%d (%d B)", drc, dlen);
        return;
    }
    fsg_dump_req = 1;
}

static void fsg_group_jump(int dir)
{
    int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
    fsg_sel_req = fsg_group_step(fsg_group, fsg_shelf.count, cur, dir);
}

static unsigned int fsgui_keypress(unsigned int key)
{
    if (!fsg_run || gui_menu_shown())
    {
        return FSGUI_KEY_PASS;
    }

    fsg_last_key = (int)key;

    /* Colour Creator: the arrows/dial are handled in fsgui_keypress_raw(), which
     * runs first and would otherwise swallow them. Only SET/MENU/INFO/PLAY arrive
     * here. */
    if (fsg_screen == 4)
    {
        fsgui_creator_ensure();
        if (key == MODULE_KEY_PRESS_SET)
        {
            fs_creator_step(&fsg_cr, 5);          /* A_SET */
            return FSGUI_KEY_EATEN;
        }
        if (key == MODULE_KEY_MENU)
        {
            fsg_run = 0;
            fsgui_touch_mark_close();
            return FSGUI_KEY_EATEN;
        }
        if (key == MODULE_KEY_PLAY)
        {
            /* the slot screen saves into the slot under the bar */
            if (fsg_cr.screen == 3) fsgui_creator_set_slot(fsg_cr.slot_pick);
            fsg_cr_save_req = 1;                  /* the draw loop does the file I/O */
            return FSGUI_KEY_EATEN;
        }
        if (key == MODULE_KEY_Q || key == MODULE_KEY_INFO)
        {
            /* R8 has no BGMT_Q, so INFO is "next panel": wheel / tone / fx / slots */
            fs_creator_step(&fsg_cr, 6);          /* A_Q */
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;
    }

    switch (key)
    {
    case MODULE_KEY_PRESS_RIGHT:
    case MODULE_KEY_PRESS_DOWN_RIGHT:
    case MODULE_KEY_WHEEL_RIGHT:
    case MODULE_KEY_WHEEL_DOWN:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + 1) % fsg_shelf.count;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 1)
        {
            fsg_aspect_sel = (fsg_aspect_sel + 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_LEFT:
    case MODULE_KEY_PRESS_UP_LEFT:
    case MODULE_KEY_PRESS_DOWN_LEFT:
    case MODULE_KEY_WHEEL_LEFT:
    case MODULE_KEY_WHEEL_UP:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + fsg_shelf.count - 1) % fsg_shelf.count;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 1)
        {
            fsg_aspect_sel =
                (fsg_aspect_sel + FSG_LV_ASPECT_N - 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_UP:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            fsg_group_jump(-1);
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 1)
        {
            fsg_aspect_sel =
                (fsg_aspect_sel + FSG_LV_ASPECT_N - 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.b < 9) fsg_wb.b++;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 3)
        {
            fsg_tool_sel = (fsg_tool_sel + FSGUI_TOOL_N - 1) % FSGUI_TOOL_N;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_DOWN:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            fsg_group_jump(1);
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 1)
        {
            fsg_aspect_sel = (fsg_aspect_sel + 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.b > -9) fsg_wb.b--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 3)
        {
            fsg_tool_sel = (fsg_tool_sel + 1) % FSGUI_TOOL_N;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_Q:
    case MODULE_KEY_INFO:
        /* screen 4 is only reachable from the menu, so INFO keeps cycling the
         * original four screens */
        fsg_screen = (fsg_screen + 1) % 4;
        return FSGUI_KEY_EATEN;

    case MODULE_KEY_MENU:
        fsg_run = 0;
        fsgui_touch_mark_close();
        return FSGUI_KEY_EATEN;

    case MODULE_KEY_PLAY:
        if (fsg_screen == 1)
        {
            fsg_xpan_lv_req = 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            fsg_wb_save_req = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_SET:
        /* Shelf: load the selected .BIN. WB: push the shift pair. Nothing
         * else in this module ever writes to the camera. */
        if (fsg_screen == 0 && !fsg_apply_busy)
        {
            fsg_set_count++;
            fsg_apply_req = 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            fsg_wb_req = 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 1)
        {
            /* Defer aspect.cfg write out of CBR_KEYPRESS into fsgui_draw_task. */
            fsg_aspect_req = fsg_aspect_sel + 1;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 3)
        {
            fsg_tool_req = fsg_tool_sel + 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    default:
        return FSGUI_KEY_PASS;
    }
}

static void fsg_shortcut_codes(int *press_out, int *unpress_out)
{
    switch (fsg_shortcut_btn)
    {
    case 1: *press_out = 0x2D; *unpress_out = 0x2E; return; /* REC (Photo LV) */
    case 2: *press_out = 0x48; *unpress_out = 0x49; return; /* * AE-Lock */
    case 3: *press_out = 0x4A; *unpress_out = 0x4B; return; /* AF Point [ ] */
    case 4: *press_out = 0x14; *unpress_out = 0x15; return; /* TRASH (hold=ML) */
    default: *press_out = -1;  *unpress_out = -1;   return; /* OFF */
    }
}

int fsgui_shortcut_is_press(int param)
{
    int pr = -1, un = -1;
    fsg_shortcut_codes(&pr, &un);
    return (pr >= 0 && param == pr);
}

int fsgui_shortcut_is_unpress(int param)
{
    int pr = -1, un = -1;
    fsg_shortcut_codes(&pr, &un);
    return (un >= 0 && param == un);
}

static int fsg_shortcut_ready(void)
{
    if (fsg_shortcut_btn <= 0) return 0;
    if (fsg_run || fsg_task_alive || gui_menu_shown() || RECORDING) return 0;
    if (!lv || is_movie_mode() || gui_state != GUISTATE_IDLE) return 0;
    return 1;
}

static void fsg_quick_cycle_task(void *unused)
{
    (void)unused;
    fsgui_ensure_films();
    if (fsg_real_files <= 0)
    {
        NotifyBox(1500, "No films in ML/FILM/");
        fsg_quick_pending = 0;
        fsg_quick_busy = 0;
        return;
    }

    while (fsg_quick_pending > 0 && !RECORDING && !fsg_run)
    {
        int step = fsg_quick_pending;
        int cur;
        int idx;
        int rc;
        fsg_quick_pending = 0;
        cur = (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
              ? fsg_active_idx : -1;
        idx = (cur + step) % fsg_shelf.count;
        fsg_shelf.sel = idx;
        rc = fsgui_apply_film(idx);
        if (rc == 0)
        {
            fsgui_log_line("ACTIVE: %s (%s, %d B, rc=0)\n",
                           fsg_active_name, fsg_paths[idx], (int)fsg_last_len);
            fsgui_cfg_save();
            NotifyBox(1500, "Film (%d/%d): %s", idx + 1, fsg_shelf.count, fsg_active_name);
        }
        else
        {
            fsgui_log_line("FAILED: %s (%s, rc=%d)\n",
                           fsg_names[idx], fsg_paths[idx], rc);
            NotifyBox(2500, "Film load failed: %s\n%s",
                      fsg_names[idx], fsgui_apply_error(rc));
        }
    }
    fsg_quick_busy = 0;
}

static void fsg_trash_hold_task(void *unused)
{
    int elapsed = 0;
    (void)unused;
    while (fsg_trash_down && elapsed < 450)
    {
        msleep(25);
        elapsed += 25;
    }
    if (fsg_trash_down)
    {
        /* Held >= 450 ms: open ML Menu as usual. */
        fsg_shortcut_eat_up = 1;
        fsg_trash_down = 0;
        gui_open_menu();
    }
    else if (!gui_menu_shown() && !RECORDING && lv && !is_movie_mode())
    {
        fsgui_open(0);
    }
    fsg_trash_task_active = 0;   /* last: from here on the next TRASH press frees this stack */
}

/* Raw keypress handler: catches R8 hardware keycodes directly (including
 * BGMT_PRESS_LEFT = 0x3E, dials, and unpress codes) before module_translate_key().
 * Also swallows unhandled user events (0x00..0x9E) while Film Shelf is open so
 * Canon's LiveViewApp cannot steal D-pad presses (same rule as gui.c:85 for ML Menu). */
static unsigned int fsgui_keypress_raw(unsigned int ctx)
{
    struct event *ev = (struct event *)ctx;
    int p;
    int sc_press = -1, sc_unpress = -1;
    if (!ev)
        return FSGUI_KEY_PASS;

    if (ev->param == 0xC5 && !gui_menu_shown())
        return (unsigned int)fsgui_touch_c5(ev);

    p = ev->param;
    /* Clear matching M-Fn unpress whether LV bar is still open or just closed. */
    if (p == 0x23 && fsg_mfn_eat_up)
    {
        fsg_mfn_eat_up = 0;
        return FSGUI_KEY_EATEN;
    }

    if (fsg_lv_open)
        return fsgui_lv_keypress_raw(ev);

    fsg_shortcut_codes(&sc_press, &sc_unpress);

    if (!fsg_run)
    {
        /* Let fsgui_lvbar eat trailing M-Fn / shortcut unpress after bar close */
        if (fsgui_lv_keypress_raw(ev) == FSGUI_KEY_EATEN)
            return FSGUI_KEY_EATEN;

        /* Canon R8 1.5.0 SwM_FnButton (0xE010C232): press = 0x22, unpress = 0x23. */
        if (p == 0x22 && !IS_FAKE(ev) && fsg_mfn_cycle > 0 &&
            !fsg_task_alive && !gui_menu_shown() && !RECORDING &&
            lv && !is_movie_mode() && gui_state == GUISTATE_IDLE)
        {
            fsg_mfn_eat_up = 1;
            if (fsg_mfn_cycle == 1)
            {
                fsgui_lv_open(0);
                return FSGUI_KEY_EATEN;
            }
            fsg_quick_pending++;
            if (!fsg_quick_busy)
            {
                fsg_quick_busy = 1;
                if (fsg_quick_stack) { free(fsg_quick_stack); fsg_quick_stack = NULL; }
                if (!task_create_own_stack("fsg_quick", 0x1e, 0x2000, fsg_quick_cycle_task, 0, &fsg_quick_stack))
                {
                    fsg_quick_busy = 0;
                    fsg_quick_pending = 0;
                    fsg_mfn_eat_up = 0;
                    return FSGUI_KEY_PASS;
                }
            }
            return FSGUI_KEY_EATEN;
        }
        if (sc_unpress >= 0 && p == sc_unpress)
        {
            if (fsg_trash_down || fsg_shortcut_eat_up)
            {
                fsg_trash_down = 0;
                fsg_shortcut_eat_up = 0;
                return FSGUI_KEY_EATEN;
            }
            return FSGUI_KEY_PASS;
        }
        if (sc_press >= 0 && p == sc_press && !IS_FAKE(ev) && fsg_shortcut_ready())
        {
            if (fsg_shortcut_btn == 4)
            {
                if (fsg_trash_task_active)
                    return FSGUI_KEY_EATEN;
                fsg_trash_down = 1;
                fsg_trash_task_active = 1;
                if (fsg_trash_stack) { free(fsg_trash_stack); fsg_trash_stack = NULL; }
                if (!task_create_own_stack("fsg_trash", 0x1e, 0x1000, fsg_trash_hold_task, 0, &fsg_trash_stack))
                {
                    fsg_trash_down = 0;
                    fsg_trash_task_active = 0;
                    return FSGUI_KEY_PASS;
                }
                return FSGUI_KEY_EATEN;
            }
            fsg_shortcut_eat_up = 1;
            fsgui_open(0);
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;
    }

    if (gui_menu_shown())
    {
        if (p == 0x9F || p == 0x14 || p == 0x0C)
        {
            fsg_run = 0;   /* half-shutter / TRASH / MENU always escape fsgui */
            fsgui_touch_mark_close();
        }
        return FSGUI_KEY_PASS;
    }

    /* Shortcut button or TRASH closes Film Shelf right back to Photo LV. */
    if ((sc_press >= 0 && p == sc_press) || p == 0x14)
    {
        fsg_run = 0;
        if (sc_press >= 0 && p == sc_press)
            fsg_shortcut_eat_up = 1;
        fsgui_touch_mark_close();
        return FSGUI_KEY_EATEN;
    }

    fsg_last_key = p;
    fsg_note_odd_key(p);

    /* Record ONLY user button/dial events (< 0x9F): Canon LiveView spams
     * >= 0x9F events (0xAA, 0xAB, 0xC7, 0xF9, 0xBB) continuously. */
    if (p >= 0 && p <= 0x9F)
    {
        if (fsg_key_log_n < 32)
            fsg_key_log[fsg_key_log_n++] = p;
        fsg_key_hist[0] = fsg_key_hist[1];
        fsg_key_hist[1] = fsg_key_hist[2];
        fsg_key_hist[2] = fsg_key_hist[3];
        fsg_key_hist[3] = p;
        fsg_last_raw_key = p;
    }

    /* Half-shutter dismisses the overlay and still reaches Canon, so AF and
     * metering start on the same press. */
    if (p == 0x9F) /* BGMT_PRESS_HALFSHUTTER */
    {
        fsg_run = 0;
        fsgui_touch_mark_close();
        return FSGUI_KEY_PASS;
    }

    /* Let SET (0x0A), MENU (0x0C), INFO (0x0E) pass to fsgui_keypress() */
    if (p == 0x0A || p == 0x0C || p == 0x0E)
        return FSGUI_KEY_PASS;

    if (fsg_screen == 0 && fsg_shelf.count > 0)
    {
        int cnt = fsg_shelf.count;
        int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;

        if (p == 0x40 || p == 0x42)   /* UP / DOWN: previous / next group */
        {
            fsg_group_jump(p == 0x42 ? 1 : -1);
            return FSGUI_KEY_EATEN;
        }
        /* LEFT / WHEEL_LEFT / WHEEL_UP */
        if (p == 0x3E || p == 0x79 || p == 0x7D || p == 0x7B ||
            p == 0x08 || p == 0x01 || p == 0x02 || p == 0x05)
        {
            cur--;
            if (cur < 0) cur = cnt - 1;
            fsg_sel_req = cur;
            return FSGUI_KEY_EATEN;
        }
        /* RIGHT / WHEEL_RIGHT / WHEEL_DOWN */
        if (p == 0x3C || p == 0x78 || p == 0x7C || p == 0x77 ||
            p == 0x09 || p == 0x00 || p == 0x03 || p == 0x04)
        {
            cur++;
            if (cur >= cnt) cur = 0;
            fsg_sel_req = cur;
            return FSGUI_KEY_EATEN;
        }
    }
    else if (fsg_screen == 4)
    {
        /* The Colour Creator has to be driven from HERE: the raw handler runs
         * before fsgui_keypress() and swallows every button below 0x9F.
         *
         * The first mapping sent UP/DOWN (0x40/0x42) and the thumb wheel
         * (0x01/0x00) to LEFT/RIGHT, so those keys only moved the wedge
         * selection and the value never changed -- exactly what the camera
         * showed. Left/right + top dial select the wedge; UP/DOWN and the thumb
         * wheel change the value, as the creator's own footer says. */
        int act = 0;
        if (p == 0x3E || p == 0x79 || p == 0x7D || p == 0x08)       act = 1; /* left  */
        else if (p == 0x3C || p == 0x78 || p == 0x7C || p == 0x09)  act = 2; /* right */
        else if (p == 0x40 || p == 0x01)                            act = 3; /* up    */
        else if (p == 0x42)                                         act = 4; /* down  */
        if (act)
        {
            fsgui_creator_ensure();
            fs_creator_step(&fsg_cr, act);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x12)              /* PLAY: save the wheel (see fsgui_keypress) */
            return FSGUI_KEY_PASS;
        /* everything else is swallowed below, as on the other screens */
    }
    else if (fsg_screen == 1)
    {
        if (p == 0x40 || p == 0x3E || p == 0x08 || p == 0x01)
        {
            fsg_aspect_sel = (fsg_aspect_sel + FSG_LV_ASPECT_N - 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x42 || p == 0x3C || p == 0x09 || p == 0x00)
        {
            fsg_aspect_sel = (fsg_aspect_sel + 1) % FSG_LV_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x12) /* PLAY: cycle LiveView Native */
        {
            fsg_xpan_lv_req = 1;
            return FSGUI_KEY_EATEN;
        }
    }
    else if (fsg_screen == 2)
    {
        if (p == 0x3E) /* D-pad LEFT: Red - */
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C) /* D-pad RIGHT: Red + */
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x40) /* D-pad UP: Blue + */
        {
            if (fsg_wb.b < 9) fsg_wb.b++;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x42) /* D-pad DOWN: Blue - */
        {
            if (fsg_wb.b > -9) fsg_wb.b--;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x08 || p == 0x09) /* Top dial: Kelvin -100 / +100 */
        {
            int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                    ? fsg_wb.kelvin : 5500;
            k += (p == 0x09) ? FSG_WB_K_STEP : -FSG_WB_K_STEP;
            if (k < FSG_WB_K_MIN) k = FSG_WB_K_MIN;
            if (k > FSG_WB_K_MAX) k = FSG_WB_K_MAX;
            fsg_wb.kelvin = k;
            fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x01 || p == 0x00) /* Thumb wheel: cycle WB mode */
        {
            int m = fsg_wb.wb_mode + ((p == 0x01) ? 1 : -1);
            if (m < 0) m = FSG_WB_MODE_COUNT - 1;
            if (m >= FSG_WB_MODE_COUNT) m = 0;
            fsg_wb.wb_mode = m;
            if (m == FSG_WB_MODE_KELVIN &&
                (fsg_wb.kelvin < FSG_WB_K_MIN || fsg_wb.kelvin > FSG_WB_K_MAX))
                fsg_wb.kelvin = 5500;
            fsg_wb.moved = 1;
            fsg_wb.applied = 0;
            fsg_wb.saved_rec = 0;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x12) /* PLAY: save WB to active film .REC (handled in fsgui_keypress) */
            return FSGUI_KEY_PASS;
    }
    else if (fsg_screen == 3)
    {
        if (p == 0x40 || p == 0x3E || p == 0x08 || p == 0x01)
        {
            fsg_tool_sel = (fsg_tool_sel + FSGUI_TOOL_N - 1) % FSGUI_TOOL_N;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x42 || p == 0x3C || p == 0x09 || p == 0x00)
        {
            fsg_tool_sel = (fsg_tool_sel + 1) % FSGUI_TOOL_N;
            return FSGUI_KEY_EATEN;
        }
    }

    /* Swallow all remaining user button/dial/release events (< 0x9F) while
     * fsgui is open (preserving half-shutter 0x9F, card door, power/lock). */
    if (p >= 0 && p < 0x9F)
    {
        return FSGUI_KEY_EATEN;
    }
    return FSGUI_KEY_PASS;
}



static struct menu_entry fsgui_look_menu[] =
{
    { .name = "Reload ML/FILM/ from SD",    .select = fsgui_sel_reload },
    { .name = "Backup User Def 1 -> SD",    .select = fsgui_sel_dump2  },
    { .name = "Save wheel recipe (.fs)",    .select = fsgui_sel_creator_save },
    { .name = "Load wheel recipe slot",     .select = fsgui_sel_creator_load },
    { .name = "Bake wheel -> BAKED.BIN",    .select = fsgui_sel_bake },
    { .name = "Advanced: aspect / WB / tools", .select = fsgui_sel_creator },
    MENU_EOL
};

static MENU_UPDATE_FUNC(fsgui_sel_update)
{
    MENU_SET_ICON(MNI_ACTION, 0);
    MENU_SET_VALUE("%d film(s)", fsg_shelf.count);
    MENU_SET_HELP("Open the film shelf: browse, apply, and grade in one place.");
}

/* Grain + halation live next to Film Sim, same menu level: they are part of the
 * look, not a debug switch. Values write the yuvhook bridge file. */
static struct menu_entry fsg_gh_menu[] =
{
    {
        .name   = "In-shutter grain + halation",
        .priv   = &fsg_photo_look_on,
        .min    = 0, .max = 1,
        .choices = (const char *[]) { "OFF", "ON" },
        .select = fsgui_sel_look_toggle,
        .help   = "ON grades the YUV plane of the photo as it is taken (grain + halation "
                  "from the film recipe). OFF removes the hook from Canon's JPEG path.",
    },
    {
        .name   = "Grain level",
        .priv   = &fsg_cr.grain,
        .min    = 0, .max = 100,
        .select = fsgui_sel_look_push,
        .help   = "0..100, same scale as GRAIN in the .fs recipe. Applied immediately.",
    },
    {
        .name   = "Halation level",
        .priv   = &fsg_cr.halation,
        .min    = 0, .max = 100,
        .select = fsgui_sel_look_push,
        .help   = "0..100. yuvhook gets 4x this value (120 = normal glow). Applied immediately.",
    },
    MENU_EOL,
};

static struct menu_entry fsgui_menu[] =
{
    {
        .name   = "LiveView Film Bar",
        .select = fsgui_sel_lvbar,
        .help   = "Canon-style translucent bar over LiveView (Film + WB + Aspect).",
    },
    {
        .name   = "LiveView [FILM] pill",
        .priv   = &fsg_lv_pill,
        .max    = 1,
        .choices = (const char *[]) { "OFF", "ON (Photo LV)" },
        .help   = "Show floating [FILM] touch pill on Photo LiveView.",
    },
    {
        .name   = "No Film",
        .select = fsgui_sel_off,
        .help   = "Back to the Picture Style and white balance from before the film.",
    },
    {
        .name   = "Film Sim",
        .select = fsgui_sel_shelf,
        .update = fsgui_sel_update,
        .help   = "Visual film shelf: pick a stock and apply it to the pipeline.",
    },
    {
        .name   = "WB & Kelvin",
        .select = fsgui_sel_wb,
        .help   = "Set WB Mode, Kelvin (2500-10000K), and Fuji R/B shift; PLAY saves to .REC.",
    },
    {
        .name   = "Film Shelf button",
        .priv   = &fsg_shortcut_btn,
        .min    = 0, .max = 4,
        .choices = (const char *[]) { "OFF", "REC (Photo LV)", "* AE-Lock", "AF Point [ ]", "TRASH (hold=ML)" },
        .help   = "One-tap full Film Shelf in Photo LV (press again to close). TRASH hold opens ML Menu.",
    },
    {
        .name   = "M-Fn button",
        .priv   = &fsg_mfn_cycle,
        .max    = 2,
        .choices = (const char *[]) { "OFF", "LiveView Film Bar", "Next film (instant)" },
        .help   = "M-Fn (0x22) in Photo LV: open translucent Film Bar or switch film directly.",
    },
    {
        .name   = "Colour Wheel",
        .select = fsgui_sel_creator_wheel,
        .help   = "12-wedge colour creator: rotate/saturate/lift each hue, then save it as a .fs look.",
    },
    {
        .name   = "Grain + Halation",
        .select = menu_open_submenu,
        .children = fsg_gh_menu,
        .help   = "Grain and halation baked into the photo while it is taken.",
    },
    {
        .name   = "Look",
        .select = menu_open_submenu,
        .children = fsgui_look_menu,
        .help   = "Badge, XPan guide, reload films, backup, advanced tools.",
    },
};


static unsigned int fsgui_init(void)
{
    /* ZERO directory scan, ZERO .REC reads, ZERO fio_malloc in MODULE_INIT!
     * Scanning 24 files in ML/FILM/ during module_load_all() raced
     * SensorDriverState INT-10h (CRASH31.LOG). Film scan + cfg load run in
     * fsgui_probe_cbr() once boot settles, and also on demand when opening the
     * Film Shelf. Only QEMU test flags (never present on real card) auto-open. */
    /* ZERO FIO in MODULE_INIT: even a file-size probe here runs while Canon is
     * initialising the sensor (INT-10h, Prima::SensorDriverState.c:2858). The
     * AUTO-flag check and the film scan live in fsgui_probe_cbr(), which also
     * handles FSGUI_AUTO_LENS / FSGUI_AUTO_WB. */
#ifdef FSGUI_QEMU_TEST
    /* Test-only one-shot bake, gated on a file the user creates on purpose.
     * This is the only context the QEMU model runs inside a module (it never
     * schedules module tasks), and it is how the whole chain - recipe -> engine
     * -> cube -> Canon blob -> SD - was proven there. A normal card has no such
     * file. ML forbids FIO in MODULE_INIT for good reason (see above), so this
     * is test scaffolding, not part of the feature. `FIO_RemoveFile` is not
     * implemented in the model (-1), hence the .DONE marker instead of deleting
     * the trigger: delete both files on the card when done testing. */
    {
        uint32_t bsz = 0, dsz = 0;
        if (FIO_GetFileSize("ML/SETTINGS/FSGUI_BAKE.RUN", &bsz) == 0 &&
            FIO_GetFileSize("ML/SETTINGS/FSGUI_BAKE.DONE", &dsz) != 0)
        {
            char msg[64];
            int brc;
            FILE *df;
            msg[0] = 0;
            brc = fsgui_bake_wheel(msg, sizeof msg);
            fsgui_log_line("bake(init) rc=%d %s", brc, msg);
            df = FIO_CreateFile("ML/SETTINGS/FSGUI_BAKE.DONE");
            if (df) FIO_CloseFile(df);
        }
    }
#endif

    menu_add("Film", fsgui_menu, COUNT(fsgui_menu));
    return 0;
}

static unsigned int fsgui_deinit(void)
{
    int i;
    fsg_run = 0;
    fsg_trash_down = 0;
    fsg_quick_pending = 0;
    fsgui_lv_stop();
    ml_ui_capture_inputs = 0;
    for (i = 0; i < 40 && (fsg_task_alive || fsg_trash_task_active || fsg_quick_busy); i++) msleep(50);
    if (!fsg_task_alive && fsg_draw_stack) { free(fsg_draw_stack); fsg_draw_stack = NULL; }
    if (!fsg_trash_task_active && fsg_trash_stack) { free(fsg_trash_stack); fsg_trash_stack = NULL; }
    if (!fsg_quick_busy && fsg_quick_stack) { free(fsg_quick_stack); fsg_quick_stack = NULL; }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(fsgui_init)
    MODULE_DEINIT(fsgui_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_KEYPRESS_RAW, fsgui_keypress_raw, 0)
    MODULE_CBR(CBR_KEYPRESS, fsgui_keypress, 0)
    MODULE_CBR(CBR_SECONDS_CLOCK, fsgui_probe_cbr, 0)
    /* CBR_VSYNC HUD drawing removed: 154K-pixel bmp_fill/clrscr in VSYNC causes R5 crashes. */
MODULE_CBRS_END()

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(0x04010000)
MODULE_PROPHANDLERS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(fsg_shortcut_btn)
    MODULE_CONFIG(fsg_mfn_cycle)
    MODULE_CONFIG(fsg_lv_pill)
MODULE_CONFIGS_END()
