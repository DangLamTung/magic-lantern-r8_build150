/* Canon-style translucent LiveView Film Sim bar + floating [FILM] touch pill.
 *
 * Zero ROM patches, zero MMU pages, zero SetGUIRequestMode(0xC053):
 *   - Canon stays in LiveView IDLE while the bar is open, so LiveView remains
 *     live and film / WB changes preview immediately on the real image.
 *   - ml_ui_capture_inputs = 1 blocks Canon from acting on dials/buttons
 *     (0x00..0x9E) while half-shutter (0x9F) dismisses the bar and passes
 *     through to Canon AF/metering.
 *   - In IDLE a cross key first runs its job from Canon's "Customize buttons", and
 *     then no key code reaches ML. lv_cross_take() lends the four keys to the bar.
 *   - Disjoint palette range 0xEC..0xFE (19 slots) for translucent chrome and
 *     brand accents. While open, SHELF.DAT's 94-color shared palette temporarily
 *     borrows 0x50..0xAD (80..173) and is cleared to 0 on close.
 */
#include "fsgui_internal.h"

/* Disjoint palette slots (0xEC..0xFE) */
#define LV_C_PILL_BG     0xEC
#define LV_C_PILL_BD     0xED
#define LV_C_BAR_BG      0xEE
#define LV_C_HDR_BG      0xEF
#define LV_C_CARD_BG     0xF0
#define LV_C_CARD_SEL    0xF1
#define LV_C_CARD_BD     0xF2
#define LV_C_ACCENT      0xF3  /* Canon Red #B1000F */
#define LV_C_AMBER       0xF4  /* Kodak Amber */
#define LV_C_GREEN       0xF5  /* Fuji Green / LIVE dot */
#define LV_C_BLUE        0xF6  /* Cool Blue */
#define LV_C_CYAN        0xF7  /* Tungsten Cyan */
#define LV_C_SILVER      0xF8  /* Ilford / B&W Silver */
#define LV_C_WHITE       0xF9
#define LV_C_MUTED       0xFA
#define LV_C_DARK        0xFB  /* Canister body / sprocket frame */
#define LV_C_ORANGE      0xFC  /* Agfa / Warm Orange */
#define LV_C_RED         0xFD  /* CineStill / Ektar Red */
#define LV_C_PILL_ACC    0xFE  /* Active film brand accent on [FILM] pill */

#define LV_SHELF_PAL_BASE 80
#define LV_SHELF_PAL_MAX  94   /* 80..173 */

#define LV_THUMB_W        60
#define LV_THUMB_H        50
#define LV_CACHE_N        7

extern uint32_t ml_refresh_display_needed;
extern WEAK_FUNC(ret_0) uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                                       void *entry, void *arg, void **stack_mem);

volatile int fsg_lv_open;
volatile int fsg_lv_pill_shown;
volatile int fsg_lv_tab;
volatile int fsg_lv_sel;            /* card: a film, or lv_slots() - 1 = "No film" */
volatile int fsg_lv_drag_active;
volatile int fsg_lv_drag_px;
volatile int fsg_lv_wb_reset_req;
volatile int fsg_lv_wb_save_req;
volatile int fsg_lv_open_full_req;
volatile int fsg_lv_aspect_sel;
volatile int fsg_lv_aspect_req;
volatile int fsg_lv_xpan_lv_req;
volatile int fsg_lv_dirty;

static volatile int fsg_lv_aspect_due_ms;
static volatile int fsg_lv_apply_pending;
static volatile int fsg_lv_apply_due_ms;
static volatile int fsg_lv_wb_dirty;
static volatile int fsg_lv_wb_due_ms;
static volatile int fsg_lv_deferred_open;
static volatile int fsg_lv_deferred_due_ms;
static volatile int fsg_lv_task_run;
static volatile int fsg_lv_task_alive;
static volatile int fsg_lv_captured_inputs;
static volatile int fsg_lv_last_rc;
static volatile int fsg_lv_eat_unpress_mfn;
static volatile int fsg_lv_eat_unpress_sc;
static volatile int fsg_lv_bar_active;
static volatile int fsg_lv_need_init;
static void        *fsg_lv_stack;
static char         fsg_lv_status[48];
static fs_spring_t  fsg_lv_spring;
static int          fsg_lv_palette_ready;
static int          fsg_lv_shelf_pal_on;
static char         fsg_lv_last_pill_name[12];
static int          fsg_lv_pill_tick;
static int          fsg_lv_changed;     /* another film since the bar was opened */

/* The keys that came while the bar was open go to FSGUI.LOG when it closes, and a key
 * the bar has no job for is shown in the footer. */
static volatile uint8_t fsg_lv_keys[40];
static volatile int     fsg_lv_key_n;
static volatile int     fsg_lv_odd_key = -1;

/* Canon's camera data in RAM (*0x128CC, same pointer as *0x12924) holds the
 * "Customize buttons" job of each cross key twice (getters 0xE064D96A.. choose
 * the set). With job 0x89 the look-up (0xE064C2D6 -> 0xE0406D5A) hands the key
 * to the GUI and so to ML.
 *
 * For dials in LiveView IDLE, Canon's cCStateTableSTILL routes Main Dial (0x35),
 * Quick Control Dial 2 / Top2Dial (0x36), and Lens Control Ring (0x37) through
 * 0xE033D8E6 -> 0xE033DDBC, which first asks OpeMemLib (0xE03DD444 -> 0xE02D99DC).
 * While OpeMemLib's init flag *(uint32_t *)0x1D224 is non-zero (checked by
 * 0xE02D99B8), it returns its own Av/Tv/ISO/EC assignments and skips 0xE033D7CA.
 * Clearing 0x1D224 makes OpeMemLib cleanly return 0/29 (no asserts), so
 * 0xE033DDBC falls back to 0xE033D7CA, reading the real dial offsets below.
 * Setting those jobs to 0x89 causes 0xE0734C5E to skip 0xE03B4B8A (exposure) and
 * route the tick to GUI via 0xE02BF328 -> 0xE030BF10 -> SwMain/Sub/LensRing.
 * Only RAM copies are borrowed while the bar is open; Canon properties are untouched. */
#define LV_CAMDATA_PTR     0x128CC
#define LV_OPEMEM_INIT_PTR 0x1D224
#define LV_JOB_TO_GUI      0x89
#define LV_JOB_MAX         0xB3       /* the look-up's own limit, 0xE064C362 */

static const uint16_t lv_cross_off[16] = {
    0x1D4, 0x1CC, 0x1C4, 0x1BC,       /* LEFT, RIGHT, DOWN, UP (set A) */
    0x384, 0x37C, 0x374, 0x36C,       /* LEFT, RIGHT, DOWN, UP (set B) */
    0x194, 0x344,                     /* Main Dial 0x35 (set A, B) */
    0x19C, 0x34C,                     /* Quick Control Dial 2 / Top2Dial 0x36 (set A, B) */
    0x1A4, 0x354,                     /* Lens Control Ring 0x37 (set A, B) */
    0x214, 0x3C4,                     /* Dial 4 / Zoom 0x64 (set A, B) */
};
static uint32_t lv_cross_job[16];     /* Canon's value */
static uint8_t  lv_cross_lent[16];
static uint32_t lv_opemem_saved;      /* *(uint32_t *)0x1D224 while lent */
static uint8_t  lv_opemem_lent;

static volatile uint32_t *lv_cross_word(int i)
{
    uint32_t p = *(volatile uint32_t *)LV_CAMDATA_PTR;
    if (p < 0x1000 || p >= 0x40000000 || (p & 3)) return NULL;
    return (volatile uint32_t *)(p + lv_cross_off[i]);
}

/* Called on every pass while the bar is open: Canon may refresh its copy. */
static void lv_cross_take(void)
{
    uint32_t old = cli();
    volatile uint32_t *op = (volatile uint32_t *)LV_OPEMEM_INIT_PTR;
    if (*op)
    {
        lv_opemem_saved = *op;
        lv_opemem_lent = 1;
        *op = 0;
    }
    for (int i = 0; i < (int)COUNT(lv_cross_off); i++)
    {
        volatile uint32_t *w = lv_cross_word(i);
        if (!w || *w == LV_JOB_TO_GUI || *w >= LV_JOB_MAX) continue;
        lv_cross_job[i] = *w;
        lv_cross_lent[i] = 1;
        *w = LV_JOB_TO_GUI;
    }
    sei(old);
}

static void lv_cross_give_back(void)
{
    uint32_t old = cli();
    volatile uint32_t *op = (volatile uint32_t *)LV_OPEMEM_INIT_PTR;
    if (lv_opemem_lent && *op == 0) *op = lv_opemem_saved;
    lv_opemem_lent = 0;
    for (int i = 0; i < (int)COUNT(lv_cross_off); i++)
    {
        volatile uint32_t *w = lv_cross_word(i);
        if (lv_cross_lent[i] && w && *w == LV_JOB_TO_GUI) *w = lv_cross_job[i];
        lv_cross_lent[i] = 0;
    }
    sei(old);
}

typedef struct {
    int      film_idx;
    uint32_t age;
    uint8_t  valid;
    uint8_t  has_art;
    uint8_t  px[LV_THUMB_W * LV_THUMB_H];
} lv_thumb_slot_t;

static lv_thumb_slot_t lv_cache[LV_CACHE_N];
static uint32_t        lv_cache_clock;

/* Cards on the strip: the films, then "No film". The strip is a ring. */
static int lv_slots(void)
{
    return (fsg_real_files > 0 && fsg_shelf.count > 0) ? fsg_shelf.count + 1 : 0;
}

static int lv_is_film(int slot)
{
    return slot >= 0 && slot < fsg_shelf.count;
}

/* Is this card what the camera shows now? */
static int lv_is_live(int slot)
{
    int live = fsgui_film_live();
    return lv_is_film(slot) ? (live > 0 && slot == fsg_active_idx)
                            : (live == 0 && !fsg_active_name[0]);
}

static int lv_clamp(int v, int lo, int hi)
{
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static char lv_upper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static int lv_has_ci(const char *hay, const char *needle)
{
    if (!hay || !needle) return 0;
    for (; *hay; hay++)
    {
        const char *a = hay;
        const char *b = needle;
        while (*a && *b && lv_upper(*a) == lv_upper(*b)) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static uint32_t lv_brand_argb(const char *name, const char *brand)
{
    if (lv_has_ci(brand, "fuji") || lv_has_ci(name, "velvia") ||
        lv_has_ci(name, "provia") || lv_has_ci(name, "superia") ||
        lv_has_ci(name, "pro ") || lv_has_ci(name, "c200") ||
        lv_has_ci(name, "reala") || lv_has_ci(name, "classic"))
        return 0xFF28B860u;
    if (lv_has_ci(brand, "cine") || lv_has_ci(name, "cinestill") ||
        lv_has_ci(name, "ektar") || lv_has_ci(name, "800t") ||
        lv_has_ci(name, "50d") || lv_has_ci(name, "redscale"))
        return 0xFFE83044u;
    if (lv_has_ci(brand, "ilford") || lv_has_ci(name, "hp5") ||
        lv_has_ci(name, "tri-x") || lv_has_ci(name, "acros") ||
        lv_has_ci(name, "delta") || lv_has_ci(name, "t-max") ||
        lv_has_ci(name, "double") || lv_has_ci(name, "plus-x") ||
        lv_has_ci(name, "pan f") || lv_has_ci(name, "foma"))
        return 0xFFC0C4CCu;
    if (lv_has_ci(brand, "agfa") || lv_has_ci(name, "vista") ||
        lv_has_ci(name, "ultra"))
        return 0xFFE86B1Au;
    return 0xFFFFC24Au; /* Kodak Amber default */
}

static uint8_t lv_brand_slot(const char *name, const char *brand)
{
    uint32_t c = lv_brand_argb(name, brand);
    if (c == 0xFF28B860u) return LV_C_GREEN;
    if (c == 0xFFE83044u) return LV_C_RED;
    if (c == 0xFFC0C4CCu) return LV_C_SILVER;
    if (c == 0xFFE86B1Au) return LV_C_ORANGE;
    return LV_C_AMBER;
}

static void lv_init_palette(void)
{
    static const uint32_t pal[18] = {
        0xCC14141Au, /* LV_C_PILL_BG  */
        0xE8C8C8D0u, /* LV_C_PILL_BD  */
        0xD4121218u, /* LV_C_BAR_BG   */
        0xE40E0E14u, /* LV_C_HDR_BG   */
        0xD81C1C26u, /* LV_C_CARD_BG  */
        0xEC2A2A36u, /* LV_C_CARD_SEL */
        0xD8525260u, /* LV_C_CARD_BD  */
        0xFFB1000Fu, /* LV_C_ACCENT   */
        0xFFFFC24Au, /* LV_C_AMBER    */
        0xFF28B860u, /* LV_C_GREEN    */
        0xFF3890E8u, /* LV_C_BLUE     */
        0xFF20B8C8u, /* LV_C_CYAN     */
        0xFFC0C4CCu, /* LV_C_SILVER   */
        0xFFF4F4F4u, /* LV_C_WHITE    */
        0xFFA0A0ACu, /* LV_C_MUTED    */
        0xF00A0A0Eu, /* LV_C_DARK     */
        0xFFE86B1Au, /* LV_C_ORANGE   */
        0xFFE83044u, /* LV_C_RED      */
    };
    for (int i = 0; i < 18; i++)
        bmp_set_palette_rgba((uint8_t)(LV_C_PILL_BG + i), pal[i]);
    bmp_set_palette_rgba(LV_C_PILL_ACC, lv_brand_argb(fsg_active_name,
        (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count) ? fsg_recs[fsg_active_idx].brand : ""));
    fsg_lv_palette_ready = 1;
}

static void lv_clear_shelf_pal(void)
{
    if (!fsg_lv_shelf_pal_on) return;
    fsg_lv_shelf_pal_on = 0;
    for (int i = 0; i < LV_SHELF_PAL_MAX; i++)
        bmp_set_palette_rgba((uint8_t)(LV_SHELF_PAL_BASE + i), 0);
}

static void lv_load_shelf_art(void)
{
    memset(lv_cache, 0, sizeof(lv_cache));
    lv_cache_clock = 0;
    if (fsg_shelf_load(FSG_SHELF_PATH))
    {
        const unsigned char *pal = fsg_shelf_pal();
        int npal = fsg_shelf_npal();
        if (pal && npal > 0)
        {
            if (npal > LV_SHELF_PAL_MAX) npal = LV_SHELF_PAL_MAX;
            for (int i = 0; i < npal; i++)
            {
                uint32_t rgb = ((uint32_t)pal[3 * i] << 16) |
                               ((uint32_t)pal[3 * i + 1] << 8) |
                               (uint32_t)pal[3 * i + 2];
                bmp_set_palette_rgba((uint8_t)(LV_SHELF_PAL_BASE + i), 0xFF000000u | rgb);
            }
            fsg_lv_shelf_pal_on = 1;
        }
    }
}

static void lv_unload_shelf_art(void)
{
    fsg_shelf_unload();
    lv_clear_shelf_pal();
    memset(lv_cache, 0, sizeof(lv_cache));
}

static const lv_thumb_slot_t *lv_get_thumb(int idx)
{
    int i;
    int free_slot = 0;
    uint32_t oldest = 0xFFFFFFFFu;
    const fsg_shelf_art_t *art;
    char stem[32];

    if (idx < 0 || idx >= fsg_shelf.count) return NULL;
    if (!fsg_lv_shelf_pal_on || !fsg_shelf_ready()) return NULL;

    lv_cache_clock++;
    for (i = 0; i < LV_CACHE_N; i++)
    {
        if (lv_cache[i].valid && lv_cache[i].film_idx == idx)
        {
            lv_cache[i].age = lv_cache_clock;
            return lv_cache[i].has_art ? &lv_cache[i] : NULL;
        }
        if (!lv_cache[i].valid)
        {
            free_slot = i;
            oldest = 0;
        }
        else if (lv_cache[i].age < oldest)
        {
            oldest = lv_cache[i].age;
            free_slot = i;
        }
    }

    lv_thumb_slot_t *slot = &lv_cache[free_slot];
    slot->film_idx = idx;
    slot->age = lv_cache_clock;
    slot->valid = 1;
    slot->has_art = 0;

    stem[0] = '\0';
    if (fsg_paths[idx][0])
    {
        const char *base = strrchr(fsg_paths[idx], '/');
        size_t n;
        base = base ? base + 1 : fsg_paths[idx];
        n = strlen(base);
        if (n > 4) n -= 4;
        if (n >= sizeof(stem)) n = sizeof(stem) - 1;
        memcpy(stem, base, n);
        stem[n] = '\0';
    }
    if (!stem[0]) return NULL;

    art = fsg_shelf_art(stem);
    if (!art || !art->px || art->w <= 0 || art->h <= 0)
        return NULL;

    for (int y = 0; y < LV_THUMB_H; y++)
    {
        int sy = (y * art->h) / LV_THUMB_H;
        const unsigned char *sr = art->px + sy * art->w;
        uint8_t *dr = slot->px + y * LV_THUMB_W;
        for (int x = 0; x < LV_THUMB_W; x++)
        {
            int sx = (x * art->w) / LV_THUMB_W;
            int pi = sr[sx];
            if (pi >= LV_SHELF_PAL_MAX) pi = 0;
            dr[x] = (uint8_t)(LV_SHELF_PAL_BASE + pi);
        }
    }
    slot->has_art = 1;
    return slot;
}

/* ---- clipped drawing helpers (caller holds BMP_LOCK) ---- */

static void lv_fill(int x, int y, int w, int h, uint8_t c)
{
    if (w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > 720) w = 720 - x;
    if (y + h > 480) h = 480 - y;
    if (w <= 0 || h <= 0) return;
    bmp_fill(c, x, y, w, h);
}

static void lv_rect_outline(int x, int y, int w, int h, int t, uint8_t c)
{
    lv_fill(x, y, w, t, c);
    lv_fill(x, y + h - t, w, t, c);
    lv_fill(x, y, t, h, c);
    lv_fill(x + w - t, y, t, h, c);
}

static void lv_blit_thumb(int dx, int dy, const uint8_t *px, int w, int h)
{
    uint8_t *bvram = bmp_vram();
    if (!bvram || !px) return;
    for (int y = 0; y < h; y++)
    {
        int py = dy + y;
        if (py < 0 || py >= 480) continue;
        uint8_t *row = bvram + py * BMPPITCH;
        const uint8_t *src = px + y * w;
        for (int x = 0; x < w; x++)
        {
            int px_i = dx + x;
            if (px_i < 0 || px_i >= 720) continue;
            row[px_i] = src[x];
        }
    }
}

static void lv_text_clipped(int x, int y, int fontspec, const char *str)
{
    if (!str || !str[0]) return;
    if (y < 0 || y >= 472 || x >= 716) return;
    if (x < 0) return;
    bmp_printf(fontspec, x, y, "%s", str);
}

static void lv_text_center(int cx, int y, int max_w, int fontspec, const char *str)
{
    int tw;
    if (!str || !str[0]) return;
    tw = bmp_string_width(fontspec, str);
    if (tw > max_w)
    {
        int nc = bmp_strlen_clipped(fontspec, str, max_w);
        char buf[24];
        if (nc <= 0) return;
        if (nc >= (int)sizeof(buf)) nc = (int)sizeof(buf) - 1;
        memcpy(buf, str, (size_t)nc);
        buf[nc] = '\0';
        tw = bmp_string_width(fontspec, buf);
        lv_text_clipped(cx - tw / 2, y, fontspec, buf);
    }
    else
    {
        lv_text_clipped(cx - tw / 2, y, fontspec, str);
    }
}

/* Crisp 35mm film canister + protruding leader tongue with sprocket holes. */
static void lv_draw_canister(int x, int y, int w, int h, uint8_t accent, int is_sel, const char *code)
{
    int body_w = (w >= 44) ? (w - 18) : w;
    int nub_w = body_w / 3;
    int nub_x = x + (body_w - nub_w) / 2;

    /* Drop shadow */
    lv_fill(x + 2, y + 6, body_w, h - 6, LV_C_DARK);

    /* Protruding 35mm film leader tongue on the right */
    if (w >= 44)
    {
        int tx = x + body_w - 1;
        int ty = y + 10;
        int tw = w - body_w + 1;
        int th = h - 18;
        lv_fill(tx, ty, tw, th, LV_C_DARK);
        lv_fill(tx, ty, tw, 1, LV_C_CARD_BD);
        lv_fill(tx, ty + th - 1, tw, 1, LV_C_CARD_BD);
        lv_fill(tx + tw - 1, ty, 1, th, LV_C_CARD_BD);
        /* Emulsion stripe */
        lv_fill(tx + 1, ty + 6, tw - 3, th - 12, LV_C_AMBER);
        lv_fill(tx + 1, ty + 6, tw - 3, 2, LV_C_ORANGE);
        /* Sprocket holes */
        for (int sx = tx + 3; sx + 3 < tx + tw; sx += 6)
        {
            lv_fill(sx, ty + 2, 3, 3, is_sel ? LV_C_WHITE : LV_C_SILVER);
            lv_fill(sx, ty + th - 5, 3, 3, is_sel ? LV_C_WHITE : LV_C_SILVER);
        }
    }

    /* Spool nub */
    lv_fill(nub_x, y, nub_w, 4, LV_C_SILVER);
    /* Top and bottom metal crimps */
    lv_fill(x, y + 4, body_w, 4, LV_C_SILVER);
    lv_fill(x + 1, y + 5, body_w - 2, 2, is_sel ? LV_C_WHITE : LV_C_MUTED);
    lv_fill(x, y + h - 4, body_w, 4, LV_C_SILVER);
    /* Dark canister cylinder */
    lv_fill(x, y + 8, body_w, h - 12, LV_C_DARK);
    /* Brand label band */
    lv_fill(x + 2, y + 11, body_w - 4, h - 18, accent);
    /* Vertical glossy highlight */
    lv_fill(x + 4, y + 11, 3, h - 18, LV_C_WHITE);
    /* Short stock code printed inside the canister label */
    if (code && code[0] && body_w >= 34 && h >= 42)
    {
        char short_code[5];
        int ci = 0;
        for (const char *p = code; *p && ci < 4; p++)
        {
            if (*p != ' ') short_code[ci++] = lv_upper(*p);
        }
        short_code[ci] = '\0';
        lv_fill(x + 8, y + h / 2 - 7, body_w - 11, 14, LV_C_DARK);
        lv_text_center(x + 8 + (body_w - 11) / 2, y + h / 2 - 6, body_w - 12,
                       FONT(FONT_SMALL, LV_C_WHITE, LV_C_DARK), short_code);
    }
}

static void lv_split_name(const char *src, char *l1, int c1, char *l2, int c2)
{
    int len;
    l1[0] = '\0';
    l2[0] = '\0';
    if (!src || !src[0]) return;
    /* Strip verbose brand prefix on compact cards so names don't cut mid-word. */
    if ((int)strlen(src) > c1 - 1)
    {
        if (lv_has_ci(src, "fujifilm ")) src += 9;
        else if (lv_has_ci(src, "kodak ")) src += 6;
        else if (lv_has_ci(src, "fuji ")) src += 5;
        else if (lv_has_ci(src, "ilford ")) src += 7;
        while (*src == ' ') src++;
    }
    len = (int)strlen(src);
    if (len <= c1 - 1)
    {
        memcpy(l1, src, (size_t)len);
        l1[len] = '\0';
        return;
    }
    int cut = -1;
    for (int i = c1 - 1; i >= 3; i--)
    {
        if (src[i] == ' ' || src[i] == '-' || src[i] == '_')
        {
            cut = i;
            break;
        }
    }
    if (cut < 0) cut = c1 - 1;
    memcpy(l1, src, (size_t)cut);
    l1[cut] = '\0';
    const char *rest = src + cut;
    while (*rest == ' ' || *rest == '-' || *rest == '_') rest++;
    int rlen = (int)strlen(rest);
    if (rlen >= c2) rlen = c2 - 1;
    if (rlen > 0)
    {
        memcpy(l2, rest, (size_t)rlen);
        l2[rlen] = '\0';
    }
}

static void lv_abbrev_pill_name(const char *src, char *out, int cap)
{
    int o = 0;
    if (!src || !src[0])
    {
        snprintf(out, (size_t)cap, "NONE");
        return;
    }
    /* Skip common brand prefixes so pill shows the recognizable stock name. */
    if (lv_has_ci(src, "fujifilm ") && strlen(src) > 9) src += 9;
    else if (lv_has_ci(src, "kodak ") && strlen(src) > 6) src += 6;
    else if (lv_has_ci(src, "fuji ") && strlen(src) > 5) src += 5;
    else if (lv_has_ci(src, "ilford ") && strlen(src) > 7) src += 7;
    while (*src == ' ') src++;
    while (*src && o < cap - 1)
    {
        if (*src == ' ') break; /* stop at first word (e.g. ColorPlu / Portra / Velvia) */
        out[o++] = *src++;
    }
    out[o] = '\0';
}

/* ---- floating [FILM] pill (Photo LV) ---- */

static void lv_erase_pill(void)
{
    BMP_LOCK(
        bmp_fill(COLOR_EMPTY, FSG_LV_PILL_X - 2, FSG_LV_PILL_Y - 2,
                 FSG_LV_PILL_W + 4, FSG_LV_PILL_H + 4);
    );
    ml_refresh_display_needed = 1;
    fsg_lv_pill_shown = 0;
}

/* "OFF" while the camera shows a Picture Style of its own. */
static const char *lv_pill_film(void)
{
    return fsgui_film_live() > 0 ? fsg_active_name : "OFF";
}

static void lv_draw_pill(void)
{
    char short_nm[9];
    char fit_nm[9];
    int fs_sub;
    int max_w = FSG_LV_PILL_W - 34;
    int nc;
    lv_abbrev_pill_name(lv_pill_film(), short_nm, sizeof(short_nm));
    if (!fsg_lv_palette_ready) lv_init_palette();
    bmp_set_palette_rgba(LV_C_PILL_ACC, lv_brand_argb(fsg_active_name,
        (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count) ? fsg_recs[fsg_active_idx].brand : ""));
    fs_sub = FONT(FONT_SMALL, LV_C_PILL_ACC, LV_C_PILL_BG);
    nc = bmp_strlen_clipped(fs_sub, short_nm, max_w);
    if (nc < 0) nc = 0;
    if (nc >= (int)sizeof(fit_nm)) nc = (int)sizeof(fit_nm) - 1;
    memcpy(fit_nm, short_nm, (size_t)nc);
    fit_nm[nc] = '\0';

    BMP_LOCK(
        lv_fill(FSG_LV_PILL_X, FSG_LV_PILL_Y, FSG_LV_PILL_W, FSG_LV_PILL_H, LV_C_PILL_BG);
        lv_rect_outline(FSG_LV_PILL_X, FSG_LV_PILL_Y, FSG_LV_PILL_W, FSG_LV_PILL_H, 2, LV_C_PILL_BD);
        lv_fill(FSG_LV_PILL_X + 2, FSG_LV_PILL_Y + 2, 4, FSG_LV_PILL_H - 4, LV_C_PILL_ACC);
        lv_draw_canister(FSG_LV_PILL_X + 10, FSG_LV_PILL_Y + 11, 14, 26, LV_C_PILL_ACC, 1, NULL);
        lv_text_clipped(FSG_LV_PILL_X + 28, FSG_LV_PILL_Y + 10,
                        FONT(FONT_SMALL, LV_C_WHITE, LV_C_PILL_BG), "FILM");
        lv_text_clipped(FSG_LV_PILL_X + 28, FSG_LV_PILL_Y + 26,
                        fs_sub, fit_nm);
    );
    snprintf(fsg_lv_last_pill_name, sizeof(fsg_lv_last_pill_name), "%s", short_nm);
    fsg_lv_pill_shown = 1;
    ml_refresh_display_needed = 1;
}

/* ---- translucent bottom bar ---- */

static void lv_draw_header(int sel, int cnt)
{
    const char *nm;
    const char *badge = "";
    uint8_t badge_col = LV_C_GREEN;

    if (fsg_lv_tab == 2)
    {
        int present = xpan_api_present();
        int cur = present ? xpan_api_mode() : 0;
        nm = present ? xpan_api_name(cur) : "Aspect (no xpan_mmu)";
        if (fsg_lv_aspect_req)
        {
            badge = "APPLY...";
            badge_col = LV_C_AMBER;
        }
        else if (fsg_lv_last_rc != 0)
        {
            badge = fsg_lv_status[0] ? fsg_lv_status : "ERR";
            badge_col = LV_C_RED;
        }
        else if (present && cur > 0)
        {
            badge = "LIVE";
            badge_col = LV_C_GREEN;
        }
    }
    else
    {
        nm = lv_is_film(sel) && cnt ? fsg_names[sel] : cnt ? "No film" : "(no films)";
        if (fsg_lv_apply_pending || fsg_apply_busy)
        {
            badge = fsg_lv_status[0] ? fsg_lv_status : "APPLY...";
            badge_col = LV_C_AMBER;
        }
        else if (fsg_lv_last_rc != 0)
        {
            badge = fsg_lv_status[0] ? fsg_lv_status : "ERR";
            badge_col = LV_C_RED;
        }
        else if (cnt && lv_is_live(sel))
        {
            badge = "LIVE";
            badge_col = LV_C_GREEN;
        }
    }

    lv_fill(0, FSG_LV_BAR_Y, 720, 2, LV_C_ACCENT);
    lv_fill(0, FSG_LV_HDR_Y, 720, FSG_LV_HDR_H, LV_C_HDR_BG);

    char hdr_nm[24];
    snprintf(hdr_nm, sizeof(hdr_nm), "%s", nm);
    lv_text_clipped(16, FSG_LV_HDR_Y + 4, FONT(FONT_MED, LV_C_WHITE, LV_C_HDR_BG), hdr_nm);
    int nw = bmp_string_width(FONT(FONT_MED, LV_C_WHITE, LV_C_HDR_BG), hdr_nm);
    if (badge[0] && 16 + nw + 12 < FSG_LV_BTN_FILM_X0 - 48)
    {
        int bx = 16 + nw + 10;
        int bw = bmp_string_width(FONT(FONT_SMALL, badge_col, LV_C_DARK), badge) + 10;
        lv_fill(bx, FSG_LV_HDR_Y + 7, bw, 18, LV_C_DARK);
        lv_rect_outline(bx, FSG_LV_HDR_Y + 7, bw, 18, 1, badge_col);
        lv_text_clipped(bx + 5, FSG_LV_HDR_Y + 10,
                        FONT(FONT_SMALL, badge_col, LV_C_DARK), badge);
    }

    /* Header buttons: [FILM] [WB] [RATIO] [FULL] [X] */
    struct { int x0, x1; const char *lbl; int active; } btns[5] = {
        { FSG_LV_BTN_FILM_X0,  FSG_LV_BTN_FILM_X1,  "FILM",  fsg_lv_tab == 0 },
        { FSG_LV_BTN_WB_X0,    FSG_LV_BTN_WB_X1,    "WB",    fsg_lv_tab == 1 },
        { FSG_LV_BTN_RATIO_X0, FSG_LV_BTN_RATIO_X1, "RATIO", fsg_lv_tab == 2 },
        { FSG_LV_BTN_FULL_X0,  FSG_LV_BTN_FULL_X1,  "FULL",  0 },
        { FSG_LV_BTN_CLOSE_X0, FSG_LV_BTN_CLOSE_X1, "X",     0 },
    };
    for (int i = 0; i < 5; i++)
    {
        int w = btns[i].x1 - btns[i].x0;
        uint8_t bg = btns[i].active ? LV_C_ACCENT : LV_C_CARD_BG;
        uint8_t bd = btns[i].active ? LV_C_WHITE : LV_C_CARD_BD;
        uint8_t fg = btns[i].active ? LV_C_WHITE : LV_C_MUTED;
        lv_fill(btns[i].x0, FSG_LV_TAB_Y0, w, FSG_LV_TAB_Y1 - FSG_LV_TAB_Y0, bg);
        lv_rect_outline(btns[i].x0, FSG_LV_TAB_Y0, w, FSG_LV_TAB_Y1 - FSG_LV_TAB_Y0, 1, bd);
        lv_text_center((btns[i].x0 + btns[i].x1) / 2, FSG_LV_TAB_Y0 + 8, w - 4,
                       FONT(FONT_SMALL, fg, bg), btns[i].lbl);
    }
}

static void lv_draw_film_carousel(int sel, int cnt)
{
    lv_fill(0, FSG_LV_BODY_Y, 720, FSG_LV_BODY_H, LV_C_BAR_BG);
    if (cnt <= 0)
    {
        lv_text_center(360, FSG_LV_BODY_Y + 52, 400,
                       FONT(FONT_MED, LV_C_MUTED, LV_C_BAR_BG), "No films in ML/FILM/");
        return;
    }

    /* The strip is a ring: walk over the places on it that are on the screen. The
     * selected card is at place `sel`; the spring was brought near it. */
    int scroll_px = (int)(((long long)fsg_lv_spring.x * FSG_LV_CARD_PITCH) / 65536) - fsg_lv_drag_px;
    int first = (scroll_px - 360) / FSG_LV_CARD_PITCH - 1;
    int last = first + 720 / FSG_LV_CARD_PITCH + 3;

    for (int k = first; k <= last; k++)
    {
        int i = fsg_ring_step(0, k, cnt);
        int film = lv_is_film(i);
        const char *nm = film ? fsg_names[i] : "No film";
        int cx = 360 + k * FSG_LV_CARD_PITCH - scroll_px;
        int is_sel = (k == sel);
        int cw = is_sel ? 124 : 114;
        int ch = is_sel ? 112 : 100;
        int x = cx - cw / 2;
        int y = is_sel ? 336 : 342;
        uint8_t bg = is_sel ? LV_C_CARD_SEL : LV_C_CARD_BG;
        uint8_t accent = film ? lv_brand_slot(nm, fsg_recs[i].brand) : LV_C_MUTED;

        if (x + cw < -4 || x > 724) continue;

        lv_fill(x, y, cw, ch, bg);
        if (is_sel)
        {
            lv_rect_outline(x, y, cw, ch, 3, LV_C_ACCENT);
            lv_fill(x + 3, y + 3, cw - 6, 3, accent);
        }
        else
        {
            lv_rect_outline(x, y, cw, ch, 1, LV_C_CARD_BD);
            lv_fill(x + 1, y + 1, cw - 2, 2, accent);
        }

        /* Film image: real SHELF.DAT label thumbnail or crisp 35mm canister */
        const lv_thumb_slot_t *th = film ? lv_get_thumb(i) : NULL;
        int art_y = y + (is_sel ? 9 : 7);
        if (!film)
        {
            lv_rect_outline(cx - 33, art_y, 66, 50, 1, LV_C_MUTED);
            lv_text_center(cx, art_y + 19, 60, FONT(FONT_SMALL, LV_C_WHITE, bg), "OFF");
        }
        else if (th)
        {
            int fx = cx - (LV_THUMB_W + 6) / 2;
            lv_fill(fx, art_y, LV_THUMB_W + 6, LV_THUMB_H + 4, LV_C_DARK);
            lv_blit_thumb(fx + 3, art_y + 2, th->px, LV_THUMB_W, LV_THUMB_H);
            /* Subtle film sprocket ticks on left/right of label frame */
            for (int sy = art_y + 5; sy + 4 < art_y + LV_THUMB_H + 2; sy += 11)
            {
                lv_fill(fx + 1, sy, 1, 4, LV_C_SILVER);
                lv_fill(fx + LV_THUMB_W + 4, sy, 1, 4, LV_C_SILVER);
            }
        }
        else
        {
            int can_w = 56;
            int can_h = is_sel ? 52 : 46;
            lv_draw_canister(cx - can_w / 2, art_y + 2, can_w, can_h, accent, is_sel, nm);
        }

        /* Active indicator dot */
        if (lv_is_live(i))
        {
            lv_fill(x + cw - 12, y + 8, 6, 6, LV_C_GREEN);
        }

        /* Film name (up to 2 lines, centered) */
        char l1[16], l2[16];
        lv_split_name(nm, l1, 14, l2, sizeof(l2));
        int ny = y + (is_sel ? 66 : 58);
        if (!l2[0]) ny += 6; /* vertically center single-line names */
        lv_text_center(cx, ny, cw - 10,
                       FONT(FONT_SMALL, is_sel ? LV_C_WHITE : LV_C_MUTED, bg), l1);
        if (l2[0])
            lv_text_center(cx, ny + 14, cw - 10,
                           FONT(FONT_SMALL, is_sel ? LV_C_AMBER : LV_C_MUTED, bg), l2);
    }

    /* Edge scroll chevrons */
    for (int side = 0; side < 2; side++)
    {
        int bx = side ? 698 : 0;
        lv_fill(bx, 368, 22, 48, LV_C_HDR_BG);
        lv_rect_outline(bx, 368, 22, 48, 1, LV_C_CARD_BD);
        lv_text_center(bx + 11, 386, 20, FONT(FONT_SMALL, LV_C_WHITE, LV_C_HDR_BG), side ? ">" : "<");
    }
}

int fsgui_lv_wb_mode_from_pill(int pill_idx)
{
    static const int map[FSG_LV_WB_PILL_N] = {
        FSG_WB_MODE_AWB,
        FSG_WB_MODE_DAYLIGHT,
        FSG_WB_MODE_SHADE,
        FSG_WB_MODE_CLOUDY,
        FSG_WB_MODE_TUNGSTEN,
        FSG_WB_MODE_KELVIN,
    };
    if (pill_idx < 0 || pill_idx >= FSG_LV_WB_PILL_N) return FSG_WB_MODE_AWB;
    return map[pill_idx];
}

static void lv_draw_wb_tab(void)
{
    static const char *const plabels[FSG_LV_WB_PILL_N] = {
        "AWB", "DAY", "SHD", "CLD", "TNG", "K"
    };
    lv_fill(0, FSG_LV_BODY_Y, 720, FSG_LV_BODY_H, LV_C_BAR_BG);

    /* 1. WB mode pills */
    for (int i = 0; i < FSG_LV_WB_PILL_N; i++)
    {
        int px = FSG_LV_WB_PILL_X0 + i * (FSG_LV_WB_PILL_W + FSG_LV_WB_PILL_GAP);
        int active = (fsg_wb.wb_mode == fsgui_lv_wb_mode_from_pill(i));
        uint8_t bg = active ? LV_C_ACCENT : LV_C_CARD_BG;
        uint8_t bd = active ? LV_C_WHITE : LV_C_CARD_BD;
        uint8_t fg = active ? LV_C_WHITE : LV_C_MUTED;
        lv_fill(px, FSG_LV_WB_PILL_Y0, FSG_LV_WB_PILL_W, FSG_LV_WB_PILL_Y1 - FSG_LV_WB_PILL_Y0, bg);
        lv_rect_outline(px, FSG_LV_WB_PILL_Y0, FSG_LV_WB_PILL_W, FSG_LV_WB_PILL_Y1 - FSG_LV_WB_PILL_Y0, 1, bd);
        lv_text_center(px + FSG_LV_WB_PILL_W / 2, FSG_LV_WB_PILL_Y0 + 10, FSG_LV_WB_PILL_W - 2,
                       FONT(FONT_SMALL, fg, bg), plabels[i]);
    }

    /* 2. Kelvin slider */
    int k = lv_clamp(fsg_wb.kelvin >= FSG_WB_K_MIN ? fsg_wb.kelvin : 5500,
                     FSG_WB_K_MIN, FSG_WB_K_MAX);
    int is_k = (fsg_wb.wb_mode == FSG_WB_MODE_KELVIN);
    lv_fill(FSG_LV_WB_K_MIN_X0, FSG_LV_WB_K_Y0, 26, 38, LV_C_CARD_BG);
    lv_rect_outline(FSG_LV_WB_K_MIN_X0, FSG_LV_WB_K_Y0, 26, 38, 1, LV_C_CARD_BD);
    lv_text_center(FSG_LV_WB_K_MIN_X0 + 13, FSG_LV_WB_K_Y0 + 12, 22,
                   FONT(FONT_SMALL, LV_C_WHITE, LV_C_CARD_BG), "-");

    lv_fill(FSG_LV_WB_K_PLS_X0, FSG_LV_WB_K_Y0, 26, 38, LV_C_CARD_BG);
    lv_rect_outline(FSG_LV_WB_K_PLS_X0, FSG_LV_WB_K_Y0, 26, 38, 1, LV_C_CARD_BD);
    lv_text_center(FSG_LV_WB_K_PLS_X0 + 13, FSG_LV_WB_K_Y0 + 12, 22,
                   FONT(FONT_SMALL, LV_C_WHITE, LV_C_CARD_BG), "+");

    int sw = FSG_LV_WB_K_SLD_X1 - FSG_LV_WB_K_SLD_X0;
    int ty = FSG_LV_WB_K_Y0 + 15;
    lv_fill(FSG_LV_WB_K_SLD_X0, ty, sw / 4, 8, LV_C_BLUE);
    lv_fill(FSG_LV_WB_K_SLD_X0 + sw / 4, ty, sw / 4, 8, LV_C_CYAN);
    lv_fill(FSG_LV_WB_K_SLD_X0 + sw / 2, ty, sw / 4, 8, LV_C_WHITE);
    lv_fill(FSG_LV_WB_K_SLD_X0 + (sw * 3) / 4, ty, sw - (sw * 3) / 4, 8, LV_C_AMBER);
    lv_rect_outline(FSG_LV_WB_K_SLD_X0, ty, sw, 8, 1, is_k ? LV_C_WHITE : LV_C_CARD_BD);
    int kx = FSG_LV_WB_K_SLD_X0 + ((k - FSG_WB_K_MIN) * (sw - 8)) / (FSG_WB_K_MAX - FSG_WB_K_MIN);
    lv_fill(kx, FSG_LV_WB_K_Y0 + 8, 8, 22, is_k ? LV_C_WHITE : LV_C_MUTED);
    lv_rect_outline(kx, FSG_LV_WB_K_Y0 + 8, 8, 22, 1, LV_C_DARK);

    char kbuf[24];
    snprintf(kbuf, sizeof(kbuf), "KELVIN: %dK", k);
    lv_text_center((FSG_LV_WB_K_SLD_X0 + FSG_LV_WB_K_SLD_X1) / 2, 430, 180,
                   FONT(FONT_SMALL, is_k ? LV_C_AMBER : LV_C_MUTED, LV_C_BAR_BG), kbuf);

    /* 3. 2D WB Shift pad */
    lv_fill(FSG_LV_WB_PAD_X0, FSG_LV_WB_PAD_Y0, FSG_LV_WB_PAD_W, FSG_LV_WB_PAD_H, LV_C_DARK);
    /* Corner color hints: TL=Blue+Green, TR=Blue+Magenta, BL=Amber+Green, BR=Amber+Magenta */
    lv_fill(FSG_LV_WB_PAD_X0 + 2, FSG_LV_WB_PAD_Y0 + 2, 6, 6, LV_C_CYAN);
    lv_fill(FSG_LV_WB_PAD_X1 - 8, FSG_LV_WB_PAD_Y0 + 2, 6, 6, LV_C_BLUE);
    lv_fill(FSG_LV_WB_PAD_X0 + 2, FSG_LV_WB_PAD_Y1 - 8, 6, 6, LV_C_GREEN);
    lv_fill(FSG_LV_WB_PAD_X1 - 8, FSG_LV_WB_PAD_Y1 - 8, 6, 6, LV_C_ORANGE);
    /* Subtle grid lines */
    int pcx = FSG_LV_WB_PAD_X0 + FSG_LV_WB_PAD_W / 2;
    int pcy = FSG_LV_WB_PAD_Y0 + FSG_LV_WB_PAD_H / 2;
    lv_fill(FSG_LV_WB_PAD_X0, pcy, FSG_LV_WB_PAD_W, 1, LV_C_CARD_BD);
    lv_fill(pcx, FSG_LV_WB_PAD_Y0, 1, FSG_LV_WB_PAD_H, LV_C_CARD_BD);
    lv_rect_outline(FSG_LV_WB_PAD_X0, FSG_LV_WB_PAD_Y0, FSG_LV_WB_PAD_W, FSG_LV_WB_PAD_H, 1, LV_C_CARD_BD);
    lv_text_clipped(pcx - 4, FSG_LV_WB_PAD_Y0 + 4, FONT(FONT_SMALL, LV_C_BLUE, LV_C_DARK), "B");
    lv_text_clipped(pcx - 4, FSG_LV_WB_PAD_Y1 - 16, FONT(FONT_SMALL, LV_C_AMBER, LV_C_DARK), "A");
    lv_text_clipped(FSG_LV_WB_PAD_X0 + 6, pcy - 6, FONT(FONT_SMALL, LV_C_GREEN, LV_C_DARK), "G");
    lv_text_clipped(FSG_LV_WB_PAD_X1 - 14, pcy - 6, FONT(FONT_SMALL, LV_C_RED, LV_C_DARK), "M");

    /* Crosshair dot at (r, b) */
    int dot_x = FSG_LV_WB_PAD_X0 + 8 + ((lv_clamp(fsg_wb.r, -9, 9) + 9) * (FSG_LV_WB_PAD_W - 16)) / 18;
    int dot_y = FSG_LV_WB_PAD_Y0 + 8 + ((9 - lv_clamp(fsg_wb.b, -9, 9)) * (FSG_LV_WB_PAD_H - 16)) / 18;
    lv_fill(dot_x - 4, dot_y - 4, 9, 9, LV_C_AMBER);
    lv_rect_outline(dot_x - 4, dot_y - 4, 9, 9, 1, LV_C_WHITE);

    /* 4. Live readout + [RESET] / [SAVE] buttons */
    char buf1[32], buf2[32];
    int ba = -fsg_wb.b;
    int gm = -fsg_wb.r;
    if (fsg_wb.wb_mode == FSG_WB_MODE_KELVIN)
        snprintf(buf1, sizeof(buf1), "WB: %dK", k);
    else
        snprintf(buf1, sizeof(buf1), "WB: %s", fsg_wb_mode_name(fsg_wb.wb_mode));
    snprintf(buf2, sizeof(buf2), "BA:%s%d GM:%s%d", fsg_sgn(ba), ba, fsg_sgn(gm), gm);
    lv_text_clipped(484, 344, FONT(FONT_MED, LV_C_WHITE, LV_C_BAR_BG), buf1);
    lv_text_clipped(484, 372, FONT(FONT_SMALL, LV_C_AMBER, LV_C_BAR_BG), buf2);
    lv_text_clipped(484, 390, FONT(FONT_SMALL, fsg_wb.saved_rec ? LV_C_GREEN : LV_C_MUTED, LV_C_BAR_BG),
                    fsg_lv_wb_dirty ? "APPLY..." : (fsg_wb.saved_rec ? "SAVED .REC" : "IN CAMERA"));

    lv_fill(FSG_LV_WB_RST_X0, FSG_LV_WB_ACT_Y0, FSG_LV_WB_RST_X1 - FSG_LV_WB_RST_X0,
            FSG_LV_WB_ACT_Y1 - FSG_LV_WB_ACT_Y0, LV_C_CARD_BG);
    lv_rect_outline(FSG_LV_WB_RST_X0, FSG_LV_WB_ACT_Y0, FSG_LV_WB_RST_X1 - FSG_LV_WB_RST_X0,
                    FSG_LV_WB_ACT_Y1 - FSG_LV_WB_ACT_Y0, 1, LV_C_CARD_BD);
    lv_text_center((FSG_LV_WB_RST_X0 + FSG_LV_WB_RST_X1) / 2, FSG_LV_WB_ACT_Y0 + 11, 100,
                   FONT(FONT_SMALL, LV_C_WHITE, LV_C_CARD_BG), "RESET 0/0");

    lv_fill(FSG_LV_WB_SAV_X0, FSG_LV_WB_ACT_Y0, FSG_LV_WB_SAV_X1 - FSG_LV_WB_SAV_X0,
            FSG_LV_WB_ACT_Y1 - FSG_LV_WB_ACT_Y0, LV_C_CARD_BG);
    lv_rect_outline(FSG_LV_WB_SAV_X0, FSG_LV_WB_ACT_Y0, FSG_LV_WB_SAV_X1 - FSG_LV_WB_SAV_X0,
                    FSG_LV_WB_ACT_Y1 - FSG_LV_WB_ACT_Y0, 1, LV_C_GREEN);
    lv_text_center((FSG_LV_WB_SAV_X0 + FSG_LV_WB_SAV_X1) / 2, FSG_LV_WB_ACT_Y0 + 11, 100,
                   FONT(FONT_SMALL, LV_C_GREEN, LV_C_CARD_BG), "SAVE .REC");
}

static const struct {
    const char *ratio;
    const char *sub;
    int h;
    int icon_h;
} lv_asp_items[FSG_LV_ASPECT_N] = {
    { "16:9",   "STOCK",  3368, 25 },
    { "65:24",  "XPAN",   2208, 16 },
    { "2.39:1", "SCOPE",  2512, 19 },
    { "2.35:1", "CINEMA", 2560, 19 },
    { "2.00:1", "UNIVIS", 3008, 22 },
    { "1.85:1", "FLAT",   3248, 24 },
    { "3:1",    "6x17",   2000, 15 },
};

static void lv_draw_aspect_tab(void)
{
    int present = xpan_api_present();
    int active = present ? xpan_api_mode() : -1;
    int lv_m = present ? xpan_api_lv_mode() : 0;
    int sel = lv_clamp(fsg_lv_aspect_sel, 0, FSG_LV_ASPECT_N - 1);
    const char *lv_lbl = (lv_m == 1) ? "LV: MAIN"
                       : (lv_m == 2) ? "LV: ALT"
                       :               "LV: OFF";
    char info[64];

    lv_fill(0, FSG_LV_BODY_Y, 720, FSG_LV_BODY_H, LV_C_BAR_BG);

    for (int i = 0; i < FSG_LV_ASPECT_N; i++)
    {
        int x = FSG_LV_ASP_CARD_X0 + i * (FSG_LV_ASP_CARD_W + FSG_LV_ASP_CARD_GAP);
        int y = FSG_LV_ASP_CARD_Y0;
        int w = FSG_LV_ASP_CARD_W;
        int h = FSG_LV_ASP_CARD_Y1 - FSG_LV_ASP_CARD_Y0;
        int is_sel = (i == sel);
        int is_act = (present && i == active);
        uint8_t bg = is_sel ? LV_C_CARD_SEL : LV_C_CARD_BG;
        uint8_t bd = is_sel ? LV_C_ACCENT : LV_C_CARD_BD;
        int fw = 56, fh = 28;
        int fx = x + (w - fw) / 2;
        int fy = y + 7;
        int ih = lv_asp_items[i].icon_h;
        int iy = fy + (fh - ih) / 2;

        lv_fill(x, y, w, h, bg);
        lv_rect_outline(x, y, w, h, is_sel ? 2 : 1, bd);

        /* Proportional aspect crop frame inside 3:2 outer box */
        lv_fill(fx, fy, fw, fh, LV_C_DARK);
        lv_rect_outline(fx, fy, fw, fh, 1, LV_C_CARD_BD);
        lv_fill(fx + 1, iy, fw - 2, ih, is_act ? LV_C_GREEN : (is_sel ? LV_C_AMBER : LV_C_MUTED));

        if (is_act)
            lv_fill(x + w - 10, y + 6, 6, 6, LV_C_GREEN);

        lv_text_center(x + w / 2, y + 38, w - 6,
                       FONT(FONT_SMALL, is_sel ? LV_C_WHITE : LV_C_SILVER, bg),
                       lv_asp_items[i].ratio);
        lv_text_center(x + w / 2, y + 51, w - 6,
                       FONT(FONT_SMALL, is_act ? LV_C_GREEN : LV_C_MUTED, bg),
                       lv_asp_items[i].sub);
    }

    if (!present)
        snprintf(info, sizeof(info), "Load xpan_mmu.mo for Native Aspect");
    else if (fsg_lv_status[0])
        snprintf(info, sizeof(info), "%s", fsg_lv_status);
    else
        snprintf(info, sizeof(info), "6000x%d JPEG  (Canon: 16:9 slot)", lv_asp_items[sel].h);

    lv_text_clipped(16, FSG_LV_ASP_ACT_Y0 + 10,
                    FONT(FONT_SMALL, fsg_lv_last_rc != 0 ? LV_C_RED : (present ? LV_C_AMBER : LV_C_MUTED), LV_C_BAR_BG),
                    info);

    /* [LV: MAIN / ALT / OFF] */
    {
        uint8_t bg = (lv_m > 0 && present) ? LV_C_CARD_SEL : LV_C_CARD_BG;
        uint8_t bd = (lv_m > 0 && present) ? LV_C_GREEN : LV_C_CARD_BD;
        uint8_t fg = (lv_m > 0 && present) ? LV_C_GREEN : LV_C_MUTED;
        int w = FSG_LV_ASP_LV_X1 - FSG_LV_ASP_LV_X0;
        int h = FSG_LV_ASP_ACT_Y1 - FSG_LV_ASP_ACT_Y0;
        lv_fill(FSG_LV_ASP_LV_X0, FSG_LV_ASP_ACT_Y0, w, h, bg);
        lv_rect_outline(FSG_LV_ASP_LV_X0, FSG_LV_ASP_ACT_Y0, w, h, 1, bd);
        lv_text_center((FSG_LV_ASP_LV_X0 + FSG_LV_ASP_LV_X1) / 2, FSG_LV_ASP_ACT_Y0 + 11, w - 8,
                       FONT(FONT_SMALL, fg, bg), lv_lbl);
    }

    /* [RESET 16:9] */
    {
        int w = FSG_LV_ASP_RST_X1 - FSG_LV_ASP_RST_X0;
        int h = FSG_LV_ASP_ACT_Y1 - FSG_LV_ASP_ACT_Y0;
        lv_fill(FSG_LV_ASP_RST_X0, FSG_LV_ASP_ACT_Y0, w, h, LV_C_CARD_BG);
        lv_rect_outline(FSG_LV_ASP_RST_X0, FSG_LV_ASP_ACT_Y0, w, h, 1, LV_C_CARD_BD);
        lv_text_center((FSG_LV_ASP_RST_X0 + FSG_LV_ASP_RST_X1) / 2, FSG_LV_ASP_ACT_Y0 + 11, w - 8,
                       FONT(FONT_SMALL, LV_C_WHITE, LV_C_CARD_BG), "RESET 16:9");
    }
}

static void lv_draw_bar(void)
{
    int cnt = lv_slots();
    int sel = (cnt > 0) ? lv_clamp(fsg_lv_sel, 0, cnt - 1) : 0;
    const char *hint;
    char ctr[40], odd[16];

    /* right side of the footer: the group and the place in it */
    ctr[0] = '\0';
    if (fsg_lv_tab == 2)
    {
        int s = lv_clamp(fsg_lv_aspect_sel, 0, FSG_LV_ASPECT_N - 1);
        snprintf(ctr, sizeof(ctr), "%s  %d/%d", lv_asp_items[s].ratio, s + 1, FSG_LV_ASPECT_N);
    }
    else if (cnt > 0 && lv_is_film(sel))
    {
        int a = sel, b = sel;
        while (a > 0 && fsg_group[a - 1] == fsg_group[sel]) a--;
        while (b < fsg_shelf.count - 1 && fsg_group[b + 1] == fsg_group[sel]) b++;
        snprintf(ctr, sizeof(ctr), "%s  %d/%d", fsg_group_names[fsg_group[sel]], sel - a + 1, b - a + 1);
    }
    else if (fsg_active_idx < 0 && fsg_active_name[0])
        snprintf(ctr, sizeof(ctr), "now: %s", fsg_active_name);     /* from the module "looks" */
    hint = (fsg_lv_tab == 2) ? "L/R/Dial: Ratio  UP/DN: LV  PLAY: 16:9  INFO: Film  MENU: Close"
         : (fsg_lv_tab == 1) ? "Arrows: Shift  Dial: Kelvin  PLAY: Save  INFO: Ratio  MENU: Close"
                             : "L/R: Film  UP/DOWN: Group  INFO: WB  MENU: Close";
    if (fsg_lv_odd_key >= 0)
    {
        snprintf(odd, sizeof(odd), "key %02X", fsg_lv_odd_key);
        hint = odd;
    }

    if (!fsg_lv_palette_ready) lv_init_palette();

    BMP_LOCK(
        /* Erase floating pill area once when transitioning open */
        if (fsg_lv_pill_shown)
        {
            bmp_fill(COLOR_EMPTY, FSG_LV_PILL_X - 2, FSG_LV_PILL_Y - 2,
                     FSG_LV_PILL_W + 4, FSG_LV_PILL_H + 4);
            fsg_lv_pill_shown = 0;
        }
        lv_draw_header(sel, cnt);
        if (fsg_lv_tab == 2)      lv_draw_aspect_tab();
        else if (fsg_lv_tab == 1) lv_draw_wb_tab();
        else                      lv_draw_film_carousel(sel, cnt);

        /* Footer */
        lv_fill(0, FSG_LV_FTR_Y, 720, FSG_LV_FTR_H, LV_C_HDR_BG);
        lv_text_clipped(16, FSG_LV_FTR_Y + 6, FONT(FONT_SMALL, LV_C_MUTED, LV_C_HDR_BG), hint);
        lv_text_clipped(704 - bmp_string_width(FONT(FONT_SMALL, LV_C_AMBER, LV_C_HDR_BG), ctr),
                        FSG_LV_FTR_Y + 6, FONT(FONT_SMALL, LV_C_AMBER, LV_C_HDR_BG), ctr);
    );
    ml_refresh_display_needed = 1;
}

/* ---- public scheduling / lifecycle ---- */

static void lv_select(int slot, int delay_ms)
{
    fsg_lv_sel = slot;
    fsg_lv_odd_key = -1;
    fsg_lv_apply_due_ms = get_ms_clock() + delay_ms;
    fsg_lv_apply_pending = 1;
    fsg_lv_dirty = 1;
}

/* `step` cards to the right (keys, dials, touch). It is applied when the user has
 * stayed on the card for delay_ms. */
void fsgui_lv_step(int step, int delay_ms)
{
    int cnt = lv_slots();
    if (cnt > 0) lv_select(fsg_ring_step(fsg_lv_sel, step, cnt), delay_ms);
}

static void lv_group(int dir)
{
    int cnt = lv_slots(), sel = fsg_lv_sel;
    if (cnt <= 0) return;
    if (!lv_is_film(sel))                       /* from "No film": first or last group */
    {
        sel = (dir > 0) ? 0 : fsg_shelf.count - 1;
        while (sel > 0 && fsg_group[sel - 1] == fsg_group[sel]) sel--;
    }
    else sel = fsg_group_step(fsg_group, fsg_shelf.count, sel, dir);
    lv_select(sel, 350);
}

void fsgui_lv_select_aspect(int idx, int delay_ms)
{
    fsg_lv_aspect_sel = lv_clamp(idx, 0, FSG_LV_ASPECT_N - 1);
    fsg_lv_odd_key = -1;
    fsg_lv_last_rc = 0;
    fsg_lv_status[0] = '\0';
    fsg_lv_aspect_due_ms = get_ms_clock() + delay_ms;
    fsg_lv_aspect_req = fsg_lv_aspect_sel + 1;
    fsg_lv_dirty = 1;
}

void fsgui_lv_schedule_wb(int delay_ms)
{
    fsg_lv_wb_due_ms = get_ms_clock() + delay_ms;
    fsg_lv_wb_dirty = 1;
    fsg_lv_dirty = 1;
}

void fsgui_lv_open(int tab)
{
    if (fsg_run || gui_menu_shown() || RECORDING || !lv || is_movie_mode())
        return;
    fsgui_touch_reset();
    fsg_lv_deferred_open = 0;
    fsg_lv_tab = (tab >= 0 && tab <= 2) ? tab : 0;
    fsg_lv_drag_active = 0;
    fsg_lv_drag_px = 0;
    fsg_lv_open_full_req = 0;
    fsg_lv_aspect_sel = xpan_api_present() ? lv_clamp(xpan_api_mode(), 0, FSG_LV_ASPECT_N - 1) : 0;
    fsg_lv_aspect_req = 0;
    fsg_lv_xpan_lv_req = 0;
    if (fsg_shelf.count > 0)
        fsg_lv_sel = (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
                     ? fsg_active_idx : fsg_shelf.count;
    fsg_lv_captured_inputs = 1;
    ml_ui_capture_inputs = 1;
    lv_cross_take();
    fsg_lv_need_init = 1;
    fsg_lv_dirty = 1;
    fsg_lv_open = 1;
    fsgui_lv_ensure_task();
}

void fsgui_lv_open_after_menu(int tab)
{
    fsg_lv_tab = (tab >= 0 && tab <= 2) ? tab : 0;
    fsg_lv_deferred_due_ms = get_ms_clock() + 1500;
    fsg_lv_deferred_open = 1;
    fsgui_lv_ensure_task();
}

void fsgui_lv_close(void)
{
    if (!fsg_lv_open) return;
    fsg_lv_open = 0;
    fsg_lv_drag_active = 0;
    fsg_lv_drag_px = 0;
    fsg_lv_apply_pending = 0;
    fsg_lv_aspect_req = 0;
    fsg_lv_xpan_lv_req = 0;
    fsg_lv_wb_dirty = 0;
    lv_cross_give_back();
    if (fsg_lv_captured_inputs)
    {
        fsg_lv_captured_inputs = 0;
        if (!fsg_run) ml_ui_capture_inputs = 0;
    }
    fsgui_touch_mark_close();
}

unsigned int fsgui_lv_keypress_raw(struct event *ev)
{
    int p;
    if (!ev) return FSGUI_KEY_PASS;
    p = ev->param;
    if (fsg_lv_open && p >= 0 && p < 0x9F && fsg_lv_key_n < COUNT(fsg_lv_keys))
        fsg_lv_keys[fsg_lv_key_n++] = (uint8_t)p;

    /* Eat matching unpress after opening/closing via M-Fn or shortcut button */
    if (p == 0x23 && fsg_lv_eat_unpress_mfn)
    {
        fsg_lv_eat_unpress_mfn = 0;
        return FSGUI_KEY_EATEN;
    }
    if (fsgui_shortcut_is_unpress(p) && fsg_lv_eat_unpress_sc)
    {
        fsg_lv_eat_unpress_sc = 0;
        return FSGUI_KEY_EATEN;
    }

    if (!fsg_lv_open)
        return FSGUI_KEY_PASS;

    /* Half-shutter dismisses bar and passes through to Canon AF/metering */
    if (p == 0x9F)
    {
        fsgui_lv_close();
        return FSGUI_KEY_PASS;
    }

    /* MENU / TRASH / M-Fn / shortcut button close bar cleanly */
    if (p == 0x0C || p == 0x14 || p == 0x22 || fsgui_shortcut_is_press(p))
    {
        if (p == 0x22) fsg_lv_eat_unpress_mfn = 1;
        if (fsgui_shortcut_is_press(p)) fsg_lv_eat_unpress_sc = 1;
        fsgui_lv_close();
        return FSGUI_KEY_EATEN;
    }

    /* Q / INFO cycles FILM -> WB -> RATIO -> FILM */
    if (p == 0x0E)
    {
        fsg_lv_tab = (fsg_lv_tab + 1) % 3;
        fsg_lv_odd_key = -1;
        fsg_lv_status[0] = '\0';
        fsg_lv_last_rc = 0;
        fsg_lv_dirty = 1;
        return FSGUI_KEY_EATEN;
    }

    if (fsg_lv_tab == 0)
    {
        if (p == 0x3E || p == 0x79 || p == 0x7D || p == 0x7B ||
            p == 0x08 || p == 0x01 || p == 0x02 || p == 0x05 || p == 0x06)
        {
            fsgui_lv_step(-1, 220);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C || p == 0x78 || p == 0x7C || p == 0x77 ||
            p == 0x09 || p == 0x00 || p == 0x03 || p == 0x04 || p == 0x07)
        {
            fsgui_lv_step(1, 220);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x40 || p == 0x42)
        {
            lv_group(p == 0x42 ? 1 : -1);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x0A) /* SET */
        {
            if (lv_slots() > 0 && (fsg_lv_apply_pending || !lv_is_live(fsg_lv_sel)))
                lv_select(fsg_lv_sel, 0);
            else
                fsgui_lv_close();
            return FSGUI_KEY_EATEN;
        }
    }
    else if (fsg_lv_tab == 2)
    {
        if (p == 0x3E || p == 0x79 || p == 0x7D || p == 0x7B ||
            p == 0x08 || p == 0x01 || p == 0x02 || p == 0x05 || p == 0x06)
        {
            int next = (fsg_lv_aspect_sel + FSG_LV_ASPECT_N - 1) % FSG_LV_ASPECT_N;
            fsgui_lv_select_aspect(next, 220);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C || p == 0x78 || p == 0x7C || p == 0x77 ||
            p == 0x09 || p == 0x00 || p == 0x03 || p == 0x04 || p == 0x07)
        {
            int next = (fsg_lv_aspect_sel + 1) % FSG_LV_ASPECT_N;
            fsgui_lv_select_aspect(next, 220);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x40 || p == 0x42)
        {
            fsg_lv_xpan_lv_req = 1;
            fsg_lv_dirty = 1;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x12) /* PLAY: reset to 16:9 Stock */
        {
            fsgui_lv_select_aspect(0, 0);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x0A) /* SET: apply immediately */
        {
            fsgui_lv_select_aspect(fsg_lv_aspect_sel, 0);
            return FSGUI_KEY_EATEN;
        }
    }
    else
    {
        if (p == 0x3E)
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C)
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x40)
        {
            if (fsg_wb.b < 9) fsg_wb.b++;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x42)
        {
            if (fsg_wb.b > -9) fsg_wb.b--;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x08 || p == 0x09 || p == 0x06 || p == 0x07)
        {
            int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                    ? fsg_wb.kelvin : 5500;
            int up = (p == 0x09 || p == 0x07);
            k = lv_clamp(k + (up ? FSG_WB_K_STEP : -FSG_WB_K_STEP),
                         FSG_WB_K_MIN, FSG_WB_K_MAX);
            fsg_wb.kelvin = k;
            fsg_wb.wb_mode = FSG_WB_MODE_KELVIN;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x01 || p == 0x00)
        {
            int m = fsg_wb.wb_mode + ((p == 0x01) ? 1 : -1);
            if (m <= FSG_WB_MODE_KEEP) m = FSG_WB_MODE_COUNT - 1;
            if (m >= FSG_WB_MODE_COUNT) m = FSG_WB_MODE_AWB;
            fsg_wb.wb_mode = m;
            if (m == FSG_WB_MODE_KELVIN &&
                (fsg_wb.kelvin < FSG_WB_K_MIN || fsg_wb.kelvin > FSG_WB_K_MAX))
                fsg_wb.kelvin = 5500;
            fsg_wb.moved = 1;
            fsg_wb.saved_rec = 0;
            fsgui_lv_schedule_wb(120);
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x12) /* PLAY: save WB to active .REC */
        {
            fsg_lv_wb_save_req = 1;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x0A) /* SET: apply WB immediately */
        {
            fsgui_lv_schedule_wb(0);
            return FSGUI_KEY_EATEN;
        }
    }

    if (p >= 0 && p < 0x9F)
    {
        /* 0x0B, 0x23, 0x3D, 0x3F, 0x41, 0x43: a key that was pressed is let go */
        if (p != 0x0B && p != 0x23 && p != 0x3D && p != 0x3F && p != 0x41 && p != 0x43)
        {
            fsg_lv_odd_key = p;
            fsg_lv_dirty = 1;
        }
        return FSGUI_KEY_EATEN;
    }
    return FSGUI_KEY_PASS;
}

/* Once per visit to the bar, so that browsing does not write to the card. */
static void lv_save_state(void)
{
    char b[3 * COUNT(fsg_lv_keys) + 1];
    int n = 0;

    if (RECORDING || (!fsg_lv_changed && !fsg_lv_key_n)) return;
    b[0] = '\0';
    for (int i = 0; i < fsg_lv_key_n; i++)
        n += snprintf(b + n, sizeof(b) - (size_t)n, " %02X", fsg_lv_keys[i]);
    if (fsg_lv_changed) fsgui_cfg_save();
    fsgui_log_line("BAR: %s, keys%s\n", fsg_active_name[0] ? fsg_active_name : "no film", b);
    fsgui_log_line("BAR: Canon jobs L/R/D/U %x %x %x %x, %x %x %x %x | dials M:%x/%x S:%x/%x R:%x/%x Z:%x/%x opemem:%x\n",
                   lv_cross_job[0], lv_cross_job[1], lv_cross_job[2], lv_cross_job[3],
                   lv_cross_job[4], lv_cross_job[5], lv_cross_job[6], lv_cross_job[7],
                   lv_cross_job[8], lv_cross_job[9], lv_cross_job[10], lv_cross_job[11],
                   lv_cross_job[12], lv_cross_job[13], lv_cross_job[14], lv_cross_job[15],
                   lv_opemem_saved);
    fsg_lv_changed = 0;
    fsg_lv_key_n = 0;
}

static void lv_close_bar_cleanup(void)
{
    fsg_lv_bar_active = 0;
    fsg_lv_open = 0;
    fsg_lv_drag_active = 0;
    fsg_lv_drag_px = 0;
    fsg_lv_apply_pending = 0;
    fsg_lv_aspect_req = 0;
    fsg_lv_xpan_lv_req = 0;
    fsg_lv_wb_dirty = 0;

    BMP_LOCK(
        bmp_fill(COLOR_EMPTY, 0, FSG_LV_BAR_Y, 720, FSG_LV_BAR_H);
    );
    ml_refresh_display_needed = 1;
    lv_unload_shelf_art();
    lv_cross_give_back();
    if (fsg_lv_captured_inputs)
    {
        fsg_lv_captured_inputs = 0;
        if (!fsg_run) ml_ui_capture_inputs = 0;
    }
    fsgui_touch_mark_close();
    lv_save_state();
    if (fsg_lv_open_full_req)
    {
        fsg_lv_open_full_req = 0;
        fsgui_open(0);
    }
}

static void fsg_lv_task(void *unused)
{
    int refresh_ticks = 0;
    (void)unused;

    while (fsg_lv_task_run)
    {
        int lv_ok = (lv && !is_movie_mode() && !RECORDING &&
                     !gui_menu_shown() && !fsg_run &&
                     gui_state == GUISTATE_IDLE && (*(volatile int *)0x10340));

        if (!fsg_lv_open && fsg_lv_deferred_open)
        {
            if (lv_ok)
            {
                fsg_lv_deferred_open = 0;
                fsgui_lv_open(fsg_lv_tab);
                continue;
            }
            if ((int)(get_ms_clock() - fsg_lv_deferred_due_ms) >= 0)
            {
                fsg_lv_deferred_open = 0;
            }
        }

        if (fsg_lv_open)
        {
            if (!lv_ok || get_halfshutter_pressed())
            {
                lv_close_bar_cleanup();
                msleep(80);
                continue;
            }

            if (!fsg_lv_bar_active || fsg_lv_need_init)
            {
                fsg_lv_bar_active = 1;
                fsg_lv_need_init = 0;
                fsg_lv_captured_inputs = 1;
                ml_ui_capture_inputs = 1;
                fsg_lv_last_rc = 0;
                fsg_lv_status[0] = '\0';
                refresh_ticks = 0;
                fsg_lv_odd_key = -1;
                fsgui_ensure_films();
                fsg_lv_sel = (fsg_active_idx >= 0) ? fsg_active_idx : fsg_shelf.count;
                fsg_lv_aspect_sel = xpan_api_present() ? lv_clamp(xpan_api_mode(), 0, FSG_LV_ASPECT_N - 1) : 0;
                fsg_lv_aspect_req = 0;
                fsg_lv_xpan_lv_req = 0;
                fsg_lv_spring.x = fsg_lv_sel * 65536;
                fsg_lv_spring.v = 0;
                fsg_wb.moved = 0;
                fsg_wb.saved_rec = 0;
                fsgui_sync_wb_from_camera();
                lv_init_palette();
                lv_load_shelf_art();
                fsg_lv_dirty = 1;
            }

            lv_cross_take();

            int prev_x = fsg_lv_spring.x;
            if (!fsg_lv_drag_active && fsg_lv_drag_px)
            {
                /* the finger is up: go on from where it left the strip */
                fsg_lv_spring.x -= (fsg_lv_drag_px * 65536) / FSG_LV_CARD_PITCH;
                fsg_lv_drag_px = 0;
            }
            if (!fsg_lv_drag_active)
                fsg_lv_spring.x = fsg_ring_near(fsg_lv_spring.x, fsg_lv_sel * 65536, lv_slots());
            if (!fsg_lv_drag_active)
                fs_spring_step(&fsg_lv_spring, fsg_lv_sel * 65536, 30);
            int moving = (fsg_lv_spring.x != prev_x);

            if (fsg_lv_dirty || fsg_lv_drag_active || moving || (++refresh_ticks >= 16))
            {
                refresh_ticks = 0;
                fsg_lv_dirty = 0;
                lv_draw_bar();
            }

            if (fsg_lv_apply_pending && !fsg_lv_drag_active &&
                (int)(get_ms_clock() - fsg_lv_apply_due_ms) >= 0)
            {
                int target = fsg_lv_sel;
                fsg_lv_apply_pending = 0;
                if (!fsg_apply_busy && lv_slots() > 0 && !RECORDING && fsg_lv_open &&
                    !(lv_is_live(target) && fsg_lv_last_rc == 0))
                {
                    int rc;
                    fsg_apply_busy = 1;
                    fsg_lv_status[0] = '\0';
                    if (lv_is_film(target)) rc = fsgui_apply_film(target);
                    else
                    {
                        rc = fsgui_film_off();
                        msleep(60);             /* until ML hears of the new style */
                        fsgui_sync_wb_from_camera();
                    }
                    fsg_apply_busy = 0;
                    fsg_lv_last_rc = rc;
                    if (rc == 0) fsg_lv_changed = 1;
                    else
                    {
                        snprintf(fsg_lv_status, sizeof(fsg_lv_status), "%s", fsgui_apply_error(rc));
                        fsgui_log_line("BAR FAILED: card %d (rc=%d)\n", target, rc);
                    }
                    fsg_lv_dirty = 1;
                }
            }

            if (fsg_lv_wb_reset_req)
            {
                fsg_lv_wb_reset_req = 0;
                fsg_wb.r = 0;
                fsg_wb.b = 0;
                fsg_wb.saved_rec = 0;
                fsgui_apply_wb();
                fsg_lv_dirty = 1;
            }

            if (fsg_lv_wb_dirty && (int)(get_ms_clock() - fsg_lv_wb_due_ms) >= 0)
            {
                fsg_lv_wb_dirty = 0;
                fsgui_apply_wb();
                fsg_lv_changed = 1;
                fsg_lv_dirty = 1;
            }

            if (fsg_lv_wb_save_req)
            {
                fsg_lv_wb_save_req = 0;
                if (fsg_active_idx < 0)
                    NotifyBox(2000, "Choose a film first");
                else if (fsgui_save_wb_rec(fsg_active_idx) != 0)
                    NotifyBox(2000, "Can't save the film's WB");
                fsg_lv_dirty = 1;
            }

            if (fsg_lv_aspect_req && (int)(get_ms_clock() - fsg_lv_aspect_due_ms) >= 0)
            {
                int target = fsg_lv_aspect_req - 1;
                fsg_lv_aspect_req = 0;
                if (target >= 0 && target < FSG_LV_ASPECT_N && !RECORDING)
                {
                    if (xpan_api_present())
                    {
                        int rc = xpan_api_set(target, 1);
                        fsg_lv_last_rc = rc;
                        if (rc == 0)
                            snprintf(fsg_lv_status, sizeof(fsg_lv_status),
                                     "LIVE: %s", xpan_api_name(target));
                        else
                            snprintf(fsg_lv_status, sizeof(fsg_lv_status),
                                     "ERR rc=0x%x", (unsigned)rc);
                    }
                    else
                    {
                        fsg_lv_last_rc = -1;
                        snprintf(fsg_lv_status, sizeof(fsg_lv_status),
                                 "xpan_mmu.mo not loaded");
                    }
                    fsg_lv_dirty = 1;
                }
            }

            if (fsg_lv_xpan_lv_req)
            {
                fsg_lv_xpan_lv_req = 0;
                if (!RECORDING && xpan_api_present())
                {
                    int next = (xpan_api_lv_mode() + 1) % 3;
                    xpan_api_set_lv_mode(next);
                    fsg_lv_dirty = 1;
                }
            }

            msleep(30);
            continue;
        }

        if (fsg_lv_bar_active)
            lv_close_bar_cleanup();

        /* Floating [FILM] pill when idle on Photo LiveView */
        if (lv_ok && fsg_lv_pill)
        {
            char cur_short[9];
            lv_abbrev_pill_name(lv_pill_film(), cur_short, sizeof(cur_short));
            if (!fsg_lv_pill_shown || strcmp(cur_short, fsg_lv_last_pill_name) ||
                (++fsg_lv_pill_tick >= 5))
            {
                fsg_lv_pill_tick = 0;
                lv_draw_pill();
            }
        }
        else if (fsg_lv_pill_shown)
        {
            lv_erase_pill();
        }
        msleep(100);
    }

    if (fsg_lv_bar_active)
        lv_close_bar_cleanup();
    if (fsg_lv_pill_shown)
        lv_erase_pill();
    fsg_lv_task_alive = 0;
}

void fsgui_lv_ensure_task(void)
{
    if (fsg_lv_task_alive) return;
    fsg_lv_task_run = 1;
    fsg_lv_task_alive = 1;
    if (fsg_lv_stack) { free(fsg_lv_stack); fsg_lv_stack = NULL; }
    if (!task_create_own_stack("fsg_lvbar", 0x1e, 0x2000, fsg_lv_task, 0, &fsg_lv_stack))
    {
        fsg_lv_task_run = 0;
        fsg_lv_task_alive = 0;
        fsg_lv_open = 0;
    }
}

void fsgui_lv_stop(void)
{
    fsg_lv_task_run = 0;
    fsg_lv_open = 0;
    for (int i = 0; i < 40 && fsg_lv_task_alive; i++)
        msleep(50);
    if (!fsg_lv_task_alive && fsg_lv_stack)
    {
        free(fsg_lv_stack);
        fsg_lv_stack = NULL;
    }
}
