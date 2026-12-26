/* menu_sidebar_r.c - "Sidebar" and "Touch" ML menu styles for the EOS R (riz fork; Sidebar v5.61, kanban t_38ba6126;
 * Touch v5.113, kanban t_5ca034e0)
 *
 * NOT a separate object: #included by menu.c (it uses menu.c's static helpers). Only drawing changes: the menu
 * tree, entry names, keys and settings are the same as the Classic style (Prefs > Menu style switches between them).
 *
 * Sidebar layout (720x480 ML layer):
 *   - left: named tabs, one per line, the current tab filled with the accent colour;
 *   - right: header (TAB or TAB > SUBMENU, n/count), then the entries, two lines each (name, value under it),
 *     an on/off switch for ON/OFF entries and a ">" for entries with a submenu;
 *   - bottom, full width: help line, then the warning (or the second help line);
 *   - SET on a multiple-choice entry: a choice panel with radio marks on the right.
 * Touch layout (same parts, sized for a fingertip; 0.0925 mm per pixel on the 3.15" panel):
 *   - header bar: Close / Back / Done button (= MENU), title, n/count, INFO button;
 *   - 6 tabs of 61 px (5.6 mm) in the left column, the rest scroll; 5 rows of 73 px (6.8 mm);
 *   - 64x34 switches (tap area 86x73), a separate ">" strip for submenus, choice panel rows of 64 px,
 *     big - / + buttons while a number is edited in place.
 *   Taps (Prefs > Touch in menu): tab = go there, row = select + SET, switch = SET, ">" = submenu (PLAY),
 *   choice = pick it and close, outside the panel = close, drag = scroll (tabs, rows, choices).
 * While the ML menu is open (any style) touches never reach Canon (touch AF / touch shutter behind the menu); a
 * touch that started with the menu closed stays Canon's until the finger lifts, so Canon's own down/up pairs stay
 * whole. v5.114: touches that start while the menu closes or up to 1 s after it closed are kept from Canon too, and
 * do nothing (v5.113 froze after such a touch reached Canon 0.4 s after a Close tap). Debug > Touch log writes every touch event (raw words around the event's data) to ML/LOGS/TOUCH.TXT.
 * Touch position: x = s16 at rec+0x10, y = s16 at rec+0x12 with rec = *(event->obj + 4), from the decompiled
 * RealTouchPos filter (FUN_e03d0590) and gui_massive_event_loop case 0xA4 (ghidra/notes/touch); NOT camera-confirmed
 * (the Touch log shows the real layout).
 * Colours: 16 palette slots (MUI_COLOR_FIRST.. in bmp.h) that only these styles draw with; Prefs > Menu colours picks
 * one of the schemes below (Teal = the Quick tiles mock-up colours, riz's pick on t_f6c31c52; default Amber since v5.62,
 * his pick on the camera). Display > Color scheme does not apply to these slots (bmp.c r_build_lut, v5.62).
 * Falls back to the Classic drawing for customize mode, LV transparent mode, junkie mode and for entries that draw
 * their own full page (Debug > Show tasks, free memory map).
 * Crash guard: ML/SETTINGS/MENUUI.PND exists only while the first Sidebar/Touch frame of a power-on is drawn; if it is
 * still there at the next power-on, that frame never finished, so the menu goes back to Classic and says so.
 *
 * LLM-written (Claude, via Hermes) and far over upstream's ~15-line LLM_POLICY limit: fork only.
 */

#if defined(CONFIG_R) || defined(CONFIG_R8)
#define MUI_HAS_TOUCH_INPUT 1
#else
#define MUI_HAS_TOUCH_INPUT 0
#endif

#if (defined(CONFIG_R) || defined(CONFIG_R8)) && !defined(MUI_HOST)
#define MUI_HAS_TOUCH_LOG 1
#else
#define MUI_HAS_TOUCH_LOG 0
#endif

static CONFIG_INT("menu.style", menu_style, 1);     /* 0 = Classic, 1 = Sidebar, 2 = Touch, 3 = Canon */
static CONFIG_INT("menu.colors", menu_colors, 1);   /* index into mui_schemes; v5.62: default Amber (riz's pick) */
#if MUI_HAS_TOUCH_INPUT
static CONFIG_INT("menu.touch", menu_touch, 1);     /* v5.113: taps act in the Touch style */
static CONFIG_INT("menu.smooth", menu_smooth, 1);   /* v5.115: Touch style lists / tabs follow the finger and glide */
#else
static int menu_touch = 0;
static int menu_smooth = 1;
#endif
#if MUI_HAS_TOUCH_LOG
static int mui_touch_log = 0;                       /* v5.113: Debug > Touch log (OFF at every power-on) */
#endif

/* palette slots (index = MUI_COLOR_FIRST + slot) */
#define MUI_BG          (MUI_COLOR_FIRST + 0)   /* list background */
#define MUI_SIDE        (MUI_COLOR_FIRST + 1)   /* sidebar background */
#define MUI_SEL         (MUI_COLOR_FIRST + 2)   /* selected row */
#define MUI_TEXT        (MUI_COLOR_FIRST + 3)
#define MUI_MUTED       (MUI_COLOR_FIRST + 4)   /* off values, unselected tabs, header */
#define MUI_ACCENT      (MUI_COLOR_FIRST + 5)   /* current tab, on values, switches */
#define MUI_SEL_TEXT    (MUI_COLOR_FIRST + 6)   /* name on the selected row */
#define MUI_SEL_VALUE   (MUI_COLOR_FIRST + 7)   /* on value on the selected row */
#define MUI_SEL_MUTED   (MUI_COLOR_FIRST + 8)   /* off value on the selected row */
#define MUI_ACC_TEXT    (MUI_COLOR_FIRST + 9)   /* text on an accent fill */
#define MUI_WARN        (MUI_COLOR_FIRST + 10)
#define MUI_TRACK_OFF   (MUI_COLOR_FIRST + 11)  /* switch track, off */
#define MUI_KNOB_OFF    (MUI_COLOR_FIRST + 12)  /* switch knob, off */
#define MUI_PANEL       (MUI_COLOR_FIRST + 13)  /* choice panel */
#define MUI_DIM         (MUI_COLOR_FIRST + 14)  /* entries that can't work now */
#define MUI_LINE        (MUI_COLOR_FIRST + 15)  /* separators, scroll track */

#define MUI_NSCHEMES 5
static const uint32_t mui_schemes[MUI_NSCHEMES][MUI_NCOLORS] = {
    /*  BG        SIDE      SEL       TEXT      MUTED     ACCENT    SEL_TEXT  SEL_VAL   SEL_MUT   ACC_TEXT  WARN      TRK_OFF   KNOB_OFF  PANEL     DIM       LINE */
    { 0x000000, 0x151718, 0xffffff, 0xf5f5f5, 0x8b9093, 0x40d6c8, 0x000000, 0x007a70, 0x555a5d, 0x002420, 0xffb02e, 0x3a3f42, 0xbdc2c5, 0x151718, 0x5f6467, 0x2c3133 }, /* Teal */
    { 0x121110, 0x1c1a18, 0x34302a, 0xf5f1ea, 0x9a938a, 0xf2a93b, 0xffffff, 0xf2a93b, 0xb0a89c, 0x1b1406, 0xff7a59, 0x4a453e, 0xbdb6ab, 0x24211e, 0x6a645c, 0x3a3630 }, /* Amber */
    { 0x0f1113, 0x1a1d21, 0x26354b, 0xf3f4f5, 0x8c939c, 0x5aa9ff, 0xffffff, 0xc9dcf3, 0xa8b0ba, 0x06121f, 0xffb547, 0x3a4048, 0x8a929c, 0x20252c, 0x5d646d, 0x2a2f36 }, /* Blue */
    { 0x000000, 0x140000, 0x4a0000, 0xff5a4a, 0x9a2a22, 0xff3020, 0xffb0a0, 0xff6a50, 0xc04030, 0x000000, 0xff8a00, 0x3a0a08, 0x9a2a22, 0x140000, 0x5a1a14, 0x2a0806 }, /* Night red */
    { 0x000000, 0x000000, 0xffffff, 0xffffff, 0xd0d0d0, 0xffff00, 0x000000, 0x000000, 0x404040, 0x000000, 0xff9900, 0x606060, 0xffffff, 0x000000, 0x909090, 0xffffff }, /* High contrast */
};

/* layout: Sidebar values, Touch values when Menu style = Touch, Canon when Menu style = Canon */
#define MUI_T           (menu_style == 2)
#define MUI_C           (menu_style == 3)
#define MUI_TOUCH_STYLE (MUI_T || MUI_C)
#define MUI_SMOOTH      (MUI_T && menu_smooth)
#define MUI_SB_W        (MUI_T ? 170 : 168) /* sidebar width */
#define MUI_LIST_X      (MUI_SB_W + 16)
#define MUI_LIST_R      (MUI_T ? 650 : 704) /* right edge of the row text area (Touch: of the switch) */
#define MUI_HDR_H       (MUI_T ? 58 : 38)
#define MUI_ROW_H       (MUI_T ? 73 : 54)   /* name (28 px font) + value (23 px font) */
#define MUI_ROWS        (MUI_T ? 5 : 7)
#define MUI_FOOT_Y      (MUI_T ? 424 : 422) /* full-width help area below this line */
#define MUI_SW_W        (MUI_T ? 64 : 44)   /* on/off switch */
#define MUI_SW_H        (MUI_T ? 34 : 24)
/* Touch only */
#define MUI_TAB_H       61                  /* tab height, 6 tabs shown */
#define MUI_SUB_X       662                 /* ">" strip: MUI_SUB_X .. 719 */
#define MUI_SW_HIT_X    576                 /* switch tap area: MUI_SW_HIT_X .. MUI_SUB_X */
#define MUI_BACK_X      6
#define MUI_BACK_W      146
#define MUI_INFO_X      614
#define MUI_INFO_W      98
#define MUI_BTN_Y       6
#define MUI_BTN_H       46
#define MUI_OPT_H       64                  /* choice panel row */
#define MUI_OPTS        5                   /* choice panel rows shown */

#define MUI_PND "ML/SETTINGS/MENUUI.PND"

static void mui_round(int x, int y, int w, int h, int around);

static int mui_prev_colors = -1;
static int mui_boot_state = 0;      /* 0 = PND not checked yet, 1 = first frame running, 2 = done */
/* mui_last_frame (declared at the top of menu.c): 1 if the last menus_display() frame was drawn by this style */

/* ---- tap targets of the last Touch / Canon frame (written by the menu task while drawing, read by the GUI task) ---- */
struct mui_rect { int x, y, w, h; };
struct mui_hitmap
{
    int valid;                      /* last frame drawn in the Touch or Canon style */
    int canon;                      /* 1 if last frame drawn in the Canon style */
    int edit;                       /* edit_mode when drawn */
    int ntabs, tab_h;
    struct menu * tab_m[8];
    int tab_y[8];
    struct mui_rect ctab_r[8];      /* Canon top category tabs */
    int has_tab_prev, has_tab_next;
    struct mui_rect tab_prev_r, tab_next_r;
    struct mui_rect back_r, info_r; /* Canon header buttons */
    int npages, cur_page, total_pages;
    int page_idx[10];
    struct mui_rect page_r[10];     /* Canon numbered page slots */
    int nrows;                      /* up to 7 (Canon) or 6 (Touch smooth scroll) */
    int row_x0, row_x1, row_h, sw_hit_x, sub_x;
    struct menu_entry * row_e[7];
    int row_y[7];
    int row_flags[7];               /* 1 = switch, 2 = submenu strip */
    int panel;                      /* choice panel open */
    struct mui_rect pan;
    int nopt, opt_h;
    int opt_v[10];
    int opt_y[10];
    int pm;                         /* - / + buttons shown */
    struct mui_rect minus, plus;
};
static struct mui_hitmap mui_hm, mui_hm_next;

enum { MH_NONE, MH_BACK, MH_INFO, MH_TAB, MH_TAB_PREV, MH_TAB_NEXT, MH_PAGE, MH_ROW, MH_SWITCH, MH_SUB, MH_CHOICE, MH_PANEL, MH_OUTSIDE, MH_MINUS,
       MH_PLUS, MH_LIST };
struct mui_hit { int kind; int v; void * p; };

static int mui_active(void)
{
    return menu_style >= 1 && !customize_mode && !menu_lv_transparent_mode && !junkie_mode;
}

/* copy str into buf, clipped to maxw pixels (".." at the end if cut) */
static char * mui_clip(char * buf, int size, int fnt, const char * str, int maxw)
{
    snprintf(buf, size, "%s", str ? str : "");
    if (bmp_string_width(fnt, buf) <= maxw)
        return buf;
    int n = bmp_strlen_clipped(fnt, buf, maxw - bmp_string_width(fnt, ".."));
    n = COERCE(n, 0, size - 3);
    buf[n] = '.'; buf[n+1] = '.'; buf[n+2] = 0;
    return buf;
}

static void mui_upper(char * s)
{
    for ( ; *s; s++)
        if (*s >= 'a' && *s <= 'z') *s -= 'a' - 'A';
}

/* on/off switch; dim = the entry can't work right now (v5.114: an ON value still shows ON, in grey, instead of
 * looking OFF, so a tap visibly flips it even while e.g. Global Draw is off) */
static void mui_switch(int x, int y, int on, int dim)
{
    int r = MUI_SW_H / 2;
    int track = !on ? MUI_TRACK_OFF : dim ? MUI_DIM : MUI_ACCENT;
    bmp_fill(track, x + r, y, MUI_SW_W - 2 * r, MUI_SW_H);
    fill_circle(x + r, y + r, r - 1, track);
    fill_circle(x + MUI_SW_W - r, y + r, r - 1, track);
    fill_circle(on ? x + MUI_SW_W - r : x + r, y + r, r - 4, on && !dim ? MUI_ACC_TEXT : MUI_KNOB_OFF);
}

/* ">" (dir 1) or "<" (dir -1): half = half height = width, t = thickness */
static void mui_chev(int x, int y, int half, int t, int dir, int color)
{
    for (int i = 0; i < t; i++)
    {
        int xa = dir > 0 ? x + i : x + half + i;
        int xb = dir > 0 ? x + half + i : x + i;
        draw_line(xa, y, xb, y + half, color);
        draw_line(xb, y + half, xa, y + 2 * half, color);
    }
}

static void mui_chevron(int x, int y, int color)
{
    mui_chev(x, y, 7, 2, 1, color);     /* ">" 7 px wide, 14 px tall, 2 px thick */
}

/* small filled triangle, 11 px wide, 6 px tall, pointing up (dir -1) or down (dir 1) */
static void mui_tri(int x, int y, int dir, int color)
{
    for (int i = 0; i < 6; i++)
    {
        int half = dir > 0 ? 5 - i : i;
        bmp_fill(color, x + 5 - half, y + i, 2 * half + 1, 1);
    }
}

/* footer line, squeezed if a bit too long, clipped if much too long */
static void mui_footer_line(int color, int y, const char * msg)
{
    char buf[MENU_MAX_HELP_LEN + 4];
    int fnt = FONT(FONT_MED, color, MUI_BG);
    int maxw = 720 - 2 * 10;
    snprintf(buf, sizeof(buf), "%s", msg);
    if (bmp_string_width(fnt, buf) > maxw + 40)
        mui_clip(buf, sizeof(buf), fnt, msg, maxw);
    if (bmp_string_width(fnt, buf) > maxw)
        fnt |= FONT_ALIGN_JUSTIFIED | FONT_TEXT_WIDTH(maxw);
    bmp_printf(fnt, 10, y, "%s", buf);
}

/* menu_entry_process() without the drawing; probe = let the update function custom-draw (only to detect full-page
 * drawers: the whole screen is repainted afterwards) */
static int mui_entry_info(struct menu * menu, struct menu_entry * entry, struct menu_display_info * info, int probe, int y)
{
    entry_default_display_info(entry, info);
    info->x = probe ? MENU_OFFSET : 0;
    info->y = probe ? y : 0;
    info->x_val = probe ? MENU_OFFSET + 20 * ABS(menu->split_pos) : 0;
    info->can_custom_draw = probe && menu != my_menu && menu != mod_menu;

    if (entry->update)
    {
        char default_value[MENU_MAX_VALUE_LEN];
        if (editing_with_caret(entry))
            snprintf(default_value, MENU_MAX_VALUE_LEN, "%s", info->value);

        entry->update(entry, info);

        if (editing_with_caret(entry))
            snprintf(info->value, MENU_MAX_VALUE_LEN, "%s", default_value);
    }
    return info->custom_drawing;
}

/* the tabs the tab column lists (same filter as menu_move: no submenus, no empty menus) */
static int mui_tab_listed(struct menu * m)
{
    return !IS_SUBMENU(m) && (menu_has_visible_items(m) || m->selected);
}

static void mui_draw_tabs(struct menu * root, int in_submenu)
{
    bmp_fill(MUI_SIDE, 0, 0, MUI_SB_W, MUI_FOOT_Y);

    int n = 0, sel = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (m->selected) sel = n;
        n++;
    }
    if (!n) return;

    int th = MIN(42, (MUI_FOOT_Y - 8) / n);
    int first = 0, shown = n;
    if (th < 30)    /* too many tabs: show a window around the current one */
    {
        th = 30;
        shown = (MUI_FOOT_Y - 8) / th;
        first = COERCE(sel - shown / 2, 0, n - shown);
    }

    int y = 4 + ((MUI_FOOT_Y - 8) - shown * th) / 2;
    int i = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (i >= first && i < first + shown)
        {
            int bg = MUI_SIDE, fg = MUI_MUTED;
            if (m->selected)
            {
                bg = in_submenu ? MUI_SEL : MUI_ACCENT;
                fg = in_submenu ? MUI_SEL_TEXT : MUI_ACC_TEXT;
                bmp_fill(bg, 0, y, MUI_SB_W, th);
            }
            char buf[40];
            int fnt = FONT(FONT_MED, fg, bg);
            mui_clip(buf, sizeof(buf), fnt, m->name, MUI_SB_W - 28);
            bmp_printf(fnt, 18, y + (th - (int)font_med.height) / 2, "%s", buf);
            y += th;
        }
        i++;
    }
}

/* ---------------------------------------------------------------- v5.115: smooth scrolling (Touch style)
 * The list and the tab column each keep a position in pixels. A drag moves it with the finger; letting go glides it
 * (ease-out, starting at the finger's speed) to a whole row / tab, further along after a flick. A key press that
 * moves the window glides too. While a glide runs, menu_redraw_task draws a frame every ~10 ms (mui_scroll_gliding)
 * and redraw_task pushes every 10 ms instead of 50 (r_menu_fast). A touch on a gliding list / column stops it. */
struct mui_scroll
{
    int px;                         /* pixels from the top of the list / column */
    int anim, from, to, t0, dur;    /* glide */
    int drag, grab_px, grab_y;      /* finger moving it */
    int st[4], sy[4], sn;           /* last finger samples (ms, y) for the flick speed */
    int unit, max;                  /* row / tab height; largest px (set when drawn) */
    void * owner;                   /* list: the menu it shows; tabs: set once placed */
    int last_sel;                   /* tabs: current tab at the last settled frame (v5.116) */
};
static struct mui_scroll mui_ls, mui_ts;

#if defined(CONFIG_R) && !defined(MUI_HOST)
extern volatile int r_menu_fast;    /* bmp.c */
#define MUI_SET_FAST(v) (r_menu_fast = (v))
#else
#define MUI_SET_FAST(v) ((void)(v))
#endif

static int mui_scroll_now(struct mui_scroll * s)
{
    if (s->anim)
    {
        int t = get_ms_clock() - s->t0;
        if (t >= s->dur || t < 0)
        {
            s->px = s->to;
            s->anim = 0;
        }
        else
        {
            int r = 1024 - t * 1024 / s->dur;           /* 1 - progress, in 1/1024 */
            int k = r * r / 1024 * r / 1024;            /* (1 - progress)^3: ease-out cubic */
            s->px = s->to - (s->to - s->from) * k / 1024;
        }
    }
    return s->px;
}

static void mui_glide(struct mui_scroll * s, int to, int dur)
{
    int from = mui_scroll_now(s);
    s->anim = 0;
    s->from = from; s->to = to; s->t0 = get_ms_clock(); s->dur = MAX(dur, 1);
    if (to == from) s->px = to;
    else s->anim = 1;
}

static int mui_scroll_gliding(void)
{
    if (!MUI_T) return 0;
    mui_scroll_now(&mui_ls);            /* a glide that ran out ends here too, even if no frame was drawn */
    mui_scroll_now(&mui_ts);
    return mui_ls.anim || mui_ts.anim;
}

static int mui_scroll_busy(void)
{
    return MUI_T && (mui_ls.anim || mui_ts.anim || mui_ls.drag || mui_ts.drag);
}

/* finger takes it at y (a glide stops where it is) */
static void mui_scroll_grab(struct mui_scroll * s, int y)
{
    s->px = mui_scroll_now(s);
    s->anim = 0;
    s->grab_px = s->px;
    s->grab_y = y;
    s->sn = 0;
    s->drag = 1;
}

static int mui_scroll_follow(struct mui_scroll * s, int y)
{
    s->px = COERCE(s->grab_px - (y - s->grab_y), 0, s->max);
    int i = s->sn % 4;
    s->st[i] = get_ms_clock();
    s->sy[i] = y;
    s->sn++;
    return s->px;
}

/* finger lifted: glide to a whole row / tab, further along after a flick; returns where it stops (px) */
static int mui_scroll_release(struct mui_scroll * s)
{
    s->drag = 0;
    int v = 0;                                      /* px per second, + = toward later rows */
    if (s->sn >= 2)
    {
        int last = (s->sn - 1) % 4, old = last;
        for (int k = 1; k < MIN(s->sn, 4); k++)
        {
            int i = (s->sn - 1 - k) % 4;
            if (s->st[last] - s->st[i] > 100) break;
            old = i;
        }
        int dt = s->st[last] - s->st[old];
        if (dt > 0 && get_ms_clock() - s->st[last] < 60)    /* a finger that stopped before lifting: no flick */
            v = COERCE((s->sy[old] - s->sy[last]) * 1000 / dt, -4000, 4000);
    }
    int u = MAX(s->unit, 1);
    int px = s->px;
    int flick = ABS(v) >= 300;
    int proj = flick ? px + v * 3 / 10 : px;        /* a flick carries on ~0.3 s at the finger's speed */
    int to = COERCE((MAX(proj, 0) + u / 2) / u * u, 0, s->max / u * u);
    int dist = ABS(to - px);
    int dur = flick ? COERCE(dist * 3000 / ABS(v), 180, 700) : COERCE(dist * 3, 80, 220);
    mui_glide(s, to, dur);
    return to;
}

/* v5.115 touch log: frames drawn per scroll (drag + glide), to measure how smooth it is on the camera */
static struct { int on, what, t0, frames, us_sum, us_max, ref0, push_max, rows_us, tabs_us; } mui_ss;
static char mui_ss_note[200];
static volatile int mui_ss_seq;

/* Touch: tab column below the header, 6 tabs of 61 px, a window around the current tab if there are more */
static void mui_draw_tabs_touch(struct menu * root, int in_submenu, struct mui_hitmap * hm)
{
    int top = MUI_HDR_H, bot = MUI_FOOT_Y, th = MUI_TAB_H;
    bmp_fill(MUI_SIDE, 0, top, MUI_SB_W, bot - top);
    hm->tab_h = th;

    int n = 0, sel = 0;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (m->selected) sel = n;
        n++;
    }
    if (!n) return;

    int shown = MIN(n, (bot - top) / th);
    shown = MIN(shown, COUNT(hm->tab_m) - 1);
    int centred = n > shown ? COERCE(sel - (shown - 1) / 2, 0, n - shown) : 0;
    int first = centred, off = 0, more_up = first > 0, more_down = first + shown < n;
    int name_h = fontspec_font(FONT_MED_LARGE)->height;

    if (MUI_SMOOTH)
    {
        /* v5.115: the column has its own position; a drag scrolls it without changing the tab. It moves by itself
         * only to bring the current tab into view (keys, or a tab picked elsewhere). */
        struct mui_scroll * s = &mui_ts;
        s->unit = th;
        s->max = (n - shown) * th;
        if (!s->owner)
        {
            s->owner = root;
            s->px = centred * th;
            s->last_sel = sel;
        }
        else if (!s->drag && !s->anim)
        {
            /* v5.116: only when the tab CHANGED (v5.115 did it on every frame, so a column scrolled away from the
             * current tab glided back to it: riz 2026-12-18) */
            if (sel != s->last_sel && (sel * th < s->px || (sel + 1) * th > s->px + shown * th))
                mui_glide(s, centred * th, 180);
            s->last_sel = sel;
        }
        int px = COERCE(mui_scroll_now(s), 0, s->max);
        first = px / th;
        off = px % th;
        more_up = px > 0;
        more_down = px < s->max;
    }

    int i = 0, y = top - off;
    for (struct menu * m = root; m; m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (i >= first && y < bot)
        {
            int bg = MUI_SIDE, fg = MUI_MUTED;
            if (m->selected)
            {
                bg = in_submenu ? MUI_SEL : MUI_ACCENT;
                fg = in_submenu ? MUI_SEL_TEXT : MUI_ACC_TEXT;
                bmp_fill(bg, 0, y, MUI_SB_W, th);
            }
            else if (y + th < bot)
            {
                draw_line(12, y + th - 1, MUI_SB_W - 12, y + th - 1, MUI_LINE);
            }
            char buf[40];
            int fnt = FONT(FONT_MED_LARGE, fg, bg);
            mui_clip(buf, sizeof(buf), fnt, m->name, MUI_SB_W - 44);
            bmp_printf(fnt, 16, y + (th - name_h) / 2, "%s", buf);

            hm->tab_m[hm->ntabs] = m;
            hm->tab_y[hm->ntabs] = y;
            hm->ntabs++;
            y += th;
        }
        i++;
    }

    /* more tabs above / below: drag the column */
    if (more_up)
        mui_tri(MUI_SB_W - 20, top + 5, -1, first == sel && !off ? MUI_ACC_TEXT : MUI_MUTED);
    if (more_down)
        mui_tri(MUI_SB_W - 20, top + shown * th - 11, 1, first + shown - 1 == sel && !off ? MUI_ACC_TEXT : MUI_MUTED);
}

/* Touch: header button with a "<" (back) or a centred label */
static void mui_button(int x, int y, int w, int h, const char * label, int back)
{
    bmp_fill(MUI_LINE, x, y, w, h);
    bmp_fill(MUI_SIDE, x + 2, y + 2, w - 4, h - 4);
    mui_round(x, y, w, h, MUI_BG);
    int fnt = FONT(FONT_MED_LARGE, MUI_TEXT, MUI_SIDE);
    int th = fontspec_font(FONT_MED_LARGE)->height;
    if (back)
    {
        mui_chev(x + 14, y + (h - 20) / 2, 10, 3, -1, MUI_TEXT);
        bmp_printf(fnt, x + 38, y + (h - th) / 2, "%s", label);
    }
    else
    {
        fnt = FONT(FONT_MED, MUI_TEXT, MUI_SIDE);
        bmp_printf(fnt, x + (w - bmp_string_width(fnt, label)) / 2, y + (h - (int)font_med.height) / 2, "%s", label);
    }
}

/* choice panel (edit mode on an entry with a short list of choices) */
static void mui_draw_choices(struct menu_entry * entry, int row_y, struct mui_hitmap * hm)
{
    int T = MUI_T;
    int C = MUI_C;
    int lo = entry->min;
    int hi = entry->max;
    int sel = SELECTED_INDEX(entry) + lo;

    if (T)
    {
        if (hi - lo > MUI_OPTS - 1)     /* Touch: 5 choices, the current one in the middle when it can be */
        {
            lo = COERCE(sel - MUI_OPTS / 2, lo, hi - (MUI_OPTS - 1));
            hi = lo + MUI_OPTS - 1;
        }
    }
    else if (hi - lo > 9)    /* at most 10 choices on screen, as Classic's pickbox */
    {
        lo = MAX(lo, sel - (sel < hi ? 8 : 9));
        hi = MIN(hi, lo + 9);
    }

    int ofont = T ? FONT_MED_LARGE : FONT_MED;
    int ofh = fontspec_font(ofont)->height;
    int fnt_w = FONT(ofont, MUI_TEXT, MUI_PANEL);
    int w = T ? 300 : 220;
    for (int i = lo; i <= hi; i++)
        w = MAX(w, bmp_string_width(fnt_w, pickbox_string(entry, i)) + (T ? 80 : 64));
    w = MIN(w, T ? 470 : 400);

    int oh = T ? MUI_OPT_H : 34;
    int h = 34 + oh * (hi - lo + 1) + 6;
    int x = 712 - w;
    int y = COERCE(row_y, C ? 104 : MUI_HDR_H, (C ? 440 : MUI_FOOT_Y) - 4 - h);

    bmp_fill(MUI_PANEL, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x, y, w, h);
    bmp_draw_rect(MUI_ACCENT, x + 1, y + 1, w - 2, h - 2);

    char buf[MENU_MAX_NAME_LEN + 4];
    int fnt_t = FONT(FONT_MED, MUI_MUTED, MUI_PANEL);
    mui_clip(buf, sizeof(buf), fnt_t, entry->name, w - (T ? 72 : 32));
    if (!T) mui_upper(buf);
    bmp_printf(fnt_t, x + 16, y + 6, "%s", buf);

    if (T || C)
    {
        hm->panel = 1;
        hm->pan = (struct mui_rect) { x, y, w + 1, h + 1 };
        hm->nopt = 0;
        hm->opt_h = oh;
        if (lo > entry->min) mui_tri(x + w - 46, y + 14, -1, MUI_MUTED);
        if (hi < entry->max) mui_tri(x + w - 26, y + 14, 1, MUI_MUTED);
    }

    for (int i = lo; i <= hi; i++)
    {
        int oy = y + 34 + (i - lo) * oh;
        int bg = MUI_PANEL, fg = MUI_TEXT, ring = MUI_MUTED;
        if (i == sel)
        {
            bg = MUI_SEL; fg = MUI_SEL_TEXT; ring = MUI_SEL_VALUE;
            bmp_fill(bg, x + 2, oy, w - 4, oh);
        }
        int r = T ? 11 : 8;
        int cx = x + (T ? 28 : 24), cy = oy + oh / 2;
        draw_circle(cx, cy, r, ring);
        draw_circle(cx, cy, r - 1, ring);
        if (i == sel)
            fill_circle(cx, cy, T ? 6 : 4, ring);

        int fnt = FONT(ofont, fg, bg);
        mui_clip(buf, sizeof(buf), fnt, pickbox_string(entry, i), w - (T ? 72 : 64));
        bmp_printf(fnt, x + (T ? 54 : 44), oy + (oh - ofh) / 2, "%s", buf);

        if ((T || C) && hm->nopt < COUNT(hm->opt_v))
        {
            hm->opt_v[hm->nopt] = i;
            hm->opt_y[hm->nopt] = oy;
            hm->nopt++;
        }
    }
}

/* an entry whose lowest value means "off" (no choice list, or the list starts with OFF / None) */
static int mui_offish(struct menu_entry * entry)
{
    if (!entry->choices) return 1;
    const char * c = entry->choices[0];
    return c && (streq(c, "OFF") || streq(c, "Off") || streq(c, "None"));
}

/* round the corners of a filled box (radius 3) by repainting them in the colour around it */
static void mui_round(int x, int y, int w, int h, int around)
{
    static const int8_t cut[3] = { 3, 1, 1 };   /* pixels to clear on rows 0..2 from each side */
    for (int i = 0; i < 3; i++)
    {
        bmp_fill(around, x, y + i, cut[i], 1);
        bmp_fill(around, x + w - cut[i], y + i, cut[i], 1);
        bmp_fill(around, x, y + h - 1 - i, cut[i], 1);
        bmp_fill(around, x + w - cut[i], y + h - 1 - i, cut[i], 1);
    }
}

/* Touch: - / + button while a number is edited in place */
static void mui_pm_button(int x, int y, int w, int h, int plus)
{
    bmp_fill(MUI_ACCENT, x, y, w, h);
    mui_round(x, y, w, h, MUI_SEL);
    int cx = x + w / 2, cy = y + h / 2;
    bmp_fill(MUI_ACC_TEXT, cx - 11, cy - 2, 22, 4);
    if (plus)
        bmp_fill(MUI_ACC_TEXT, cx - 2, cy - 11, 4, 22);
}

/* one entry: name, value under it (or name centred if there's no value), switch / submenu mark on the right;
 * returns 1 if it drew a switch, + 2 if it has a submenu */
static int mui_draw_row(struct menu_entry * entry, struct menu_display_info * info, int y, struct mui_hitmap * hm)
{
    int T = MUI_T;
    int sel = entry->selected;
    int bad = info->warning_level == MENU_WARN_NOT_WORKING;
    int row_bg = sel ? MUI_SEL : MUI_BG;
    int row_r = T ? 712 : 708;
    int flags = 0;

    if (sel)
    {
        bmp_fill(MUI_SEL, MUI_SB_W + 6, y + 1, row_r - MUI_SB_W - 6, MUI_ROW_H - 2);
        mui_round(MUI_SB_W + 6, y + 1, row_r - MUI_SB_W - 6, MUI_ROW_H - 2, MUI_BG);
    }
    else if (T)
    {
        draw_line(MUI_LIST_X, y + MUI_ROW_H - 1, row_r, y + MUI_ROW_H - 1, MUI_LINE);
    }

    /* right side: submenu mark (its column is kept for every row, so the switches line up), on/off switch */
    int x_right = T ? MUI_LIST_R : MUI_LIST_R - 22;
    int has_sub = entry->children || entry->icon_type == IT_SUBMENU;
    if (has_sub)
    {
        int c = sel ? MUI_SEL_MUTED : MUI_MUTED;
        if (T)
        {
            draw_line(MUI_SUB_X, y + 16, MUI_SUB_X, y + MUI_ROW_H - 17, sel ? MUI_SEL_MUTED : MUI_LINE);
            mui_chev(MUI_SUB_X + 22, y + (MUI_ROW_H - 20) / 2, 10, 3, 1, c);
        }
        else
        {
            mui_chevron(MUI_LIST_R - 12, y + (MUI_ROW_H - 14) / 2, c);
        }
        flags |= 2;
    }

    int offish = mui_offish(entry);
    int is_switch = IS_BOOL(entry) && offish && entry->icon_type != IT_DICE && entry->icon_type != IT_ACTION;
    if (is_switch)
    {
        mui_switch(x_right - MUI_SW_W, y + (MUI_ROW_H - MUI_SW_H) / 2, info->enabled, bad);
        x_right -= MUI_SW_W + 12;
        flags |= 1;
    }

    int editing = sel && edit_mode;
    if (T && editing && !CAN_HAVE_PICKBOX(entry))
    {
        /* Touch: number edited in place, - and + buttons */
        int bw = 62, bh = MUI_ROW_H - 20;
        hm->pm = 1;
        hm->minus = (struct mui_rect) { x_right - 2 * bw - 10, y + 10, bw, bh };
        hm->plus  = (struct mui_rect) { x_right - bw, y + 10, bw, bh };
        mui_pm_button(hm->minus.x, hm->minus.y, bw, bh, 0);
        mui_pm_button(hm->plus.x, hm->plus.y, bw, bh, 1);
        x_right -= 2 * bw + 22;
    }

    /* values in the accent colour, except "off" values (muted) */
    int name_fg = bad ? MUI_DIM : sel ? MUI_SEL_TEXT : MUI_TEXT;
    int val_fg  = bad ? MUI_DIM
                : (info->enabled || !offish) ? (sel ? MUI_SEL_VALUE : MUI_ACCENT)
                : (sel ? MUI_SEL_MUTED : MUI_MUTED);

    char buf[MENU_MAX_NAME_LEN + MENU_MAX_VALUE_LEN + 8];
    int fnt_n = FONT(FONT_MED_LARGE, name_fg, row_bg);
    int fnt_v = FONT(FONT_MED, val_fg, row_bg);
    int maxw = x_right - MUI_LIST_X;

    /* value line: value, then right-side info if any */
    char val[MENU_MAX_VALUE_LEN + MENU_MAX_RINFO_LEN + 4];
    snprintf(val, sizeof(val), "%s", info->value);
    if (info->rinfo[0])
        STR_APPEND(val, "%s%s", val[0] ? "  " : "", info->rinfo);

    int two_lines = val[0] || editing;
    int name_h = fontspec_font(FONT_MED_LARGE)->height;
    int y_name = two_lines ? y + (T ? 8 : 2) : y + (MUI_ROW_H - name_h) / 2;

    mui_clip(buf, sizeof(buf), fnt_n, info->name, maxw);
    bmp_printf(fnt_n, MUI_LIST_X, y_name, "%s", buf);

    if (!two_lines)
        return flags;

    int y_val = y_name + name_h;
    if (editing && !CAN_HAVE_PICKBOX(entry))
    {
        /* editing in place: value on an accent pill, caret underlined */
        int fnt_e = FONT(FONT_MED, MUI_ACC_TEXT, MUI_ACCENT);
        mui_clip(buf, sizeof(buf), fnt_e, val, maxw - 16);
        int vw = bmp_string_width(fnt_e, buf);
        int cw = fontspec_font(fnt_e)->width;
        int pad_left = 8;
        if (editing_with_caret(entry) && caret_position >= (int)strlen(buf))
            pad_left += cw * (caret_position - (int)strlen(buf) + 1);
        bmp_fill(MUI_ACCENT, MUI_LIST_X - 8, y_val - 1, MIN(vw + pad_left + 8, maxw + 8), font_med.height + 2);
        int xv = MUI_LIST_X - 8 + pad_left;
        bmp_printf(fnt_e, xv, y_val, "%s", buf);
        if (editing_with_caret(entry))
        {
            int len = strlen(buf);
            if (caret_position < len)
            {
                int w1 = bmp_string_width(fnt_e, buf + len - caret_position);
                int w2 = bmp_string_width(fnt_e, buf + len - caret_position - 1);
                bmp_fill(MUI_ACC_TEXT, xv + vw - w2, y_val + font_med.height - 3, w2 - w1, 2);
            }
            else
            {
                bmp_fill(MUI_ACC_TEXT, xv - cw * (caret_position - len + 1), y_val + font_med.height - 3, cw, 2);
            }
        }
    }
    else
    {
        mui_clip(buf, sizeof(buf), fnt_v, val, maxw);
        bmp_printf(fnt_v, MUI_LIST_X, y_val, "%s", buf);
    }
    return flags;
}

/* footer lines of the selected entry (help, second help line or the list of choices, warning) */
static void mui_footer_info(struct menu_entry * entry, struct menu_display_info * info, char * help1, char * help2,
                            char * warning, int * warning_level)
{
    char tmp[MENU_MAX_HELP_LEN];
    const char * h1 = entry->help ? menu_help_get_line(entry->help, SELECTED_INDEX(entry), tmp) : info->help;
    snprintf(help1, MENU_MAX_HELP_LEN, "%s", h1 ? h1 : "");
    if (info->help[0] && h1 != info->help)
        snprintf(help2, MENU_MAX_HELP_LEN, "%s", info->help);
    else if (entry->help2)
        snprintf(help2, MENU_MAX_HELP_LEN, "%s", menu_help_get_line(entry->help2, SELECTED_INDEX(entry), tmp));
    if (!help2[0] && NUM_CHOICES(entry) > 2 && NUM_CHOICES(entry) < 10)
    {
        /* default second line: the list of choices, as Classic */
        for (int i = entry->min; i <= entry->max; i++)
        {
            if (bmp_string_width(FONT_MED, help2) > 700) break;
            int len = strlen(help2);
            snprintf(help2 + len, MENU_MAX_HELP_LEN - len, "%s%s", pickbox_string(entry, i), i < entry->max ? " / " : ".");
        }
    }
    snprintf(warning, MENU_MAX_WARNING_LEN, "%s", info->warning);
    *warning_level = info->warning_level;
}

/* header: TAB or TAB > SUBMENU, position, Touch buttons */
static void mui_draw_header(struct menu * menu, struct menu * submenu, int count, int pos)
{
    int T = MUI_T;
    char hdr[80];
    struct menu * top = get_selected_toplevel_menu();
    if (submenu)
        snprintf(hdr, sizeof(hdr), "%s > %s", top ? top->name : "", submenu->name);
    else
        snprintf(hdr, sizeof(hdr), "%s", menu->name);
    mui_upper(hdr);

    char buf[90];
    int fnt_h = FONT(FONT_MED, MUI_MUTED, MUI_BG);
    int pos_w = 0;
    int hdr_y = T ? (MUI_HDR_H - (int)font_med.height) / 2 : 8;
    int hdr_r = T ? MUI_INFO_X - 14 : MUI_LIST_R;
    if (count > MUI_ROWS)
    {
        char p[20];
        snprintf(p, sizeof(p), "%d/%d", pos, count);
        pos_w = bmp_string_width(fnt_h, p);
        bmp_printf(fnt_h, hdr_r - pos_w, hdr_y, "%s", p);
    }
    mui_clip(buf, sizeof(buf), fnt_h, hdr, hdr_r - MUI_LIST_X - pos_w - 16);
    bmp_printf(fnt_h, MUI_LIST_X, hdr_y, "%s", buf);

    if (T)
    {
        /* Back button = MENU: closes the choice panel / submenu, or the ML menu at the top level */
        const char * back = edit_mode ? "Done" : submenu_level ? "Back" : "Close";
        mui_button(MUI_BACK_X, MUI_BTN_Y, MUI_BACK_W, MUI_BTN_H, back, 1);
        mui_button(MUI_INFO_X, MUI_BTN_Y, MUI_INFO_W, MUI_BTN_H, "INFO", 0);
    }
}

/* ---------------------------------------------------------------- Canon EOS R8 authentic menu style (menu_style == 3)
 * Colors & geometry measured directly from official Canon EOS R8 manual screens (cam.start.canon):
 *   UG-04_s0160.png (Shoot red), UG-08_s0100.png (Set-up gold), CFn_UG-09_s0080.png (C.Fn orange). */
#define MC_TAB0     0xB0    /* 6 main tab fills: 0xB0..0xB5 */
#define MC_SUB0     0xB6    /* 6 darker active sub-page fills: 0xB6..0xBB */
#define MC_CAP0     0xBC    /* 6 selected-row end-cap/frame fills: 0xBC..0xC1 */
#define MC_BLACK    0xC2
#define MC_ROW_BG   0xC3
#define MC_ROW_DIV  0xC4
#define MC_WHITE    0xC5
#define MC_ICON_OFF 0xC6
#define MC_SUB_OFF  0xC7
#define MC_BTN_BD   0xC8

#define MC_TOP_H      48      /* y = 0..47 */
#define MC_BAR_Y      48      /* y = 48..51 (4 px solid accent bar) */
#define MC_SUB_Y      52      /* y = 52..95 (44 px pure black sub-page strip) */
#define MC_SUB_H      44
#define MC_PAGE_W     70      /* Canon EOS R8 page number spacing */
#define MC_LIST_Y     112     /* y = 112..475 (7 x 52 px = 364 px) */
#define MC_ROW_H      52      /* 50 px row + 2 px MC_ROW_DIV divider */
#define MC_ROW_BODY   50
#define MC_ROWS       7
#define MC_CAP_W      38      /* authentic EOS R8 left/right end-cap width */
#define MC_VAL_X      414     /* Canon fixed left-aligned value column */
#define MC_RIGHT_EDGE 670     /* right margin inside interior (left of 38 px cap) */
#define MC_FOOT_Y     446     /* warning-only overlay over bottom row */

/* Glyph slots in optional local ML/FONTS/CANON40.RBF (generated by tools/make_canon_menu_font.py) */
#define MC_GLYPH_DIG0   160   /* bold narrow page digits 0..9 -> 160..169 */
#define MC_ICO_SHOOT    170
#define MC_ICO_AF       171
#define MC_ICO_PLAY     172
#define MC_ICO_SETUP    173
#define MC_ICO_CFN      174
#define MC_ICO_MYMENU   175
#define MC_ICO_MOVIE    176
#define MC_ICO_RAW      177
#define MC_ICO_EXPO     178
#define MC_ICO_OVERLAY  179
#define MC_ICO_AUDIO    180
#define MC_ICO_FILM     181
#define MC_ICO_DISPLAY  182
#define MC_ICO_GYRO     183
#define MC_ICO_HELP     184
#define MC_ICO_DEBUG    185
#define MC_ICO_MODIFIED 186

static int mui_canon_fnt_state = 0; /* 0=unloaded, 1=ready, -1=absent/fallback */
static uint32_t mui_canon_fnt = 0;

/* Silently probe ML/FONTS/CANON40.RBF once; avoids font_by_name()'s beep/error if missing. */
static uint32_t mui_canon_font_spec(void)
{
    if (mui_canon_fnt_state == 0)
    {
        uint32_t sz = 0;
        if (FIO_GetFileSize("ML/FONTS/CANON40.RBF", &sz) == 0 && sz > 0)
        {
            uint32_t f = font_by_name("canon40", COLOR_WHITE, COLOR_BLACK);
            if (FONT_ID(f) != FONT_ID(FONT_CANON))
            {
                font * rf = (font *)fontspec_font(f)->bitmap;
                if (rf && rf->hdr.charLast >= MC_ICO_MODIFIED)
                {
                    mui_canon_fnt = f;
                    mui_canon_fnt_state = 1;
                    return f;
                }
            }
        }
        mui_canon_fnt_state = -1;
    }
    return (mui_canon_fnt_state > 0) ? mui_canon_fnt : 0;
}

static void mui_set_canon_palette(int night_red)
{
    static const uint32_t norm[25] = {
        /* MC_TAB0..5: Shoot/Red, AF/Magenta, Play/Blue, Setup/Gold, CFn/Orange, MyMenu/Green */
        0xFF9B000Du, 0xFF921464u, 0xFF1058A4u, 0xFF9C7E00u, 0xFF9C4200u, 0xFF167A34u,
        /* MC_SUB0..5: matching darker active sub-page rectangle */
        0xFF550007u, 0xFF4F0B36u, 0xFF082E58u, 0xFF554500u, 0xFF582400u, 0xFF0C421Cu,
        /* MC_CAP0..5: selected row bold left/right end-caps & 3 px frame */
        0xFFB1000Fu, 0xFFB61B7Cu, 0xFF1870D0u, 0xFFC8A200u, 0xFFCA5400u, 0xFF209E46u,
        /* Neutrals measured from Canon EOS R8 */
        0xFF000000u, /* MC_BLACK    */
        0xFF1E1E1Eu, /* MC_ROW_BG   */
        0xFF0A0A0Au, /* MC_ROW_DIV  */
        0xFFF2F2F2u, /* MC_WHITE    */
        0xFF8C8C8Cu, /* MC_ICON_OFF */
        0xFFB0B0B0u, /* MC_SUB_OFF  */
        0xFF484848u, /* MC_BTN_BD   */
    };
    static const uint32_t red[25] = {
        0xFF700008u, 0xFF660008u, 0xFF5E0006u, 0xFF700008u, 0xFF680008u, 0xFF5A0006u,
        0xFF380004u, 0xFF340004u, 0xFF300003u, 0xFF380004u, 0xFF340004u, 0xFF2E0003u,
        0xFF98000Cu, 0xFF8C000Cu, 0xFF84000Au, 0xFF98000Cu, 0xFF90000Cu, 0xFF80000Au,
        0xFF000000u, /* MC_BLACK    */
        0xFF160404u, /* MC_ROW_BG   */
        0xFF080000u, /* MC_ROW_DIV  */
        0xFFFF6858u, /* MC_WHITE    */
        0xFF782820u, /* MC_ICON_OFF */
        0xFFA03830u, /* MC_SUB_OFF  */
        0xFF48100Cu, /* MC_BTN_BD   */
    };
    const uint32_t * p = night_red ? red : norm;
    for (int i = 0; i < 25; i++)
        bmp_set_palette_rgba((uint8_t)(MC_TAB0 + i), p[i]);
}

static int mui_ci_has(const char * s, const char * sub)
{
    if (!s || !sub) return 0;
    for ( ; *s; s++)
    {
        const char * a = s;
        const char * b = sub;
        while (*a && *b)
        {
            char ca = (*a >= 'A' && *a <= 'Z') ? (*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? (*b + 32) : *b;
            if (ca != cb) break;
            a++; b++;
        }
        if (!*b) return 1;
    }
    return 0;
}

/* 0=Red (Shoot/Movie/RAW), 1=Magenta (Focus/Overlay), 2=Blue (Audio/Display/Film/Play),
 * 3=Gold (Prefs/Config), 4=Orange (Modules/Modified), 5=Green (MyMenu/Debug/Help/Gyro) */
static int mui_canon_tab_group(const char * name)
{
    if (mui_ci_has(name, "shoot") || mui_ci_has(name, "expo") || mui_ci_has(name, "movie") ||
        mui_ci_has(name, "raw") || mui_ci_has(name, "open gate") || mui_ci_has(name, "ogate"))
        return 0;
    if (mui_ci_has(name, "focus") || mui_ci_has(name, "overlay"))
        return 1;
    if (mui_ci_has(name, "audio") || mui_ci_has(name, "display") || mui_ci_has(name, "film") ||
        mui_ci_has(name, "live") || mui_ci_has(name, "play"))
        return 2;
    if (mui_ci_has(name, "pref") || mui_ci_has(name, "config"))
        return 3;
    if (mui_ci_has(name, "mod"))
        return 4;
    return 5;
}

/* Authentic Canon EOS R8 icons from local ML/FONTS/CANON40.RBF when present,
 * falling back to solid geometric silhouettes otherwise. */
static void mui_canon_draw_icon(int cx, int cy, const char * name, int fg, int bg)
{
    uint32_t cf = mui_canon_font_spec();
    if (cf)
    {
        unsigned char glyph = MC_ICO_MYMENU;
        if (mui_ci_has(name, "movie") || mui_ci_has(name, "open gate") || mui_ci_has(name, "ogate"))
            glyph = MC_ICO_MOVIE;
        else if (mui_ci_has(name, "raw"))
            glyph = MC_ICO_RAW;
        else if (mui_ci_has(name, "expo"))
            glyph = MC_ICO_EXPO;
        else if (mui_ci_has(name, "shoot"))
            glyph = MC_ICO_SHOOT;
        else if (mui_ci_has(name, "overlay"))
            glyph = MC_ICO_OVERLAY;
        else if (mui_ci_has(name, "focus"))
            glyph = MC_ICO_AF;
        else if (mui_ci_has(name, "audio"))
            glyph = MC_ICO_AUDIO;
        else if (mui_ci_has(name, "film"))
            glyph = MC_ICO_FILM;
        else if (mui_ci_has(name, "play"))
            glyph = MC_ICO_PLAY;
        else if (mui_ci_has(name, "display") || mui_ci_has(name, "live"))
            glyph = MC_ICO_DISPLAY;
        else if (mui_ci_has(name, "pref") || mui_ci_has(name, "config"))
            glyph = MC_ICO_SETUP;
        else if (mui_ci_has(name, "modified"))
            glyph = MC_ICO_MODIFIED;
        else if (mui_ci_has(name, "mod"))
            glyph = MC_ICO_CFN;
        else if (mui_ci_has(name, "gyro"))
            glyph = MC_ICO_GYRO;
        else if (mui_ci_has(name, "help"))
            glyph = MC_ICO_HELP;
        else if (mui_ci_has(name, "debug"))
            glyph = MC_ICO_DEBUG;

        char s[2] = { (char)glyph, 0 };
        int fi = FONT(cf, fg, NO_BG_ERASE);
        int gw = bmp_string_width(fi, s);
        int gh = fontspec_font(cf)->height;
        bmp_printf(fi, cx - gw / 2, cy - gh / 2, "%s", s);
        return;
    }

    if (mui_ci_has(name, "movie") || mui_ci_has(name, "raw") || mui_ci_has(name, "open gate") || mui_ci_has(name, "ogate"))
    {
        /* Big Canon cine camera: body + 2 top reels + lens cone */
        bmp_fill(fg, cx - 16, cy - 3, 22, 14);
        fill_circle(cx - 10, cy - 8, 4, fg);
        fill_circle(cx + 0, cy - 8, 4, fg);
        bmp_fill(fg, cx + 6, cy + 1, 3, 6);
        bmp_fill(fg, cx + 9, cy - 1, 3, 10);
        bmp_fill(fg, cx + 12, cy - 3, 4, 14);
    }
    else if (mui_ci_has(name, "expo"))
    {
        /* Bold +/- exposure compensation square */
        bmp_fill(fg, cx - 14, cy - 11, 28, 22);
        /* Top-left triangle cutout -> clean diagonal split */
        for (int i = 0; i < 20; i++)
            bmp_fill(bg, cx - 12, cy - 9 + i, MAX(0, 22 - i), 1);
        /* '+' in top-left (fg on bg) */
        bmp_fill(fg, cx - 10, cy - 6, 8, 2);
        bmp_fill(fg, cx - 7, cy - 9, 2, 8);
        /* '-' in bottom-right (bg on fg) */
        bmp_fill(bg, cx + 2, cy + 5, 9, 2);
    }
    else if (mui_ci_has(name, "shoot"))
    {
        /* Big Canon still camera body (UG-04_s0160.png, ~36x22 px) */
        bmp_fill(fg, cx - 18, cy - 6, 36, 19);
        bmp_fill(fg, cx - 8, cy - 12, 16, 6);
        bmp_fill(bg, cx - 15, cy - 9, 4, 2);
        fill_circle(cx, cy + 3, 7, bg);
        fill_circle(cx, cy + 3, 3, fg);
    }
    else if (mui_ci_has(name, "overlay"))
    {
        /* Viewfinder crop brackets + center cross */
        bmp_fill(fg, cx - 15, cy - 10, 8, 3);
        bmp_fill(fg, cx - 15, cy - 10, 3, 7);
        bmp_fill(fg, cx + 7, cy - 10, 8, 3);
        bmp_fill(fg, cx + 12, cy - 10, 3, 7);
        bmp_fill(fg, cx - 15, cy + 7, 8, 3);
        bmp_fill(fg, cx - 15, cy + 3, 3, 7);
        bmp_fill(fg, cx + 7, cy + 7, 8, 3);
        bmp_fill(fg, cx + 12, cy + 3, 3, 7);
        bmp_fill(fg, cx - 5, cy - 1, 10, 2);
        bmp_fill(fg, cx - 1, cy - 5, 2, 10);
    }
    else if (mui_ci_has(name, "focus"))
    {
        /* Bold 24 px Canon "AF" glyph (UG-04_s0160.png, thick 3 px strokes) */
        /* A */
        draw_line(cx - 17, cy + 11, cx - 10, cy - 11, fg);
        draw_line(cx - 16, cy + 11, cx - 9, cy - 11, fg);
        draw_line(cx - 15, cy + 11, cx - 8, cy - 11, fg);
        draw_line(cx - 2, cy + 11, cx - 8, cy - 11, fg);
        draw_line(cx - 1, cy + 11, cx - 7, cy - 11, fg);
        draw_line(cx - 0, cy + 11, cx - 6, cy - 11, fg);
        bmp_fill(fg, cx - 14, cy + 2, 11, 3);
        /* F */
        bmp_fill(fg, cx + 3, cy - 11, 3, 23);
        bmp_fill(fg, cx + 3, cy - 11, 14, 3);
        bmp_fill(fg, cx + 3, cy - 1, 11, 3);
    }
    else if (mui_ci_has(name, "audio"))
    {
        /* Speaker + 2 clean wave bars */
        bmp_fill(fg, cx - 15, cy - 5, 7, 10);
        bmp_fill(fg, cx - 8, cy - 7, 3, 14);
        bmp_fill(fg, cx - 5, cy - 9, 3, 18);
        bmp_fill(fg, cx - 2, cy - 12, 3, 24);
        bmp_fill(fg, cx + 5, cy - 6, 3, 12);
        bmp_fill(fg, cx + 11, cy - 10, 3, 20);
    }
    else if (mui_ci_has(name, "film"))
    {
        /* 35mm filmstrip frame with sprocket holes */
        bmp_fill(fg, cx - 16, cy - 11, 32, 22);
        bmp_fill(bg, cx - 12, cy - 7, 24, 14);
        for (int i = 0; i < 4; i++)
        {
            int sx = cx - 12 + i * 7;
            bmp_fill(bg, sx, cy - 10, 4, 2);
            bmp_fill(bg, sx, cy + 8, 4, 2);
        }
        bmp_fill(fg, cx - 4, cy - 3, 8, 6);
    }
    else if (mui_ci_has(name, "display") || mui_ci_has(name, "live") || mui_ci_has(name, "play"))
    {
        /* Big Canon Play frame (UG-04_s0160.png, ~34x22 px) */
        bmp_fill(fg, cx - 17, cy - 11, 34, 22);
        bmp_fill(bg, cx - 14, cy - 8, 28, 16);
        for (int i = 0; i <= 7; i++)
            bmp_fill(fg, cx - 5 + i, cy - (7 - i), 1, 2 * (7 - i) + 1);
    }
    else if (mui_ci_has(name, "pref") || mui_ci_has(name, "config"))
    {
        /* Big Canon Set-up wrench (UG-08_s0100.png, ~26 px tall) */
        bmp_fill(fg, cx - 4, cy - 1, 8, 14);
        fill_circle(cx, cy - 5, 8, fg);
        bmp_fill(bg, cx - 3, cy - 13, 6, 8);
        fill_circle(cx, cy + 12, 3, fg);
    }
    else if (mui_ci_has(name, "modified"))
    {
        /* 3 horizontal equalizer sliders (distinct from C.Fn Modules icon) */
        bmp_fill(fg, cx - 15, cy - 9, 30, 3);
        bmp_fill(fg, cx - 8, cy - 12, 6, 9);
        bmp_fill(fg, cx - 15, cy - 1, 30, 3);
        bmp_fill(fg, cx + 4, cy - 4, 6, 9);
        bmp_fill(fg, cx - 15, cy + 7, 30, 3);
        bmp_fill(fg, cx - 4, cy + 4, 6, 9);
    }
    else if (mui_ci_has(name, "mod"))
    {
        /* Big Canon C.Fn camera with bottom tick marks (CFn_UG-09_s0080.png) */
        bmp_fill(fg, cx - 14, cy - 7, 28, 13);
        bmp_fill(fg, cx - 6, cy - 12, 12, 5);
        fill_circle(cx, cy - 1, 4, bg);
        bmp_fill(fg, cx - 13, cy + 8, 3, 5);
        bmp_fill(fg, cx - 7, cy + 8, 2, 3);
        bmp_fill(fg, cx - 1, cy + 8, 3, 5);
        bmp_fill(fg, cx + 5, cy + 8, 2, 3);
        bmp_fill(fg, cx + 10, cy + 8, 3, 5);
    }
    else if (mui_ci_has(name, "gyro"))
    {
        /* Circular horizon / gyro level */
        draw_circle(cx, cy, 11, fg);
        draw_circle(cx, cy, 10, fg);
        bmp_fill(fg, cx - 16, cy - 1, 32, 2);
        fill_circle(cx, cy, 3, fg);
    }
    else if (mui_ci_has(name, "help"))
    {
        /* Bold '?' inside ring */
        draw_circle(cx, cy, 11, fg);
        draw_circle(cx, cy, 10, fg);
        int fq = FONT(FONT_MED_LARGE, fg, bg);
        bmp_printf(fq, cx - bmp_string_width(fq, "?") / 2, cy - (int)fontspec_font(FONT_MED_LARGE)->height / 2, "?");
    }
    else
    {
        /* Big crisp 5-point Canon MyMenu Star (UG-04_s0160.png, ~26x24 px) */
        static const int8_t star_hw[22] = {
            1, 1, 2, 2, 3, 3, 4, 13, 12, 10, 8, 7, 6, 7, 8, 8, 9, 7, 5, 4, 2, 1
        };
        for (int r = 0; r < 22; r++)
        {
            int y = cy - 11 + r;
            if (r >= 15)
            {
                int leg = MAX(1, 9 - (r - 15) * 2);
                int gap = 2 + (r - 15);
                bmp_fill(fg, cx - gap - leg, y, leg, 1);
                bmp_fill(fg, cx + gap, y, leg, 1);
            }
            else
            {
                bmp_fill(fg, cx - star_hw[r], y, 2 * star_hw[r] + 1, 1);
            }
        }
    }
}

static void mui_canon_draw_cap_row(int ry, int cap_col)
{
    /* Exact EOS R8 selected row: 38 px left/right solid end-caps + 3 px top/bottom frame + pure black interior */
    bmp_fill(cap_col, 0, ry, MC_CAP_W, MC_ROW_BODY);
    bmp_fill(cap_col, 720 - MC_CAP_W, ry, MC_CAP_W, MC_ROW_BODY);
    bmp_fill(cap_col, MC_CAP_W, ry, 720 - 2 * MC_CAP_W, 3);
    bmp_fill(cap_col, MC_CAP_W, ry + MC_ROW_BODY - 3, 720 - 2 * MC_CAP_W, 3);
    bmp_fill(MC_BLACK, MC_CAP_W, ry + 3, 720 - 2 * MC_CAP_W, MC_ROW_BODY - 6);
}

/* Authentic Canon EOS R8 full-width 7-row choice picker (replaces floating popup) */
static void mui_draw_choices_canon(struct menu_entry * entry, int sub_col, int cap_col, struct mui_hitmap * hm)
{
    (void)sub_col;
    uint32_t cf = mui_canon_font_spec();
    uint32_t row_font = cf ? cf : FONT_LARGE;
    int lo = entry->min;
    int hi = entry->max;
    int sel = SELECTED_INDEX(entry) + lo;

    if (hi - lo > MC_ROWS - 1)
    {
        lo = COERCE(sel - MC_ROWS / 2, lo, hi - (MC_ROWS - 1));
        hi = lo + MC_ROWS - 1;
    }

    /* Sub-page strip shows entry title + scroll arrows + borderless Done */
    char buf[MENU_MAX_NAME_LEN + 8];
    uint32_t hdr_font = cf ? cf : FONT_MED_LARGE;
    int ft = FONT(hdr_font, MC_WHITE, MC_BLACK);
    int th = fontspec_font(hdr_font)->height;
    mui_clip(buf, sizeof(buf), ft, entry->name, 520);
    bmp_printf(ft, 50, MC_SUB_Y + (MC_SUB_H - th) / 2, "%s", buf);

    if (lo > entry->min) mui_tri(586, MC_SUB_Y + 18, -1, MC_SUB_OFF);
    if (hi < entry->max) mui_tri(614, MC_SUB_Y + 18, 1, MC_SUB_OFF);

    int fnt_bk = FONT(FONT_MED, MC_SUB_OFF, MC_BLACK);
    int bk_w = bmp_string_width(fnt_bk, "Done");
    bmp_printf(fnt_bk, 708 - bk_w, MC_SUB_Y + (MC_SUB_H - (int)font_med.height) / 2, "Done");
    hm->back_r = (struct mui_rect) { 640, MC_SUB_Y, 80, MC_SUB_H };

    hm->panel = 1;
    hm->pan = (struct mui_rect) { 0, MC_LIST_Y, 720, MC_ROWS * MC_ROW_H };
    hm->nopt = 0;
    hm->opt_h = MC_ROW_H;

    int oh_font = fontspec_font(row_font)->height;
    for (int r = 0; r < MC_ROWS; r++)
    {
        int ry = MC_LIST_Y + r * MC_ROW_H;
        bmp_fill(MC_ROW_DIV, 0, ry + MC_ROW_BODY, 720, 2);
        int i = lo + r;
        if (i > hi)
        {
            bmp_fill(MC_ROW_BG, 0, ry, 720, MC_ROW_BODY);
            continue;
        }
        int is_sel = (i == sel);
        int bg = is_sel ? MC_BLACK : MC_ROW_BG;
        if (is_sel)
            mui_canon_draw_cap_row(ry, cap_col);
        else
            bmp_fill(MC_ROW_BG, 0, ry, 720, MC_ROW_BODY);

        int fnt = FONT(row_font, MC_WHITE, bg);
        mui_clip(buf, sizeof(buf), fnt, pickbox_string(entry, i), MC_RIGHT_EDGE - 50);
        bmp_printf(fnt, 50, ry + (MC_ROW_BODY - oh_font) / 2, "%s", buf);

        if (hm->nopt < COUNT(hm->opt_v))
        {
            hm->opt_v[hm->nopt] = i;
            hm->opt_y[hm->nopt] = ry;
            hm->nopt++;
        }
    }
}

static void mui_canon_pm_button(int x, int y, int w, int h, int plus, int acc)
{
    bmp_fill(acc, x, y, w, h);
    int cx = x + w / 2, cy = y + h / 2;
    bmp_fill(MC_WHITE, cx - 8, cy - 1, 16, 3);
    if (plus)
        bmp_fill(MC_WHITE, cx - 1, cy - 8, 3, 16);
}

static void mui_canon_footer_line(int color, int y, const char * msg, int maxw)
{
    char buf[MENU_MAX_HELP_LEN + 4];
    int fnt = FONT(FONT_MED, color, MC_BLACK);
    snprintf(buf, sizeof(buf), "%s", msg);
    if (bmp_string_width(fnt, buf) > maxw + 40)
        mui_clip(buf, sizeof(buf), fnt, msg, maxw);
    if (bmp_string_width(fnt, buf) > maxw)
        fnt |= FONT_ALIGN_JUSTIFIED | FONT_TEXT_WIDTH(maxw);
    bmp_printf(fnt, 16, y, "%s", buf);
}

static int mui_display_canon(struct menu * root, struct menu * submenu, struct menu * menu, struct mui_hitmap * hm)
{
    int night_red = (menu_colors == 3);
    mui_set_canon_palette(night_red);

    struct menu * top = get_selected_toplevel_menu();
    int grp = mui_canon_tab_group(top ? top->name : menu->name);
    int tab_col = MC_TAB0 + grp;
    int sub_col = MC_SUB0 + grp;
    int cap_col = MC_CAP0 + grp;

    /* Align choice panel palette with pure-black Canon look + active tab cap color. */
    bmp_set_palette_rgba(MUI_ACCENT, indexed2rgb(cap_col));
    bmp_set_palette_rgba(MUI_SEL_VALUE, indexed2rgb(cap_col));
    bmp_set_palette_rgba(MUI_PANEL, indexed2rgb(MC_BLACK));
    bmp_set_palette_rgba(MUI_SEL, indexed2rgb(MC_ROW_BG));
    bmp_set_palette_rgba(MUI_SEL_TEXT, indexed2rgb(MC_WHITE));
    bmp_set_palette_rgba(MUI_TEXT, indexed2rgb(MC_WHITE));
    bmp_set_palette_rgba(MUI_MUTED, indexed2rgb(MC_ICON_OFF));

    /* Collect visible top-level tabs */
    struct menu * tabs[24];
    int total_tabs = 0, sel_idx = 0;
    for (struct menu * m = root; m && total_tabs < COUNT(tabs); m = m->next)
    {
        if (!mui_tab_listed(m)) continue;
        if (m->selected || m == top) sel_idx = total_tabs;
        tabs[total_tabs++] = m;
    }

    /* Full pure-black canvas */
    bmp_fill(MC_BLACK, 0, 0, 720, 480);

    /* Zone 1: Top Category Icon Bar (y = 0..47, up to 7 tabs x 102 px) */
    int vis = MIN(total_tabs, 7);
    int win_start = (total_tabs > vis) ? COERCE(sel_idx - vis / 2, 0, total_tabs - vis) : 0;
    hm->has_tab_prev = (win_start > 0);
    hm->has_tab_next = (win_start + vis < total_tabs);
    if (hm->has_tab_prev)
    {
        mui_chev(2, 18, 5, 2, -1, MC_ICON_OFF);
        hm->tab_prev_r = (struct mui_rect) { 0, 0, 24, MC_TOP_H };
    }
    if (hm->has_tab_next)
    {
        mui_chev(710, 18, 5, 2, 1, MC_ICON_OFF);
        hm->tab_next_r = (struct mui_rect) { 696, 0, 24, MC_TOP_H };
    }

    hm->ntabs = 0;
    for (int i = 0; i < vis; i++)
    {
        struct menu * m = tabs[win_start + i];
        int tx = 3 + i * 102;
        int fx = (i == 0) ? 0 : tx;
        int fw = (i == 0) ? 105 : (i == vis - 1 && win_start + vis == total_tabs) ? (720 - tx) : 102;
        int is_sel = (m == top);
        int bg = is_sel ? tab_col : MC_BLACK;
        int fg = is_sel ? MC_WHITE : MC_ICON_OFF;
        if (is_sel)
            bmp_fill(tab_col, fx, 0, fw, MC_TOP_H);

        mui_canon_draw_icon(tx + 51, 24, m->name, fg, bg);

        if (hm->ntabs < COUNT(hm->tab_m))
        {
            hm->tab_m[hm->ntabs] = m;
            hm->ctab_r[hm->ntabs] = (struct mui_rect) { fx, 0, fw, MC_TOP_H };
            hm->ntabs++;
        }
    }

    /* Full-width 4 px signature Canon accent bar (y = 48..51) */
    bmp_fill(tab_col, 0, MC_BAR_Y, 720, 4);

    /* Compute page metrics (7 rows per page, matching EOS R8) */
    int count = get_menu_visible_count(menu);
    int pos = get_menu_selected_pos(menu);
    int total_pages = MAX(1, (count + MC_ROWS - 1) / MC_ROWS);
    int cur_page = (pos > 0) ? ((pos - 1) / MC_ROWS) : 0;
    cur_page = COERCE(cur_page, 0, total_pages - 1);
    int first = cur_page * MC_ROWS;
    menu->scroll_pos = first;

    /* Collect up to 7 visible entries for the current page */
    struct menu_entry * page_e[MC_ROWS];
    memset(page_e, 0, sizeof(page_e));
    int skipped = 0, got = 0;
    struct menu_entry * sel_entry = 0;
    for (struct menu_entry * entry = menu->children; entry && got < MC_ROWS; entry = entry->next)
    {
        if (!is_visible(entry)) continue;
        if (skipped < first) { skipped++; continue; }
        page_e[got++] = entry;
        if (entry->selected) sel_entry = entry;
    }

    /* Authentic full-width Canon choice picker replaces sub-page & 7-row list */
    if (edit_mode && sel_entry && CAN_HAVE_PICKBOX(sel_entry))
    {
        mui_draw_choices_canon(sel_entry, sub_col, cap_col, hm);
        MUI_SET_FAST(0);
#if !defined(CONFIG_R8)
        if (mui_boot_state == 1)
        {
            FIO_RemoveFile(MUI_PND);
            mui_boot_state = 2;
        }
#else
        mui_boot_state = 2;
#endif
        hm->canon = 1;
        hm->row_x0 = 0;
        hm->row_x1 = 720;
        hm->row_h = MC_ROW_H;
        hm->sw_hit_x = 720;
        hm->sub_x = 656;
        hm->valid = 1;
        mui_hm = *hm;
        mui_last_frame = 1;
        return 1;
    }

    /* Zone 2: Sub-page number strip (y = 52..95, pure black, 70 px spacing) */
    uint32_t cf = mui_canon_font_spec();
    uint32_t row_font = cf ? cf : FONT_LARGE;
    int max_pvis = (submenu_level > 0 || edit_mode) ? 7 : 10;
    int pvis = MIN(total_pages, max_pvis);
    int pstart = (total_pages > pvis) ? COERCE(cur_page - pvis / 2, 0, total_pages - pvis) : 0;
    hm->npages = 0;
    hm->cur_page = cur_page;
    hm->total_pages = total_pages;
    for (int k = 0; k < pvis; k++)
    {
        int p = pstart + k;
        int px = k * MC_PAGE_W;
        int is_cur = (p == cur_page);
        if (is_cur)
            bmp_fill(sub_col, px, MC_SUB_Y, MC_PAGE_W, MC_SUB_H);

        char pstr[8];
        int pnum = p + 1;
        uint32_t pf = cf ? cf : FONT_MED_LARGE;
        if (cf)
        {
            if (pnum >= 10)
            {
                pstr[0] = (char)(MC_GLYPH_DIG0 + (pnum / 10) % 10);
                pstr[1] = (char)(MC_GLYPH_DIG0 + (pnum % 10));
                pstr[2] = 0;
            }
            else
            {
                pstr[0] = (char)(MC_GLYPH_DIG0 + pnum);
                pstr[1] = 0;
            }
        }
        else
        {
            snprintf(pstr, sizeof(pstr), "%d", pnum);
        }
        int fp = FONT(pf, is_cur ? MC_WHITE : MC_SUB_OFF, is_cur ? sub_col : MC_BLACK);
        int ph = fontspec_font(pf)->height;
        bmp_printf(fp, px + (MC_PAGE_W - bmp_string_width(fp, pstr)) / 2, MC_SUB_Y + (MC_SUB_H - ph) / 2, "%s", pstr);
        if (hm->npages < COUNT(hm->page_idx))
        {
            hm->page_idx[hm->npages] = p;
            hm->page_r[hm->npages] = (struct mui_rect) { px, MC_SUB_Y, MC_PAGE_W, MC_SUB_H + 2 };
            hm->npages++;
        }
    }

    /* Show Back/Done + submenu title ONLY inside submenus or edit mode (matches Canon top level). */
    hm->back_r = (struct mui_rect) { 0, 0, 0, 0 };
    hm->info_r = (struct mui_rect) { 0, 0, 0, 0 };
    if (submenu_level > 0 || edit_mode)
    {
        const char * back_lbl = edit_mode ? "Done" : "Back";
        int fnt_bk = FONT(FONT_MED, MC_SUB_OFF, MC_BLACK);
        int bk_w = bmp_string_width(fnt_bk, back_lbl);
        bmp_printf(fnt_bk, 708 - bk_w, MC_SUB_Y + (MC_SUB_H - (int)font_med.height) / 2, "%s", back_lbl);
        hm->back_r = (struct mui_rect) { 640, MC_SUB_Y, 80, MC_SUB_H };

        int title_l = pvis * MC_PAGE_W + 10;
        if (submenu && title_l < 626)
        {
            char hbuf[64];
            int fnt_t = FONT(FONT_MED, MC_ICON_OFF, MC_BLACK);
            mui_clip(hbuf, sizeof(hbuf), fnt_t, submenu->name, MIN(140, 634 - title_l));
            int tw = bmp_string_width(fnt_t, hbuf);
            bmp_printf(fnt_t, 634 - tw, MC_SUB_Y + (MC_SUB_H - (int)font_med.height) / 2, "%s", hbuf);
            hm->info_r = (struct mui_rect) { 500, MC_SUB_Y, 138, MC_SUB_H };
        }
    }

    /* Zone 3: Signature Canon 7-row list box (y = 112..475, 7 x 52 px) */
    static struct menu_display_info info;
    char help1[MENU_MAX_HELP_LEN] = "";
    char warning[MENU_MAX_WARNING_LEN] = "";
    int warning_level = MENU_WARN_NONE;
    sel_entry = 0;

    hm->nrows = 0;
    for (int r = 0; r < MC_ROWS; r++)
    {
        int ry = MC_LIST_Y + r * MC_ROW_H;
        bmp_fill(MC_ROW_DIV, 0, ry + MC_ROW_BODY, 720, 2);

        struct menu_entry * entry = page_e[r];
        if (!entry)
        {
            /* Keep Canon's symmetrical 7-row dark block */
            bmp_fill(MC_ROW_BG, 0, ry, 720, MC_ROW_BODY);
            continue;
        }

        int cd = mui_entry_info(menu, entry, &info, 0, ry);
        if (cd == CUSTOM_DRAW_DO_NOT_DRAW)
            menu_redraw_cancel = 1;

        int sel = entry->selected;
        int bad = info.warning_level == MENU_WARN_NOT_WORKING;
        int row_bg = sel ? MC_BLACK : MC_ROW_BG;
        int flags = 0;

        if (sel)
        {
            mui_canon_draw_cap_row(ry, cap_col);
            sel_entry = entry;
            char dummy_h2[MENU_MAX_HELP_LEN];
            mui_footer_info(entry, &info, help1, dummy_h2, warning, &warning_level);
        }
        else
        {
            bmp_fill(MC_ROW_BG, 0, ry, 720, MC_ROW_BODY);
        }

        int has_sub = entry->children || entry->icon_type == IT_SUBMENU;
        if (has_sub)
            flags |= 2;

        int editing = sel && edit_mode;
        int offish = mui_offish(entry);
        int is_bool = IS_BOOL(entry) && offish && entry->icon_type != IT_DICE && entry->icon_type != IT_ACTION;

        char val[MENU_MAX_VALUE_LEN + MENU_MAX_RINFO_LEN + 8];
        snprintf(val, sizeof(val), "%s", info.value);
        if (!val[0] && is_bool)
            snprintf(val, sizeof(val), "%s", info.enabled ? "ON" : "OFF");
        if (info.rinfo[0])
            STR_APPEND(val, "%s%s", val[0] ? "  " : "", info.rinfo);

        /* Subtle interior submenu triangle ONLY when entry has both value and submenu */
        int right_lim = MC_RIGHT_EDGE;
        if (has_sub && val[0])
        {
            int tx = 668, ty = ry + 25;
            for (int k = 0; k < 5; k++)
                bmp_fill(sel ? MC_WHITE : MC_ICON_OFF, tx - 5 + k, ty - (4 - k), 1, 2 * (4 - k) + 1);
            right_lim = 656;
        }

        int nfg = bad ? MC_ICON_OFF : MC_WHITE;
        int fnt_n = FONT(row_font, nfg, row_bg);
        int nh = fontspec_font(row_font)->height;
        int val_drawn = 0;

        if (editing && !CAN_HAVE_PICKBOX(entry))
        {
            int bw = 38, bh = 32;
            hm->pm = 1;
            hm->minus = (struct mui_rect) { right_lim - 2 * bw - 4, ry + 9, bw, bh };
            hm->plus  = (struct mui_rect) { right_lim - bw, ry + 9, bw, bh };
            mui_canon_pm_button(hm->minus.x, hm->minus.y, bw, bh, 0, cap_col);
            mui_canon_pm_button(hm->plus.x, hm->plus.y, bw, bh, 1, cap_col);

            int val_max_r = right_lim - 2 * bw - 16;
            if (val[0])
            {
                char vbuf[MENU_MAX_VALUE_LEN + 16];
                uint32_t vfont_id = row_font;
                int fnt_v = FONT(vfont_id, MC_WHITE, cap_col);
                if (bmp_string_width(fnt_v, val) > 180)
                {
                    vfont_id = FONT_MED_LARGE;
                    fnt_v = FONT(vfont_id, MC_WHITE, cap_col);
                }
                mui_clip(vbuf, sizeof(vbuf), fnt_v, val, 180);
                int vw = bmp_string_width(fnt_v, vbuf);
                int vh = fontspec_font(vfont_id)->height;
                int vy = ry + (MC_ROW_BODY - vh) / 2;
                int px = val_max_r - vw - 14;
                bmp_fill(cap_col, px, vy - 2, vw + 14, vh + 4);
                bmp_printf(fnt_v, px + 7, vy, "%s", vbuf);
                val_max_r = px - 12;
            }
            char nbuf[MENU_MAX_NAME_LEN + 8];
            mui_clip(nbuf, sizeof(nbuf), fnt_n, info.name, MAX(80, val_max_r - 50));
            bmp_printf(fnt_n, 50, ry + (MC_ROW_BODY - nh) / 2, "%s", nbuf);
            val_drawn = 1;
        }
        else if (val[0])
        {
            char vbuf[MENU_MAX_VALUE_LEN + 16];
            uint32_t vfont_id = row_font;
            int vfg = bad ? MC_ICON_OFF : (info.enabled || !offish || sel) ? MC_WHITE : MC_SUB_OFF;
            int fnt_v = FONT(vfont_id, vfg, row_bg);
            int max_vw = right_lim - MC_VAL_X;
            if (bmp_string_width(fnt_v, val) > max_vw)
            {
                vfont_id = FONT_MED_LARGE;
                fnt_v = FONT(vfont_id, vfg, row_bg);
            }
            mui_clip(vbuf, sizeof(vbuf), fnt_v, val, max_vw);
            int vw = bmp_string_width(fnt_v, vbuf);
            int vh = fontspec_font(vfont_id)->height;
            int vy = ry + (MC_ROW_BODY - vh) / 2;

            int raw_nw = bmp_string_width(fnt_n, info.name);
            if (50 + raw_nw <= MC_VAL_X - 14)
            {
                /* Authentic Canon EOS R8: left-aligned value at fixed column MC_VAL_X = 414 */
                bmp_printf(fnt_n, 50, ry + (MC_ROW_BODY - nh) / 2, "%s", info.name);
                bmp_printf(fnt_v, MC_VAL_X, vy, "%s", vbuf);
            }
            else
            {
                /* Long label: right-align value to right_lim and clip label to avoid overlap */
                char nbuf[MENU_MAX_NAME_LEN + 8];
                mui_clip(nbuf, sizeof(nbuf), fnt_n, info.name, MAX(80, right_lim - vw - 16 - 50));
                bmp_printf(fnt_n, 50, ry + (MC_ROW_BODY - nh) / 2, "%s", nbuf);
                bmp_printf(fnt_v, right_lim - vw, vy, "%s", vbuf);
            }
            val_drawn = 1;
        }

        if (!val_drawn)
        {
            char nbuf[MENU_MAX_NAME_LEN + 8];
            mui_clip(nbuf, sizeof(nbuf), fnt_n, info.name, MAX(80, right_lim - 50));
            bmp_printf(fnt_n, 50, ry + (MC_ROW_BODY - nh) / 2, "%s", nbuf);
        }

        if (hm->nrows < COUNT(hm->row_e))
        {
            hm->row_e[hm->nrows] = entry;
            hm->row_y[hm->nrows] = ry;
            hm->row_flags[hm->nrows] = flags;
            hm->nrows++;
        }
    }

    if (!got)
    {
        int fnt = FONT(row_font, MC_ICON_OFF, MC_ROW_BG);
        bmp_printf(fnt, 50, MC_LIST_Y + (MC_ROW_BODY - (int)fontspec_font(row_font)->height) / 2, "%s", "(empty)");
    }

    /* Warning-only overlay over the bottom row (52 px rows fill y=112..475) */
    if (sel_entry && warning[0])
    {
        bmp_fill(MC_BLACK, 0, MC_FOOT_Y, 720, 480 - MC_FOOT_Y);
        bmp_fill(warning_level == MENU_WARN_INFO ? cap_col : MUI_WARN, 0, MC_FOOT_Y, 720, 2);
        mui_canon_footer_line(warning_level == MENU_WARN_INFO ? cap_col : MUI_WARN, MC_FOOT_Y + 6, warning, 688);
    }

    MUI_SET_FAST(0);
#if !defined(CONFIG_R8)
    if (mui_boot_state == 1)
    {
        FIO_RemoveFile(MUI_PND);
        mui_boot_state = 2;
    }
#else
    mui_boot_state = 2;
#endif
    hm->canon = 1;
    hm->row_x0 = 0;
    hm->row_x1 = 720;
    hm->row_h = MC_ROW_H;
    hm->sw_hit_x = 720;
    hm->sub_x = 656;
    hm->valid = 1;
    mui_hm = *hm;
    mui_last_frame = 1;
    return 1;
}

/* draws the whole menu; 0 = not drawn (caller draws Classic) */
static int mui_display(struct menu * root, struct menu * submenu)
{
    mui_last_frame = 0;
    /* mui_hm stays valid while this frame is drawn (taps meanwhile use the last one); menu.c clears it when Classic
     * draws instead */

#if !defined(CONFIG_R8)
    if (mui_boot_state == 0)
    {
        uint32_t sz;
        if (FIO_GetFileSize(MUI_PND, &sz) == 0)
        {
            /* the first Sidebar / Touch frame of the previous power-on never finished */
            FIO_RemoveFile(MUI_PND);
            menu_style = 0;
            mui_boot_state = 2;
            NotifyBox(6000, "The new menu stopped last time.\nBack to Classic (Prefs > Menu style).");
            return 0;
        }
        FILE * f = FIO_CreateFile(MUI_PND);
        if (f) { FIO_WriteFile(f, "ui", 2); FIO_CloseFile(f); }
        mui_boot_state = 1;
    }
#else
    /* Avoid SD card FIO inside EOS R8's SensorDriverState boot window (CRASH13). */
    mui_boot_state = 2;
#endif

    struct menu * menu = submenu ? submenu : get_selected_toplevel_menu();
    if (!menu)
        return 0;

    static struct menu_display_info info;
    struct menu_entry * selected = get_selected_menu_entry(menu);

    /* entries that draw a whole page of their own (task list, memory map): Classic draws those */
    if (selected && is_visible(selected) && selected->update)
    {
        if (mui_entry_info(menu, selected, &info, 1, 100) == CUSTOM_DRAW_THIS_MENU)
        {
            bmp_fill(COLOR_BLACK, 0, 40, 720, 400);
            return 0;
        }
    }

    int c = COERCE(menu_colors, 0, MUI_NSCHEMES - 1);
    /* Always refresh palette slots: fsgui also writes slots 80..239 on EOS R8. */
    bmp_set_menu_ui_colors(mui_schemes[c]);
    mui_prev_colors = c;

    struct mui_hitmap * hm = &mui_hm_next;
    memset(hm, 0, sizeof(*hm));
    hm->edit = edit_mode;

    if (MUI_C)
        return mui_display_canon(root, submenu, menu, hm);

    int T = MUI_T;

    /* scroll stats (touch log): a frame of a drag or glide */
    int busy = MUI_SMOOTH && mui_scroll_busy();
    uint32_t t_us = (uint32_t) get_us_clock();

    /* background (Touch: header and footer are painted after the list and tabs, over rows scrolled under them) */
    if (T)
    {
        bmp_fill(MUI_BG, MUI_SB_W, MUI_HDR_H, 720 - MUI_SB_W, MUI_FOOT_Y - MUI_HDR_H);
    }
    else
    {
        bmp_fill(MUI_BG, MUI_SB_W, 0, 720 - MUI_SB_W, MUI_FOOT_Y);
        bmp_fill(MUI_BG, 0, MUI_FOOT_Y, 720, 480 - MUI_FOOT_Y);
        draw_line(0, MUI_FOOT_Y, 719, MUI_FOOT_Y, MUI_LINE);
    }

    uint32_t t_tabs = (uint32_t) get_us_clock();
    if (T)
        mui_draw_tabs_touch(root, submenu != 0, hm);
    else
        mui_draw_tabs(root, submenu != 0);
    t_tabs = (uint32_t) get_us_clock() - t_tabs;

    int count = get_menu_visible_count(menu);
    int pos = get_menu_selected_pos(menu);
    if (!T)
        mui_draw_header(menu, submenu, count, pos);

    /* scroll window (same field as Classic, so switching styles keeps the place) */
    int sp = menu->scroll_pos;
    sp = MAX(sp, pos - MUI_ROWS);
    sp = MIN(sp, pos - 1);
    if (count <= MUI_ROWS) sp = 0;
    sp = MAX(sp, 0);
    menu->scroll_pos = sp;

    /* where the list is drawn, in pixels: whole rows at sp, or (v5.115 smooth) wherever the finger / glide has it */
    int lmax = MAX(count - MUI_ROWS, 0) * MUI_ROW_H;
    int lpx = sp * MUI_ROW_H;
    if (MUI_SMOOTH)
    {
        struct mui_scroll * ls = &mui_ls;
        ls->unit = MUI_ROW_H;
        ls->max = lmax;
        if (ls->owner != menu)
        {
            ls->owner = menu;
            ls->anim = ls->drag = 0;
            ls->px = lpx;
        }
        else if (!ls->drag && !ls->anim && ls->px != lpx)
            mui_glide(ls, lpx, 150);                    /* keys moved the window: glide there */
        lpx = COERCE(mui_scroll_now(ls), 0, lmax);
    }
    int first = lpx / MUI_ROW_H;
    int list_bot = MUI_HDR_H + MUI_ROWS * MUI_ROW_H;

    /* footer data of the selected entry, kept while the static info buffers get reused */
    char help1[MENU_MAX_HELP_LEN] = "";
    char help2[MENU_MAX_HELP_LEN] = "";
    char warning[MENU_MAX_WARNING_LEN] = "";
    int warning_level = MENU_WARN_NONE;
    int sel_row_y = -1;
    struct menu_entry * sel_entry = 0;

    int y = MUI_HDR_H - lpx % MUI_ROW_H;
    int skipped = 0, drawn = 0;
    uint32_t t_rows = (uint32_t) get_us_clock();
    for (struct menu_entry * entry = menu->children; entry && y < list_bot && drawn < MUI_ROWS + 1; entry = entry->next)
    {
        if (!is_visible(entry)) continue;
        if (skipped < first) { skipped++; continue; }

        int cd = mui_entry_info(menu, entry, &info, 0, y);
        if (cd == CUSTOM_DRAW_DO_NOT_DRAW)
            menu_redraw_cancel = 1;

        int flags = mui_draw_row(entry, &info, y, hm);
        if (T && hm->nrows < COUNT(hm->row_e))
        {
            hm->row_e[hm->nrows] = entry;
            hm->row_y[hm->nrows] = y;
            hm->row_flags[hm->nrows] = flags;
            hm->nrows++;
        }

        if (entry->selected)
        {
            sel_entry = entry;
            sel_row_y = y;
            mui_footer_info(entry, &info, help1, help2, warning, &warning_level);
        }

        y += MUI_ROW_H;
        drawn++;
    }

    t_rows = (uint32_t) get_us_clock() - t_rows;
    if (!drawn)
    {
        int fnt = FONT(FONT_MED_LARGE, MUI_MUTED, MUI_BG);
        bmp_printf(fnt, MUI_LIST_X, MUI_HDR_H + 10, "%s", "(empty)");
    }

    if (!sel_entry && T)
    {
        /* the selection is outside the rows shown (list still gliding): its help in the footer all the same */
        struct menu_entry * e = get_selected_menu_entry(menu);
        if (e && is_visible(e))
        {
            mui_entry_info(menu, e, &info, 0, 0);
            sel_entry = e;
            mui_footer_info(e, &info, help1, help2, warning, &warning_level);
        }
    }

    if (T)
    {
        /* header and footer over the rows / tabs scrolled under them */
        bmp_fill(MUI_BG, 0, 0, 720, MUI_HDR_H);
        draw_line(0, MUI_HDR_H - 1, 719, MUI_HDR_H - 1, MUI_LINE);
        mui_draw_header(menu, submenu, count, pos);
        bmp_fill(MUI_BG, 0, MUI_FOOT_Y, 720, 480 - MUI_FOOT_Y);
        draw_line(0, MUI_FOOT_Y, 719, MUI_FOOT_Y, MUI_LINE);
        /* parts of rows / tabs below or above the 720x480 screen (the layer is 960x540): back to empty */
        bmp_fill(0, 0, MUI_HDR_H - MUI_ROW_H, 720, MUI_ROW_H - MUI_HDR_H);
        bmp_fill(0, 0, 480, 720, MUI_FOOT_Y + MUI_ROW_H - 480);
    }

    /* scroll bar */
    if (count > MUI_ROWS)
    {
        int top_y = MUI_HDR_H, h = MUI_ROWS * MUI_ROW_H;
        int th = MAX(h * MUI_ROWS / count, 16);
        int ty = top_y + (h - th) * lpx / MAX(lmax, 1);
        int sx = T ? 715 : 714;
        bmp_fill(MUI_LINE, sx, top_y, 3, h);
        bmp_fill(MUI_MUTED, sx, ty, 3, th);
    }

    /* footer: help, then warning (or the second help line) */
    if (sel_entry)
    {
        if (T && edit_mode)
        {
            /* Touch: say what the taps do while editing */
            snprintf(help1, sizeof(help1), "%s", CAN_HAVE_PICKBOX(sel_entry)
                ? "Tap a choice. Done or MENU closes the panel."
                : "Tap - or + to change it. Done or SET finishes.");
        }

        if (help1[0])
            mui_footer_line(MUI_TEXT, MUI_FOOT_Y + (T ? 3 : 5), help1);

        int y2 = MUI_FOOT_Y + (T ? 3 : 5) + font_med.height + 2;
        if (warning[0])
        {
            int wc = warning_level == MENU_WARN_INFO ? MUI_ACCENT : MUI_WARN;
            mui_footer_line(wc, y2, warning);
        }
        else if (help2[0] && !audio_meters_are_drawn())
        {
            mui_footer_line(MUI_MUTED, y2, help2);
        }

        if (edit_mode && CAN_HAVE_PICKBOX(sel_entry))
            mui_draw_choices(sel_entry, sel_row_y, hm);
    }

    /* v5.115 scroll stats: one touch log line per scroll (drag and / or glide) */
    if (busy || mui_ss.on)
    {
        uint32_t dt = (uint32_t) get_us_clock() - t_us;
#if defined(CONFIG_R) && !defined(MUI_HOST)
        extern uint32_t r_refresh_count, r_refresh_us_last;
        uint32_t refs = r_refresh_count, push = r_refresh_us_last;
#else
        uint32_t refs = 0, push = 0;
#endif
        if (!mui_ss.on)
        {
            memset(&mui_ss, 0, sizeof(mui_ss));
            mui_ss.on = 1;
            mui_ss.t0 = get_ms_clock();
            mui_ss.ref0 = refs;
        }
        mui_ss.what |= (mui_ls.drag || mui_ls.anim ? 1 : 0) | (mui_ts.drag || mui_ts.anim ? 2 : 0);
        mui_ss.frames++;
        mui_ss.us_sum += dt;
        mui_ss.us_max = MAX(mui_ss.us_max, (int) dt);
        mui_ss.rows_us += t_rows;
        mui_ss.tabs_us += t_tabs;
        mui_ss.push_max = MAX(mui_ss.push_max, (int) push);
        if (!mui_scroll_busy())
        {
            int ms = MAX(get_ms_clock() - mui_ss.t0, 1);
            snprintf(mui_ss_note, sizeof(mui_ss_note),
                     "%d scroll %s: %d ms, %d frames (%d fps), draw avg %d max %d ms (rows %d, tabs %d), pushes %d, push max %d ms\n",
                     get_ms_clock(), mui_ss.what == 3 ? "list+tabs" : mui_ss.what == 2 ? "tabs" : "list", ms,
                     mui_ss.frames, mui_ss.frames * 1000 / ms, mui_ss.us_sum / mui_ss.frames / 1000,
                     mui_ss.us_max / 1000, mui_ss.rows_us / mui_ss.frames / 1000, mui_ss.tabs_us / mui_ss.frames / 1000,
                     (int)(refs - mui_ss.ref0), mui_ss.push_max / 1000);
            mui_ss_seq++;
            mui_ss.on = 0;
        }
    }
    MUI_SET_FAST(MUI_SMOOTH && mui_scroll_busy());

#if !defined(CONFIG_R8)
    if (mui_boot_state == 1)
    {
        FIO_RemoveFile(MUI_PND);
        mui_boot_state = 2;
    }
#else
    mui_boot_state = 2;
#endif
    hm->valid = T;
    hm->canon = 0;
    hm->row_x0 = MUI_SB_W;
    hm->row_x1 = 720;
    hm->row_h = MUI_ROW_H;
    hm->sw_hit_x = MUI_SW_HIT_X;
    hm->sub_x = MUI_SUB_X;
    mui_hm = *hm;
    mui_last_frame = 1;
    return 1;
}

/* ---------------------------------------------------------------- touch input (v5.113) */

static int mui_in(struct mui_rect r, int x, int y)
{
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

/* what is under (x, y) in the last Touch / Canon frame */
static struct mui_hit mui_hit_test(int x, int y)
{
    struct mui_hit hit = { MH_NONE, 0, 0 };
    struct mui_hitmap * h = &mui_hm;
    if (!h->valid)
        return hit;

    if (h->canon)
    {
        if (h->panel)
        {
            if (!mui_in(h->pan, x, y)) { hit.kind = MH_OUTSIDE; return hit; }
            hit.kind = MH_PANEL;
            int oh = h->opt_h ? h->opt_h : 34;
            for (int i = 0; i < h->nopt; i++)
            {
                if (y >= h->opt_y[i] && y < h->opt_y[i] + oh)
                {
                    hit.kind = MH_CHOICE;
                    hit.v = h->opt_v[i];
                    return hit;
                }
            }
            return hit;
        }
        if (mui_in(h->back_r, x, y)) { hit.kind = MH_BACK; return hit; }
        if (mui_in(h->info_r, x, y)) { hit.kind = MH_INFO; return hit; }
        if (h->pm)
        {
            struct mui_rect m = { h->minus.x - 4, h->minus.y - 4, h->minus.w + 8, h->minus.h + 8 };
            struct mui_rect p = { h->plus.x - 4, h->plus.y - 4, h->plus.w + 8, h->plus.h + 8 };
            if (mui_in(m, x, y)) { hit.kind = MH_MINUS; return hit; }
            if (mui_in(p, x, y)) { hit.kind = MH_PLUS; return hit; }
        }
        if (h->has_tab_prev && mui_in(h->tab_prev_r, x, y)) { hit.kind = MH_TAB_PREV; return hit; }
        if (h->has_tab_next && mui_in(h->tab_next_r, x, y)) { hit.kind = MH_TAB_NEXT; return hit; }
        for (int i = 0; i < h->ntabs; i++)
        {
            if (mui_in(h->ctab_r[i], x, y))
            {
                hit.kind = MH_TAB;
                hit.p = h->tab_m[i];
                hit.v = i;
                return hit;
            }
        }
        for (int i = 0; i < h->npages; i++)
        {
            if (mui_in(h->page_r[i], x, y))
            {
                hit.kind = MH_PAGE;
                hit.v = h->page_idx[i];
                return hit;
            }
        }
        if (x >= h->row_x0 && x <= h->row_x1)
        {
            for (int i = 0; i < h->nrows; i++)
            {
                if (y >= h->row_y[i] && y < h->row_y[i] + h->row_h)
                {
                    hit.p = h->row_e[i];
                    hit.v = i;
                    if ((h->row_flags[i] & 2) && x >= h->sub_x)
                        hit.kind = MH_SUB;
                    else if ((h->row_flags[i] & 1) && x >= h->sw_hit_x && x < h->sub_x)
                        hit.kind = MH_SWITCH;
                    else
                        hit.kind = MH_ROW;
                    return hit;
                }
            }
        }
        return hit;
    }

    struct mui_rect back = { MUI_BACK_X, 0, MUI_BACK_W + 10, MUI_HDR_H };     /* a bit larger than drawn */
    struct mui_rect info = { MUI_INFO_X - 6, 0, 720 - MUI_INFO_X + 6, MUI_HDR_H };
    if (mui_in(back, x, y)) { hit.kind = MH_BACK; return hit; }
    if (mui_in(info, x, y)) { hit.kind = MH_INFO; return hit; }

    if (h->panel)
    {
        if (!mui_in(h->pan, x, y)) { hit.kind = MH_OUTSIDE; return hit; }
        hit.kind = MH_PANEL;
        int oh = h->opt_h ? h->opt_h : MUI_OPT_H;
        for (int i = 0; i < h->nopt; i++)
        {
            if (y >= h->opt_y[i] && y < h->opt_y[i] + oh)
            {
                hit.kind = MH_CHOICE;
                hit.v = h->opt_v[i];
                return hit;
            }
        }
        return hit;
    }

    if (h->pm)
    {
        /* - / + with 6 px of slack around them */
        struct mui_rect m = { h->minus.x - 6, h->minus.y - 6, h->minus.w + 8, h->minus.h + 12 };
        struct mui_rect p = { h->plus.x - 2, h->plus.y - 6, h->plus.w + 8, h->plus.h + 12 };
        if (mui_in(m, x, y)) { hit.kind = MH_MINUS; return hit; }
        if (mui_in(p, x, y)) { hit.kind = MH_PLUS; return hit; }
    }

    if (y < MUI_HDR_H || y >= MUI_FOOT_Y)
        return hit;

    if (x < MUI_SB_W)
    {
        if (h->has_tab_prev && mui_in(h->tab_prev_r, x, y)) { hit.kind = MH_TAB_PREV; return hit; }
        if (h->has_tab_next && mui_in(h->tab_next_r, x, y)) { hit.kind = MH_TAB_NEXT; return hit; }
        for (int i = 0; i < h->ntabs; i++)
        {
            if (y >= h->tab_y[i] && y < h->tab_y[i] + h->tab_h)
            {
                hit.kind = MH_TAB;
                hit.p = h->tab_m[i];
                hit.v = i;
                return hit;
            }
        }
        return hit;
    }

    hit.kind = MH_LIST;
    for (int i = 0; i < h->nrows; i++)
    {
        if (y >= h->row_y[i] && y < h->row_y[i] + MUI_ROW_H)
        {
            hit.p = h->row_e[i];
            hit.v = i;
            if ((h->row_flags[i] & 2) && x >= MUI_SUB_X)
                hit.kind = MH_SUB;
            else if ((h->row_flags[i] & 1) && x >= MUI_SW_HIT_X && x < MUI_SUB_X)
                hit.kind = MH_SWITCH;
            else
                hit.kind = MH_ROW;
            return hit;
        }
    }
    return hit;
}

#if defined(CONFIG_R8)
/* Verified in EOS R8 1.5.0 ROM (rom0.bin):
 *   GMT_FUNCTABLE[0] (0xE0475414) catches event->param == 0xC5 (type 0) -> TouchRecognizer (0xE0A01070).
 *   Poster (0xE0A0082C) allocates 12 bytes via _AllocateMemory(12):
 *     +0x00 u16 raw_x (0..900)  -> x_bmp = raw_x * 720 / 900
 *     +0x02 u16 raw_y (0..600)  -> y_bmp = raw_y * 480 / 600
 *     +0x04 u32 is_touch (!= 0 down/move, 0 release)
 *     +0x08 u8  finger_id
 *   Canon frees ev->obj at 0xE0A01248 via _FreeMemory (0xE0869B9A).
 *   When ML swallows 0xC5 (returns 0), ML MUST call _FreeMemory(ev->obj) to avoid leaking. */
extern void _FreeMemory(void * ptr);
#define MUI_EV_R8_TOUCH     0xC5
#define MUI_EV_TOUCH_DOWN   0xC8    /* logical synthesized events inside mui_touch_event */
#define MUI_EV_TOUCH_UP     0xC9
#define MUI_EV_TOUCH_MOVE   0xCA
#define MUI_EV_TOUCH_FIRST  0xC5
#define MUI_EV_TOUCH_LAST   0xC5
#else
#define MUI_EV_TOUCH_DOWN   0xA4    /* GUICMD_SINGLETOUCH_TOUCH (R camera key logs + ROM) */
#define MUI_EV_TOUCH_UP     0xA5    /* GUICMD_SINGLETOUCH_RELEASE */
#define MUI_EV_TOUCH_MOVE   0xA6    /* repeats while the finger moves */
#define MUI_EV_TOUCH_FIRST  0xA4
#define MUI_EV_TOUCH_LAST   0xA6
#endif
#define MUI_DRAG_PX         14      /* movement that turns a tap into a drag */
#define MUI_CLOSE_GRACE_MS  1000    /* v5.114: touches that start this soon after the ML menu closed stay ML's */

#if MUI_HAS_TOUCH_INPUT
static struct
{
    int owner;                      /* 0 = no touch, 1 = ML (taken), 2 = Canon (passed), 3 = ML, menu just closed */
    int ok;                         /* this touch acts on the menu */
    int drag;
    int caught;                     /* v5.115: it stopped a glide, so it isn't a tap */
    int x0, y0, ly;
    struct mui_hit hit;
} mt;
#endif

/* v5.114: menu close tracking (menu.c menu_close() calls mui_menu_closing(1) first and mui_menu_closing(0) when done).
 * v5.113 camera (2026-12-18): a finger-down that reached Canon 0.4 s after a Close tap, while Canon's live view was
 * coming back, was followed by a freeze. Until MUI_CLOSE_GRACE_MS after the close finished, new touches are kept
 * from Canon and do nothing. */
static volatile int mui_closing;            /* menu_close() running */
static volatile int mui_close_t;            /* get_ms_clock() when the last close finished */
static volatile int mui_close_n;            /* closes so far (0 = none yet: no grace after power-on) */

static void mui_menu_closing(int start)
{
    if (start)
    {
        mui_closing = 1;
        /* v5.115: a closing menu stops its scrolls where they are */
        if (mui_ls.anim) mui_ls.px = mui_ls.to;
        if (mui_ts.anim) mui_ts.px = mui_ts.to;
        mui_ls.anim = mui_ts.anim = mui_ls.drag = mui_ts.drag = 0;
        MUI_SET_FAST(0);
    }
    else
    {
        mui_close_t = get_ms_clock();
        mui_close_n++;
        mui_closing = 0;
    }
}

#if MUI_HAS_TOUCH_LOG
/* touch log ring (allocated when Debug > Touch log is first turned on) */
struct mui_tlog
{
    uint32_t t;
    int16_t param, x, y, gmode;
    uint8_t menu, take, act, style, evf, lv, xy_ok, disp;
    uint32_t obj, arg, rec;
    uint32_t wo[8];
    uint32_t wr[10];
};
#define MUI_TLOG_N  64
static struct mui_tlog * mui_tlog_buf;
static volatile uint32_t mui_tlog_n;            /* total logged; ring index = n % MUI_TLOG_N */
static uint32_t mui_tlog_flushed;
static volatile int mui_tlog_last_param;
static volatile int mui_tlog_last_x, mui_tlog_last_y;
static volatile int mui_tlog_min_x, mui_tlog_max_x;
static volatile int mui_tlog_min_y, mui_tlog_max_y;
static volatile int mui_tlog_have_xy;

static int mui_ptr_ok(uint32_t p, uint32_t len)
{
    /* cached RAM or its uncached alias, word aligned */
    if (p & 3) return 0;
    if (p >= 0x1000 && p + len < 0x40000000) return 1;
    if (p >= 0x40001000 && p + len < 0x7F000000) return 1;
    return 0;
}

/* Canon's touch record: rec = *(obj + 4), x = s16 at rec+0x10, y = s16 at rec+0x12. */
static int mui_touch_xy(struct event * ev, int * x, int * y)
{
    uint32_t obj = (uint32_t) ev->obj;
    if (!mui_ptr_ok(obj, 8)) return 0;
    uint32_t rec = *(volatile uint32_t *)(obj + 4);
    if (!mui_ptr_ok(rec, 0x20)) return 0;
    *x = *(volatile int16_t *)(rec + 0x10);
    *y = *(volatile int16_t *)(rec + 0x12);
#if MUI_HAS_TOUCH_INPUT
    return *x >= 0 && *x < 720 && *y >= 0 && *y < 480;
#else
    /* Passive probe on R8: keep raw (x, y) regardless of coordinate range. */
    return 1;
#endif
}

static int mui_evf_active(void)
{
#if defined(CONFIG_R)
    return DISP_VRAM_STRUCT_PTR && R_DISP_IS_EVF();
#else
    return 0;
#endif
}

#if defined(CONFIG_R8)
static int mui_r8_decode_c5(struct event * ev, int * x, int * y, int * is_touch, uint8_t * fid)
{
    uint32_t obj = (uint32_t) (ev ? ev->obj : 0);
    if (!mui_ptr_ok(obj, 12)) return 0;
    uint16_t raw_x = *(volatile uint16_t *)(obj + 0x00);
    uint16_t raw_y = *(volatile uint16_t *)(obj + 0x02);
    *is_touch = *(volatile uint32_t *)(obj + 0x04) ? 1 : 0;
    *fid = *(volatile uint8_t *)(obj + 0x08);
    *x = COERCE(((int)raw_x * 720) / 900, 0, 719);
    *y = COERCE(((int)raw_y * 480) / 600, 0, 479);
    return 1;
}
#endif

static void mui_tlog_add(struct event * ev, int take, int act, int x, int y, int xy_ok)
{
    struct mui_tlog * b = mui_tlog_buf;
    if (!mui_touch_log || !b) return;
    uint32_t n = mui_tlog_n;
    struct mui_tlog * k = &b[n % MUI_TLOG_N];
    memset(k, 0, sizeof(*k));
    k->t = get_ms_clock();
    k->param = ev->param; k->x = x; k->y = y; k->xy_ok = xy_ok;
    k->gmode = CURRENT_GUI_MODE;
    k->menu = menu_shown ? 1 : 0; k->take = take; k->act = act; k->style = menu_style;
    k->evf = mui_evf_active(); k->lv = lv ? 1 : 0; k->disp = DISPLAY_IS_ON ? 1 : 0;
    k->obj = (uint32_t) ev->obj; k->arg = ev->arg;
#if defined(CONFIG_R8)
    /* On R8 0xC5, obj is a 12-byte packet (raw_x, raw_y, is_touch, finger_id); obj+4 is NOT a pointer. */
    if (mui_ptr_ok(k->obj, 12))
    {
        for (int i = 0; i < 3; i++) k->wo[i] = ((volatile uint32_t *) k->obj)[i];
    }
#else
    if (mui_ptr_ok(k->obj, 32))
    {
        for (int i = 0; i < 8; i++) k->wo[i] = ((volatile uint32_t *) k->obj)[i];
        k->rec = k->wo[1];
        if (mui_ptr_ok(k->rec, 40))
            for (int i = 0; i < 10; i++) k->wr[i] = ((volatile uint32_t *) k->rec)[i];
    }
#endif
    mui_tlog_n = n + 1;
}

/* writes what was logged since the last flush to ML/LOGS/TOUCH.TXT (from the touch_log task, not the GUI task) */
static void mui_tlog_flush(const char * head)
{
    if (RECORDING) return;
    uint32_t n = mui_tlog_n;
    int lost = 0;
    if (n - mui_tlog_flushed > MUI_TLOG_N) { lost = n - mui_tlog_flushed - MUI_TLOG_N; mui_tlog_flushed = n - MUI_TLOG_N; }
    if (n == mui_tlog_flushed && !head && !lost) return;

    const int cap = 16384;
    char * b = malloc(cap);
    if (!b) return;
    int len = 0;
    if (head)
        len += snprintf(b + len, cap - len, "%s", head);
    if (lost)
        len += snprintf(b + len, cap - len, "(%d events lost: ring full)\n", lost);
    for ( ; mui_tlog_flushed != n && len < cap - 400; mui_tlog_flushed++)
    {
        struct mui_tlog * k = &mui_tlog_buf[mui_tlog_flushed % MUI_TLOG_N];
#if defined(CONFIG_R8)
        int raw_x = (int)(k->wo[0] & 0xFFFFu);
        int raw_y = (int)(k->wo[0] >> 16);
        int is_tch = (int)k->wo[1];
        int fid = (int)(k->wo[2] & 0xFFu);
        len += snprintf(b + len, cap - len,
            "%d C5 p=0x%02x menu %d style %d take %d act %d tch %d id %d raw %d %d xy %d %d ok %d gm %d lv %d disp %d\n",
            k->t, (int)(k->param & 0xFFFF), k->menu, k->style, k->take, k->act, is_tch, fid,
            raw_x, raw_y, k->x, k->y, k->xy_ok, k->gmode, k->lv, k->disp);
#else
        const char * ev = k->param == MUI_EV_TOUCH_DOWN ? "DOWN" :
                          k->param == MUI_EV_TOUCH_UP   ? "UP  " :
                          k->param == MUI_EV_TOUCH_MOVE ? "MOVE" : "OTH ";
        int x0 = (int16_t)(k->wr[1] & 0xFFFFu);
        int y0 = (int16_t)(k->wr[1] >> 16);
        len += snprintf(b + len, cap - len,
            "%d %s p=0x%02x menu %d style %d take %d act %d evf %d lv %d disp %d gm %d x0y0 %d %d xy %d %d ok %d obj %x arg %x\n"
            "  obj: %x %x %x %x %x %x %x %x\n"
            "  rec %x: %x %x %x %x %x %x %x %x %x %x\n",
            k->t, ev, (int)(k->param & 0xFFFF), k->menu, k->style, k->take, k->act, k->evf, k->lv, k->disp, k->gmode,
            x0, y0, k->x, k->y, k->xy_ok,
            k->obj, k->arg,
            k->wo[0], k->wo[1], k->wo[2], k->wo[3], k->wo[4], k->wo[5], k->wo[6], k->wo[7],
            k->rec, k->wr[0], k->wr[1], k->wr[2], k->wr[3], k->wr[4], k->wr[5], k->wr[6], k->wr[7], k->wr[8], k->wr[9]);
#endif
    }
    FILE * f = FIO_CreateFileOrAppend("ML/LOGS/TOUCH.TXT");
    if (f) { FIO_WriteFile(f, b, len); FIO_CloseFile(f); }
    free(b);
}

static volatile int mui_tlog_running;
static void mui_tlog_task(void * unused)
{
    char head[192];
    snprintf(head, sizeof(head), "=== Touch log on: %s, menu style %d, touch in menu %d, ev 0x%02x..0x%02x, t %d ms\n",
             build_version, menu_style, menu_touch, MUI_EV_TOUCH_FIRST, MUI_EV_TOUCH_LAST, get_ms_clock());
    mui_tlog_flush(head);
    int seen_n = mui_close_n, hb_until = 0, seen_ss = mui_ss_seq;
    while (mui_touch_log)
    {
        msleep(300);
        char line[200];
        line[0] = 0;
        int now = get_ms_clock();
        if (mui_ss_seq != seen_ss)
        {
            /* v5.115: frames per scroll (only the newest if several ended within 300 ms) */
            seen_ss = mui_ss_seq;
            snprintf(line, sizeof(line), "%s", mui_ss_note);
            mui_tlog_flush(line);
            line[0] = 0;
        }
        if (mui_close_n != seen_n)
        {
            /* v5.114: mark each menu close, then 2 s of heartbeat lines (shows when the camera stopped) */
            seen_n = mui_close_n;
            hb_until = now + 2000;
            snprintf(line, sizeof(line), "=== menu closed at %d ms\n", mui_close_t);
        }
        else if (hb_until && now < hb_until)
            snprintf(line, sizeof(line), "%d hb menu %d gm %d lv %d disp %d\n", now, menu_shown ? 1 : 0,
                     CURRENT_GUI_MODE, lv ? 1 : 0, DISPLAY_IS_ON ? 1 : 0);
        mui_tlog_flush(line[0] ? line : 0);
    }
    char tail[160];
    snprintf(tail, sizeof(tail), "=== Touch log off: n=%d range x=[%d..%d] y=[%d..%d] ===\n",
             (int)mui_tlog_n,
             mui_tlog_have_xy ? mui_tlog_min_x : 0,
             mui_tlog_have_xy ? mui_tlog_max_x : 0,
             mui_tlog_have_xy ? mui_tlog_min_y : 0,
             mui_tlog_have_xy ? mui_tlog_max_y : 0);
    mui_tlog_flush(tail);
    mui_tlog_running = 0;
}

static void mui_touch_log_toggle(void * priv, int delta)
{
    mui_touch_log = !mui_touch_log;
    if (mui_touch_log)
    {
        mui_tlog_last_param = 0;
        mui_tlog_last_x = mui_tlog_last_y = 0;
        mui_tlog_min_x = mui_tlog_max_x = 0;
        mui_tlog_min_y = mui_tlog_max_y = 0;
        mui_tlog_have_xy = 0;
        if (!mui_tlog_buf)
            mui_tlog_buf = malloc(MUI_TLOG_N * sizeof(struct mui_tlog));
        if (!mui_tlog_buf)
        {
            mui_touch_log = 0;
            NotifyBox(2000, "Touch log: no memory");
            return;
        }
        if (!mui_tlog_running)
        {
            mui_tlog_running = 1;
            mui_tlog_flushed = mui_tlog_n;
            task_create("touch_log", 0x1e, 0x1000, mui_tlog_task, 0);
        }
    }
}

static MENU_UPDATE_FUNC(mui_touch_log_update)
{
    if (!mui_touch_log)
    {
        MENU_SET_VALUE("OFF");
    }
    else if (mui_tlog_n == 0)
    {
        MENU_SET_VALUE("ON (0) tap LCD");
    }
    else
    {
        MENU_SET_VALUE("ON (%d) p=%x %d,%d",
                       (int)mui_tlog_n,
                       (int)(mui_tlog_last_param & 0xFF),
                       mui_tlog_last_x, mui_tlog_last_y);
    }
}
#endif /* MUI_HAS_TOUCH_LOG */

#if MUI_HAS_TOUCH_INPUT
static int mui_close_grace(void)
{
    return mui_closing || (mui_close_n && get_ms_clock() - mui_close_t < MUI_CLOSE_GRACE_MS);
}

static void mui_key(int code)
{
    struct event e;
    memset(&e, 0, sizeof(e));
    e.param = code;
    handle_ml_menu_keys(&e);
}

/* select entry e in menu (moves the selection as the arrow keys do); 1 = done */
static int mui_select_entry(struct menu * menu, struct menu_entry * e)
{
    if (!menu || !e) return 0;
    int n = get_menu_visible_count(menu);
    for (int i = 0; i <= n && get_selected_menu_entry(menu) != e; i++)
        menu_entry_move(menu, 1);
    return get_selected_menu_entry(menu) == e;
}

static void mui_goto_tab(struct menu * m)
{
    submenu_level = 0;
    edit_mode = 0;
    menu_help_active = 0;
    for (int i = 0; i < 40 && get_selected_toplevel_menu() != m; i++)
        menu_move(get_selected_toplevel_menu(), 1);
    menu_redraw_full();
}

/* list window starts at row sp; the selection moves inside it (as the arrow keys would) */
static void mui_set_list_window(struct menu * menu, int sp)
{
    int count = get_menu_visible_count(menu);
    if (count <= MUI_ROWS) return;
    sp = COERCE(sp, 0, count - MUI_ROWS);
    menu->scroll_pos = sp;
    int pos = get_menu_selected_pos(menu);
    for (int i = 0; i < count && pos <= sp; i++, pos++)
        menu_entry_move(menu, 1);
    for (int i = 0; i < count && pos > sp + MUI_ROWS; i++, pos--)
        menu_entry_move(menu, -1);
}

/* list scroll by d rows (+1 = show later entries) */
static void mui_scroll_list(struct menu * menu, int d)
{
    int count = get_menu_visible_count(menu);
    if (count <= MUI_ROWS) return;
    int sp = COERCE(menu->scroll_pos + d, 0, count - MUI_ROWS);
    if (sp == menu->scroll_pos) return;
    mui_set_list_window(menu, sp);
}

/* Canon style: jump selection to first visible entry of the given page */
static void mui_goto_page(struct menu * menu, int page)
{
    if (!menu) return;
    int count = get_menu_visible_count(menu);
    if (!count) return;
    int total_pages = MAX(1, (count + MC_ROWS - 1) / MC_ROWS);
    page = COERCE(page, 0, total_pages - 1);
    int target = page * MC_ROWS; /* 0-based visible index */
    int skipped = 0;
    struct menu_entry * dest = 0;
    for (struct menu_entry * e = menu->children; e; e = e->next)
    {
        if (!is_visible(e)) continue;
        if (skipped == target) { dest = e; break; }
        skipped++;
    }
    if (dest)
        mui_select_entry(menu, dest);
    menu->scroll_pos = target;
    menu_redraw_full();
}

/* v5.115: the smooth scroller a touch on this target moves (0 = none: choice panel, buttons, editing, Canon paged) */
static struct mui_scroll * mui_hit_scroller(int kind)
{
    if (!MUI_SMOOTH || MUI_C || menu_help_active) return 0;
    if (kind == MH_TAB) return &mui_ts;
    if ((kind == MH_ROW || kind == MH_SWITCH || kind == MH_SUB || kind == MH_LIST) && !edit_mode && !mui_hm.edit)
        return &mui_ls;
    return 0;
}

/* v5.115: the list moved to px: the window (scroll_pos, selection) follows, to the nearest whole row */
static void mui_list_follow(int px)
{
    struct menu * menu = get_current_menu_or_submenu();
    if (menu && menu == mui_ls.owner)
        mui_set_list_window(menu, (px + MUI_ROW_H / 2) / MUI_ROW_H);
}

/* choice panel: set the value to v (wheel steps toward it), then close the panel */
static void mui_pick(int v)
{
    struct menu * menu = get_current_menu_or_submenu();
    struct menu_entry * e = get_selected_menu_entry(menu);
    if (!e || !edit_mode || !IS_ML_PTR(e->priv)) return;
    int n = e->max - e->min + 1;
    for (int i = 0; i < n && MENU_INT(e) != v; i++)
        menu_entry_select(menu, MENU_INT(e) < v ? 0 : 1);     /* 0 = increment, 1 = decrement */
    mui_key(BGMT_PRESS_SET);                                    /* closes the panel */
}

/* a tap (finger down and up on the same target, no drag) */
static void mui_touch_act(struct mui_hit hit)
{
    if (menu_help_active)
    {
        mui_key(BGMT_PRESS_SET);    /* help page: any tap closes it */
        return;
    }

    struct menu * menu = get_current_menu_or_submenu();
    switch (hit.kind)
    {
        case MH_BACK:     mui_key(BGMT_MENU); break;
        case MH_INFO:     mui_key(BGMT_INFO); break;
        case MH_TAB:      mui_goto_tab(hit.p); break;
        case MH_TAB_PREV: submenu_level = 0; edit_mode = 0; menu_move(get_selected_toplevel_menu(), -1); menu_redraw_full(); break;
        case MH_TAB_NEXT: submenu_level = 0; edit_mode = 0; menu_move(get_selected_toplevel_menu(), 1); menu_redraw_full(); break;
        case MH_PAGE:     if (!edit_mode) mui_goto_page(menu, hit.v); break;
        case MH_ROW:
        case MH_SWITCH:
        case MH_SUB:
            if (edit_mode)
            {
                mui_key(BGMT_PRESS_SET);    /* editing: a tap on the list finishes */
                break;
            }
            if (!mui_select_entry(menu, hit.p))
                break;
            mui_key(hit.kind == MH_SUB ? BGMT_PLAY : BGMT_PRESS_SET);
            break;
        case MH_CHOICE: mui_pick(hit.v); break;
        case MH_OUTSIDE: mui_key(BGMT_PRESS_SET); break;
        case MH_MINUS:  mui_key(BGMT_WHEEL_UP); break;      /* edit mode: WHEEL_UP decrements */
        case MH_PLUS:   mui_key(BGMT_WHEEL_DOWN); break;
        default: break;
    }
}

/* drag: one step per tab / row / choice height the finger moved */
static void mui_touch_drag(int y)
{
    int kind = mt.hit.kind;
    int panel = kind == MH_CHOICE || kind == MH_PANEL;
    int step = kind == MH_TAB ? MUI_TAB_H : panel ? MUI_OPT_H : MUI_ROW_H;
    int d = 0;
    while (y - mt.ly >= step) { d--; mt.ly += step; }   /* finger down: earlier items */
    while (mt.ly - y >= step) { d++; mt.ly -= step; }   /* finger up: later items */
    if (!d) return;

    struct menu * menu = get_current_menu_or_submenu();
    if (kind == MH_TAB)
    {
        submenu_level = 0;
        edit_mode = 0;
        for (int i = 0; i < ABS(d); i++)
            menu_move(get_selected_toplevel_menu(), d);
        menu_redraw_full();
    }
    else if (panel && edit_mode)
    {
        for (int i = 0; i < ABS(d); i++)
            menu_entry_select(menu, d > 0 ? 0 : 1);
        menu_redraw();
    }
    else if ((kind == MH_ROW || kind == MH_SWITCH || kind == MH_SUB || kind == MH_LIST) && !edit_mode)
    {
        mui_scroll_list(menu, d);
        menu_redraw();
    }
}

/* every touch event comes here first (top of handle_ml_menu_keys); -1 = not a touch event, 0 = taken, 1 = to Canon */
static int mui_touch_event(struct event * ev)
{
    int x = -1, y = -1;
    int xy_ok = 0;
    int p;
#if defined(CONFIG_R8)
    if (!ev || ev->param != MUI_EV_R8_TOUCH)
        return -1;
    int is_touch = 0;
    uint8_t fid = 0;
    if (!mui_r8_decode_c5(ev, &x, &y, &is_touch, &fid))
        return 1; /* malformed: pass to Canon untouched, never free */
    static int r8_down = 0;
    static uint8_t r8_fid = 0;
    if (is_touch)
    {
        if (!r8_down)
        {
            r8_down = 1;
            r8_fid = fid;
            p = MUI_EV_TOUCH_DOWN;
        }
        else if (fid == r8_fid)
        {
            p = MUI_EV_TOUCH_MOVE;
        }
        else
        {
            /* 2nd finger: swallow + free if ML owns the gesture, else pass to Canon */
            if (mt.owner == 1 || mt.owner == 3)
            {
                if (ev->obj) _FreeMemory(ev->obj);
                return 0;
            }
            return 1;
        }
    }
    else
    {
        if (r8_down && fid == r8_fid)
        {
            r8_down = 0;
            p = MUI_EV_TOUCH_UP;
        }
        else
        {
            if (mt.owner == 1 || mt.owner == 3)
            {
                if (ev->obj) _FreeMemory(ev->obj);
                return 0;
            }
            return 1;
        }
    }
    xy_ok = 1;
#else
    p = ev->param;
    if (p != MUI_EV_TOUCH_DOWN && p != MUI_EV_TOUCH_UP && p != MUI_EV_TOUCH_MOVE)
        return -1;
#endif

    /* a touch belongs to whoever had it when the finger went down (keeps Canon's own down/up pairs whole);
     * one that starts while the menu is closing or just closed is ML's too, but does nothing (owner 3) */
    if (p == MUI_EV_TOUCH_DOWN || mt.owner == 0)
        mt.owner = menu_shown && !mui_closing ? 1 : mui_close_grace() ? 3 : 2;
    int take = mt.owner == 1 || mt.owner == 3;

    int can_act = mt.owner == 1 && menu_shown && MUI_TOUCH_STYLE && menu_touch && mui_hm.valid && DISPLAY_IS_ON &&
                  !mui_evf_active();
#if !defined(CONFIG_R8)
    xy_ok = (can_act || mui_touch_log) ? mui_touch_xy(ev, &x, &y) : 0;   /* Canon's record is read only when needed */
#endif
    int act = 0;

    if (take)
    {
        if (p == MUI_EV_TOUCH_DOWN)
        {
            mt.ok = can_act && xy_ok;
            mt.drag = 0;
            mt.caught = 0;
            mt.x0 = x; mt.y0 = y; mt.ly = y;
            mt.hit = mt.ok ? mui_hit_test(x, y) : (struct mui_hit) { MH_NONE, 0, 0 };
            act = mt.hit.kind;
            struct mui_scroll * sc = mt.ok ? mui_hit_scroller(mt.hit.kind) : 0;
            if (sc && sc->anim)
            {
                /* v5.115: a touch on a gliding list / column stops it there (not a tap) */
                sc->px = mui_scroll_now(sc);
                sc->anim = 0;
                sc->sn = 0;
                mt.caught = 1;
                act = 20 + mt.hit.kind;
                menu_redraw();
            }
        }
        else if (p == MUI_EV_TOUCH_MOVE)
        {
            if (mt.ok && xy_ok)
            {
                struct mui_scroll * sc = mui_hit_scroller(mt.hit.kind);
                if (!mt.drag && (ABS(x - mt.x0) > MUI_DRAG_PX || ABS(y - mt.y0) > MUI_DRAG_PX))
                {
                    mt.drag = 1;
                    mt.ly = mt.y0;
                    /* v5.115: the content follows the finger from where the move passed the tap slack */
                    if (sc) mui_scroll_grab(sc, mt.y0 + COERCE(y - mt.y0, -MUI_DRAG_PX, MUI_DRAG_PX));
                }
                if (mt.drag)
                {
                    if (sc && sc->drag)
                    {
                        int px = mui_scroll_follow(sc, y);
                        if (sc == &mui_ls) mui_list_follow(px);
                        MUI_SET_FAST(1);
                        menu_redraw();
                    }
                    else if (!MUI_C || mt.hit.kind == MH_CHOICE || mt.hit.kind == MH_PANEL)
                        mui_touch_drag(y);
                    act = 100 + mt.hit.kind;
                }
            }
        }
        else
        {
            struct mui_scroll * sc = mt.ok ? mui_hit_scroller(mt.hit.kind) : 0;
            if (sc && (sc->drag || mt.caught))
            {
                /* v5.115: let go of a dragged / caught list or column: it glides to a whole row / tab */
                if (sc->drag && xy_ok) mui_scroll_follow(sc, y);
                int to = mui_scroll_release(sc);
                if (sc == &mui_ls) mui_list_follow(to);
                MUI_SET_FAST(mui_scroll_busy());
                menu_redraw();
                act = 300 + mt.hit.kind;
            }
            else if (mt.ok && mt.drag && MUI_C && !edit_mode && xy_ok &&
                     ABS(x - mt.x0) > 48 && ABS(x - mt.x0) > ABS(y - mt.y0))
            {
                /* Canon paged style: horizontal swipe flips page */
                struct menu * menu = get_current_menu_or_submenu();
                int dir = (x < mt.x0) ? 1 : -1;
                mui_goto_page(menu, mui_hm.cur_page + dir);
                act = 400 + (dir > 0 ? 1 : 0);
            }
            else if (mt.ok && !mt.drag)
            {
                /* a tap counts if the finger lifts on the same target (or the up event has no position) */
                struct mui_hit up = xy_ok ? mui_hit_test(x, y) : mt.hit;
                if (up.kind == mt.hit.kind && up.p == mt.hit.p && up.v == mt.hit.v)
                {
                    act = 200 + mt.hit.kind;
                    mui_touch_act(mt.hit);
                }
            }
            mt.ok = 0;
        }
    }

#if MUI_HAS_TOUCH_LOG
    if (mui_touch_log)
    {
        if (xy_ok)
        {
            if (!mui_tlog_have_xy)
            {
                mui_tlog_min_x = mui_tlog_max_x = x;
                mui_tlog_min_y = mui_tlog_max_y = y;
                mui_tlog_have_xy = 1;
            }
            else
            {
                if (x < mui_tlog_min_x) mui_tlog_min_x = x;
                if (x > mui_tlog_max_x) mui_tlog_max_x = x;
                if (y < mui_tlog_min_y) mui_tlog_min_y = y;
                if (y > mui_tlog_max_y) mui_tlog_max_y = y;
            }
            mui_tlog_last_x = x;
            mui_tlog_last_y = y;
        }
        mui_tlog_last_param = ev->param;
        mui_tlog_add(ev, mt.owner == 3 ? 2 : take, act, x, y, xy_ok);
    }
#endif

    if (p == MUI_EV_TOUCH_UP)
        mt.owner = 0;

#if defined(CONFIG_R8)
    /* Zero-leak rule: Canon frees ev->obj at 0xE0A01248 when we return 1.
     * When ML swallows 0xC5 (returns 0), ML must free ev->obj itself. */
    if (take)
    {
        if (ev->obj) _FreeMemory(ev->obj);
        return 0;
    }
    return 1;
#else
    return take ? 0 : 1;
#endif
}
#else
static int mui_touch_event(struct event * ev)
{
#if MUI_HAS_TOUCH_LOG
    if (mui_touch_log && ev)
    {
        int p = ev->param;
        if (p >= MUI_EV_TOUCH_FIRST && p <= MUI_EV_TOUCH_LAST)
        {
            int x = -1, y = -1;
            int xy_ok = mui_touch_xy(ev, &x, &y);
            if (xy_ok)
            {
                if (!mui_tlog_have_xy)
                {
                    mui_tlog_min_x = mui_tlog_max_x = x;
                    mui_tlog_min_y = mui_tlog_max_y = y;
                    mui_tlog_have_xy = 1;
                }
                else
                {
                    if (x < mui_tlog_min_x) mui_tlog_min_x = x;
                    if (x > mui_tlog_max_x) mui_tlog_max_x = x;
                    if (y < mui_tlog_min_y) mui_tlog_min_y = y;
                    if (y > mui_tlog_max_y) mui_tlog_max_y = y;
                }
                mui_tlog_last_x = x;
                mui_tlog_last_y = y;
            }
            mui_tlog_last_param = p;
            mui_tlog_add(ev, 0, 0, x, y, xy_ok);
        }
    }
#else
    (void)ev;
#endif
    return -1; /* passive probe on R8: never swallow or act on Canon touch events */
}
#endif /* MUI_HAS_TOUCH_INPUT */

static MENU_UPDATE_FUNC(mui_colors_update)
{
    if (menu_style == 0)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Sidebar and Touch menu styles use these colours.");
    else if (menu_style == 3)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Canon style uses category colours (Night red still tints it).");
}

#if MUI_HAS_TOUCH_INPUT
static MENU_UPDATE_FUNC(mui_touch_update)
{
    if (menu_style < 2)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Touch and Canon menu styles react to taps.");
}

static MENU_UPDATE_FUNC(mui_smooth_update)
{
    if (menu_style != 2)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Only the Touch menu style scrolls this way.");
}
#endif

static struct menu_entry mui_prefs_menu[] = {
    {
        .name       = "Menu style",
        .priv       = &menu_style,
        .max        = 3,
        .choices    = CHOICES("Classic", "Sidebar", "Touch", "Canon"),
        .help       = "How the ML menu looks. Keys and settings are the same in all.",
        .help2      = "Classic: icon tabs on top. Sidebar: tabs on the left.\n"
                      "Touch: big rows/buttons. Canon: EOS R colour tabs & pages.",
    },
    {
        .name       = "Menu colours",
        .priv       = &menu_colors,
        .max        = MUI_NSCHEMES - 1,
        .choices    = CHOICES("Teal", "Amber", "Blue", "Night red", "High contrast"),
        .update     = mui_colors_update,
        .help       = "Sidebar / Touch colours. In Canon style only Night red applies.",
        .help2      = "Teal: black with teal and a white highlight.\n"
                      "Amber: warm dark grey with amber.\n"
                      "Blue: cool dark grey with blue.\n"
                      "Night red: dim red only, keeps your eyes used to the dark.\n"
                      "High contrast: black, white and yellow, for bright sun.",
    },
#if MUI_HAS_TOUCH_INPUT
    {
        .name       = "Touch in menu",
        .priv       = &menu_touch,
        .max        = 1,
        .update     = mui_touch_update,
        .help       = "Touch style: tap a tab, row, switch or >. Drag to scroll.",
        .help2      = "Touches stay in ML while the menu is open. EVF: taps ignored.",
    },
    {
        .name       = "Smooth scrolling",
        .priv       = &menu_smooth,
        .max        = 1,
        .update     = mui_smooth_update,
        .help       = "Touch style: lists and tabs follow the finger and glide.",
        .help2      = "OFF: drags move whole rows; dragging the tabs changes tab.",
    },
#endif
};

#if MUI_HAS_TOUCH_LOG
static struct menu_entry mui_debug_menu[] = {
    {
        .name       = "Touch log",
        .priv       = &mui_touch_log,
        .max        = 1,
        .select     = mui_touch_log_toggle,
        .update     = mui_touch_log_update,
        .help       = "Log R8 0xC5 touch events -> ML/LOGS/TOUCH.TXT.",
        .help2      = "OFF at every power-on. Tap 4 corners + swipe, then turn OFF.",
    },
};
#endif

static void mui_menu_init(void)
{
    menu_add("Prefs", mui_prefs_menu, COUNT(mui_prefs_menu));
#if MUI_HAS_TOUCH_LOG
    menu_add("Debug", mui_debug_menu, COUNT(mui_debug_menu));
#endif
}
