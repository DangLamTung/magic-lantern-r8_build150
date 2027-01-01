/** Native Multi-Aspect LiveView + JPEG for Canon EOS R8 1.5.0
 *
 * TWO independent things, both opt-in, neither touching an interrupt:
 *
 * 1. STILL PIPELINE (18 ROM words, 2 pages, dynamic multi-page MMU)
 *      Page 0xE1F80000: Resizer/Cropper (3 mirrors: y0, H)
 *                       Engine::StlJpegEncMain1 (L / M1 / S1 / S2 heights)
 *      Page 0xE22D0000: Engine::H2SO Develop -> JPEG handoff (8 records: H)
 *    Verified on hardware: IMG_7315..7318 came out 6000x2512 / 2560 / 2208 and
 *    stock 6000x3368 after OFF, straight from Canon's own encoder.
 *
 * 2. LIVEVIEW WINDOW (18 RAM words in Canon's .data frame-row table)
 *    Canon reaches the frame-row table through the function at 0xE0946C50, which
 *    returns  base + index*48  with base = 0x00022AC4 (RAM .data; the ROM twin at
 *    0xE233735C is only the initialiser). Each row is 12 u32:
 *        (panel w,h)(VRAM w,h)(area w,h)(window w,h)(x,y in area)(x,y in VRAM)
 *    The stock 16:9 rows keep AREA full and shrink WINDOW, so letterboxing any
 *    aspect means rewriting exactly window height (w7) and the two y values
 *    (w9, w11) - the same three words canon-r5-mod rewrites in frame_row.c.
 *    Addresses were dumped from the camera image and are byte-identical across
 *    boots (3 runs, same hash). Six rows cover LCD and both EVF windows:
 *        LCD  900x600  normal row 1  @0x00022AF4   reduced row 6  @0x00022BE4
 *        EVF1 1024x682 normal row 11 @0x00022CD4   reduced row 16 @0x00022DC4
 *        EVF2 900x600  normal row 21 @0x00022EB4   reduced row 26 @0x00022FA4
 *    A second set (rows 4 / 14 / 24) keeps AREA == WINDOW and is offered as an
 *    alternative because it is not yet known which set stills LiveView uses.
 *
 * Every write verifies the stock value first and refuses on any mismatch, so a
 * different firmware simply does nothing instead of corrupting a structure.
 * Nothing here registers a CBR: an earlier CBR_VSYNC overlay crashed the camera
 * in interrupt context (AutoExposure::AEWBState.c:765), so that path is gone.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <patch.h>
#include <stdio.h>
#include <string.h>
#include <propvalues.h>
#include <fio-ml.h>

/* Prerequisites that must be stock before touching the still pipeline.  The
 * ogate module's Open Gate patches change the sensor window (3368 -> 4000) and
 * OutImageSize (3496 -> 4120); applying an XPan crop on top of those yields a
 * wrong, off-centre band - previously it failed silently. */
#define XPAN_SENWIN_ADDR   0xE10349D0u
#define XPAN_SENWIN_STOCK  0x0D2816C8u   /* {5832, 3368} */
#define XPAN_IMGH_ADDR     0xE1F64788u
#define XPAN_IMGH_STOCK    3496u
#define XPAN_OG_PBIDX_ADDR 0xE0B195DCu
#define XPAN_OG_PBIDX_STK  0xD1076F07u   /* patched whenever ogate is active */

struct aspect_preset {
    const char *name;
    uint32_t y0, h_l, h_m1, h_s1, h_s2;   /* still pipeline */
};

/* h_l is a multiple of 16 (JPEG MCU); y0 = 316 + (3368 - h_l) / 2;
 * M1/S1/S2 = round16(stock * h_l / 3368). Asserted by scripts/test_xpan_presets.py. */
static const struct aspect_preset presets[] = {
    { "OFF (16:9 Stock)",  316, 3368, 2240, 1680, 1344 },
    { "65:24 XPan",        896, 2208, 1472, 1104,  880 },
    { "2.39:1 Scope",      744, 2512, 1664, 1248, 1008 },
    { "2.35:1 Cinema",     720, 2560, 1696, 1280, 1024 },
    { "2.00:1 Univisium",  496, 3008, 2000, 1504, 1200 },
    { "1.85:1 Flat",       376, 3248, 2160, 1616, 1296 },
    { "3:1 Pano (6x17)",  1000, 2000, 1328,  992,  800 },
};

static CONFIG_INT("xpan.lv", xpan_lv_mode, 0);   /* 0 off, 1 main rows, 2 alt rows */

static int xpan_mode = 0;      /* applied preset index (0 = stock) */
static int xpan_applied = 0;   /* still pipeline currently patched */
static char xpan_logbuf[2048];

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

/* R8_150.sym exports the ROM routine, not ML's sync_caches() wrapper (linking
 * sync_caches left the module unloadable: "MISSING: sync_caches"). dcache_clean
 * writes the changed lines back to memory, which is what Canon's reads need. */
extern void dcache_clean(uint32_t addr, uint32_t size);

/* covers every liveview row we touch: 0x00022AF4 .. 0x00022FD4 */
#define LV_FLUSH_ADDR 0x00022AC0u
#define LV_FLUSH_SIZE 0x00000560u
static void lv_flush(void) { dcache_clean(LV_FLUSH_ADDR, LV_FLUSH_SIZE); }

static uint32_t rd32(uint32_t a) { return *(volatile uint32_t *)a; }

static int xpan_selftest_active = 0;

static void xpan_log(const char *s)
{
    size_t used, len;
    FILE *f;

    /* Never do synchronous SD card I/O during live menu clicks on the camera:
     * FAT32 FIO_CreateFile/Write/Close stalls for tens of ms while LiveView
     * interrupts (INT-10h/INT-84h) are active. Only write to SD in CI selftest. */
    if (!xpan_selftest_active) return;

    used = strlen(xpan_logbuf);
    len = strlen(s);
    if (used + len + 1 >= sizeof(xpan_logbuf)) { xpan_logbuf[0] = 0; used = 0; }
    memcpy(xpan_logbuf + used, s, len + 1);
    f = FIO_CreateFile("ML/LOGS/XPAN_MMU.LOG");
    if (!f) return;
    FIO_WriteFile(f, xpan_logbuf, (int)(used + len));
    FIO_CloseFile(f);
}

/* Visible feedback: this module used to refuse silently (log only, and the log
 * is only written in CI selftest), so a failed apply looked like "nothing
 * happens". Every refusal is now shown on screen too. */
static void xpan_notify(const char *s)
{
    xpan_log(s);
    xpan_log("\n");
    NotifyBox(4000, "%s", s);
}

/* ------------------------------------------------------------------ still */

#define P32(addr_u, old_u, new_u, desc_s) \
    { .addr = (uint8_t *)(addr_u), .old_value = (old_u), .new_value = (new_u), \
      .size = 4, .keep_rom_memtype = 1, .description = (desc_s) }

static struct patch xpan_patches[] = {
    /* 0..5 - Page 0xE1F80000, Resizer/Cropper, 3 mirrors of (y0, H) */
    P32(0xE1F8E11Cu,  316u,  896u, "resizer1 y0"),
    P32(0xE1F8E124u, 3368u, 2208u, "resizer1 H"),
    P32(0xE1F8E41Cu,  316u,  896u, "resizer2 y0"),
    P32(0xE1F8E424u, 3368u, 2208u, "resizer2 H"),
    P32(0xE1F8E4DCu,  316u,  896u, "resizer3 y0"),
    P32(0xE1F8E4E4u, 3368u, 2208u, "resizer3 H"),
    /* 6..9 - Page 0xE1F80000, StlJpegEncMain1 L / M1 / S1 / S2 */
    P32(0xE1F8F500u, 3368u, 2208u, "StlJpegEnc L H"),
    P32(0xE1F8F640u, 2240u, 1472u, "StlJpegEnc M1 H"),
    P32(0xE1F8F780u, 1680u, 1104u, "StlJpegEnc S1 H"),
    P32(0xE1F8F8C0u, 1344u,  880u, "StlJpegEnc S2 H"),
    /* 10..17 - Page 0xE22D0000, H2SO Develop -> JPEG handoff */
    P32(0xE22DBA74u, 3368u, 2208u, "H2SO[0] H"),
    P32(0xE22DBA84u, 3368u, 2208u, "H2SO[1] H"),
    P32(0xE22DBBD4u, 3368u, 2208u, "H2SO[2] H"),
    P32(0xE22DBBE4u, 3368u, 2208u, "H2SO[3] H"),
    P32(0xE22DBD34u, 3368u, 2208u, "H2SO[4] H"),
    P32(0xE22DBD44u, 3368u, 2208u, "H2SO[5] H"),
    P32(0xE22DBE94u, 3368u, 2208u, "H2SO[6] H"),
    P32(0xE22DBEA4u, 3368u, 2208u, "H2SO[7] H"),
};

#define XPAN_WANT_PATCHES 18

static void xpan_fill_preset(int idx)
{
    const struct aspect_preset *p = &presets[idx];
    xpan_patches[0].new_value = p->y0;  xpan_patches[1].new_value = p->h_l;
    xpan_patches[2].new_value = p->y0;  xpan_patches[3].new_value = p->h_l;
    xpan_patches[4].new_value = p->y0;  xpan_patches[5].new_value = p->h_l;
    xpan_patches[6].new_value = p->h_l;
    xpan_patches[7].new_value = p->h_m1;
    xpan_patches[8].new_value = p->h_s1;
    xpan_patches[9].new_value = p->h_s2;
    for (int i = 10; i <= 17; i++) xpan_patches[i].new_value = p->h_l;
}

/* --------------------------------------------------------------- liveview */

/* word offsets inside a 12-word frame row */
#define LV_W5   0x14u   /* area height    (alt rows only) */
#define LV_W7   0x1Cu   /* window height  */
#define LV_W9   0x24u   /* y inside area  */
#define LV_W11  0x2Cu   /* y inside VRAM  */

/* small flag bits - NOT 1<<offset, that overflowed the uint8_t mask */
#define LV_F5   0x01u
#define LV_F7   0x02u
#define LV_F9   0x04u
#define LV_F11  0x08u

struct lv_row {
    uint32_t addr;                 /* base of the 12-word row */
    uint16_t win_w;                /* window width kept as stock */
    uint16_t area_h;               /* full area height used for centring */
    uint16_t x_pad, y_pad;         /* VRAM offset of this window */
    uint8_t  mask;                 /* LV_BIT(5|7|9|11) - words we overwrite */
    uint32_t stock5, stock7, stock9, stock11;
};

/* main set: area stays full, window shrinks (stock 16:9 does the same) */
static const struct lv_row lv_rows_main[] = {
    { 0x00022AF4u,  900, 600,  0,  0, LV_F7|LV_F9|LV_F11, 600u, 504u, 48u,  48u }, /* LCD 1  */
    { 0x00022BE4u,  848, 600,  0,  0, LV_F7|LV_F9|LV_F11, 600u, 476u, 62u,  62u }, /* LCD 6  */
    { 0x00022CD4u, 1024, 682,  0,  0, LV_F7|LV_F9|LV_F11, 682u, 574u, 54u,  54u }, /* EVF1 11*/
    { 0x00022DC4u,  964, 682,  0,  0, LV_F7|LV_F9|LV_F11, 682u, 542u, 70u,  70u }, /* EVF1 16*/
    { 0x00022EB4u,  900, 600, 62, 84, LV_F7|LV_F9|LV_F11, 600u, 504u, 48u, 132u }, /* EVF2 21*/
    { 0x00022FA4u,  848, 600, 62, 84, LV_F7|LV_F9|LV_F11, 600u, 476u, 62u, 146u }, /* EVF2 26*/
};

/* alt set: stock keeps AREA == WINDOW, so the area height must change too */
static const struct lv_row lv_rows_alt[] = {
    { 0x00022B84u,  900, 600,  0,  0, LV_F5|LV_F7|LV_F11, 506u, 506u,  0u,  47u }, /* LCD 4   */
    { 0x00022D64u, 1024, 682,  0,  0, LV_F5|LV_F7|LV_F11, 576u, 576u,  0u,  53u }, /* EVF1 14 */
    { 0x00022F44u,  900, 600, 62, 84, LV_F5|LV_F7|LV_F11, 506u, 506u,  0u, 131u }, /* EVF2 24 */
};

#define LV_MAIN_ROWS ((int)(sizeof(lv_rows_main) / sizeof(lv_rows_main[0])))
#define LV_ALT_ROWS  ((int)(sizeof(lv_rows_alt) / sizeof(lv_rows_alt[0])))
#define LV_RESTORE_MAX 32

static uint32_t lv_backup_addr[LV_RESTORE_MAX];
static uint32_t lv_backup_val[LV_RESTORE_MAX];
static int lv_backup_n;

static uint32_t lv_even_up(uint32_t v) { return (v + 1u) & ~1u; }

static void xpan_lv_restore(void)
{
    int i;
    if (!lv_backup_n) return;
    for (i = 0; i < lv_backup_n; i++)
        *(volatile uint32_t *)lv_backup_addr[i] = lv_backup_val[i];
    lv_backup_n = 0;
    lv_flush();
}

/* Write one row. Returns 1 on success, 0 if a stock value did not match.
 * Every stock row in lv_rows_main has EVEN y_area and EVEN y_vram (YUV 4:2:0
 * chroma alignment: (area_h - win_h) % 4 == 0). Rounding y_area to an even
 * integer guarantees both y_area and y_vram stay even for all 6 presets. */
static int lv_write_row(const struct lv_row *r, uint32_t h_l, char *err, int err_len)
{
    uint32_t raw_h = ((uint32_t)r->win_w * h_l + 3000u) / 6000u;
    int32_t  y_area;
    uint32_t win_h, y_vram;
    static const struct { uint32_t off, bit; } words[4] = {
        { LV_W5,  LV_F5  }, { LV_W7,  LV_F7 },
        { LV_W9,  LV_F9  }, { LV_W11, LV_F11 },
    };
    int i;

    if (r->mask & LV_F9)
    {
        /* Main rows: keep y_area (and y_vram) even, matching Canon's stock table. */
        y_area = (((int32_t)r->area_h - (int32_t)raw_h + 2) / 4) * 2;
        win_h  = (uint32_t)((int32_t)r->area_h - 2 * y_area);
    }
    else
    {
        /* Alt rows: stock y_vram can be odd (47 / 53 / 131), keep win_h even. */
        win_h  = lv_even_up(raw_h);
        y_area = ((int32_t)r->area_h - (int32_t)win_h) / 2;
    }
    y_vram = (uint32_t)r->y_pad + (uint32_t)y_area;

    if (y_area < 0) { snprintf(err, err_len, "row 0x%08X: window %d taller than area %d",
                               r->addr, (int)win_h, (int)r->area_h); return 0; }

    for (i = 0; i < 4; i++)
    {
        uint32_t addr, stock;

        if (!(r->mask & words[i].bit)) continue;
        addr  = r->addr + words[i].off;
        stock = (words[i].off == LV_W5)  ? r->stock5  :
                (words[i].off == LV_W7)  ? r->stock7 :
                (words[i].off == LV_W9)  ? r->stock9 : r->stock11;

        if (rd32(addr) != stock)
        {
            snprintf(err, err_len, "row 0x%08X w%d: is %d, expected %d - refused",
                     r->addr, (int)(words[i].off / 4u), (int)rd32(addr), (int)stock);
            return 0;
        }
    }
    /* All words verified against stock; now apply atomically under cli()/sei(). */
    uint32_t fl = cli();
    for (i = 0; i < 4; i++)
    {
        if (!(r->mask & words[i].bit)) continue;
        uint32_t addr  = r->addr + words[i].off;
        uint32_t stock = (words[i].off == LV_W5)  ? r->stock5  :
                         (words[i].off == LV_W7)  ? r->stock7  :
                         (words[i].off == LV_W9)  ? r->stock9  : r->stock11;
        uint32_t val   = (words[i].off == LV_W5)  ? win_h :
                         (words[i].off == LV_W7)  ? win_h :
                         (words[i].off == LV_W9)  ? (uint32_t)y_area : y_vram;
        if (lv_backup_n < LV_RESTORE_MAX)
        {
            lv_backup_addr[lv_backup_n] = addr;
            lv_backup_val[lv_backup_n]  = stock;
            lv_backup_n++;
        }
        *(volatile uint32_t *)addr = val;
    }
    sei(fl);
    return 1;
}

/* Writes one row set (1 = main rows, 2 = alt rows). Returns 1 on success and
 * leaves a human-readable reason in err on refusal. */
static int xpan_lv_write_set(int set, char *err, int err_len)
{
    int i;

    if (set == 1)
    {
        for (i = 0; i < LV_MAIN_ROWS; i++)
            if (!lv_write_row(&lv_rows_main[i], presets[xpan_mode].h_l, err, err_len))
                return 0;
    }
    else
    {
        for (i = 0; i < LV_ALT_ROWS; i++)
            if (!lv_write_row(&lv_rows_alt[i], presets[xpan_mode].h_l, err, err_len))
                return 0;
    }
    return 1;
}

static void xpan_lv_apply(void)
{
    char b[220], err[160];
    int other;

    xpan_lv_restore();
    if (xpan_lv_mode <= 0 || !xpan_applied || xpan_mode <= 0) return;

    err[0] = 0;
    if (xpan_lv_write_set(xpan_lv_mode, err, sizeof(err)))
    {
        lv_flush();
        snprintf(b, sizeof(b), "lv: set %d wrote %s\n", xpan_lv_mode, presets[xpan_mode].name);
        xpan_log(b);
        return;
    }

    /* It is still not known which frame-row set stills LiveView actually uses on
     * R8 1.5.0, and picking the wrong one used to fail silently (log only). Try
     * the other set before giving up, then say what happened on screen. */
    other = (xpan_lv_mode == 1) ? 2 : 1;
    xpan_lv_restore();
    if (xpan_lv_write_set(other, err, sizeof(err)))
    {
        lv_flush();
        snprintf(b, sizeof(b), "lv: set %d not stock, auto set %d ok\n", xpan_lv_mode, other);
        xpan_log(b);
        NotifyBox(2500, "LV: auto row set %d", other);
        return;
    }

    xpan_lv_restore();          /* put back everything already written */
    snprintf(b, sizeof(b), "LV: no usable row set (%s)", err);
    xpan_notify(b);
}

/* ------------------------------------------------------------ still on/off */

static void xpan_restore(void)
{
    char b[160];
    int i;

    xpan_lv_restore();
    if (!xpan_applied) return;
    for (i = 0; i < (int)(sizeof(xpan_patches) / sizeof(xpan_patches[0])); i++)
        unpatch_memory((uintptr_t)xpan_patches[i].addr);
    xpan_applied = 0;
    xpan_mode = 0;
    snprintf(b, sizeof(b), "restore: y0=%d encH=%d h2=%d\n",
             (int)rd32(0xE1F8E11Cu), (int)rd32(0xE1F8F500u), (int)rd32(0xE22DBA74u));
    xpan_log(b);
}

/* Stock-value gate: refuse (loudly) if another module changed the still
 * prerequisites instead of producing a wrong, off-centre band. */
static int xpan_prereq_ok(void)
{
    uint32_t sw = rd32(XPAN_SENWIN_ADDR);
    uint32_t ih = rd32(XPAN_IMGH_ADDR);
    uint32_t pb = rd32(XPAN_OG_PBIDX_ADDR);

    if (sw != XPAN_SENWIN_STOCK || ih != XPAN_IMGH_STOCK || pb != XPAN_OG_PBIDX_STK)
    {
        xpan_notify("Aspect: turn Open Gate OFF first");
        return 0;
    }
    return 1;
}

static int xpan_apply_mode(int idx)
{
    char b[200];
    int rc_res, rc, page1 = 0;

    if (idx < 0 || idx >= (int)(sizeof(presets) / sizeof(presets[0]))) idx = 0;
    /* Never touch ROM pages under an active recording (check before restoring). */
    if (RECORDING)
    {
        xpan_notify("Aspect: stop recording first");
        return -1;
    }
    if (xpan_applied) xpan_restore();
    if (idx == 0) return E_PATCH_OK;
    if (!xpan_prereq_ok()) return -1;

    xpan_fill_preset(idx);
    rc_res = mmu_reserve_pages_for_patches(xpan_patches, XPAN_WANT_PATCHES);
    if (rc_res != 0)
    {
        snprintf(b, sizeof(b), "Aspect: MMU reserve failed (%d)", rc_res);
        xpan_notify(b);
        return rc_res;
    }
    /* Apply Page 1 (0..9) and Page 2 (10..17) in two separate batches so the
     * initial 64 KB ROM->RAM remaps never stack inside a single cli() block. */
    rc = apply_patches(xpan_patches, 10);
    if (rc == E_PATCH_OK)
    {
        page1 = 1;
        rc = apply_patches(&xpan_patches[10], 8);
    }
    if (rc == E_PATCH_OK)
    {
        xpan_applied = 1;
        xpan_mode = idx;
        NotifyBox(2500, "Aspect: %s", presets[idx].name);
        xpan_lv_apply();
    }
    else
    {
        /* Roll back Page 1 if Page 2 failed. */
        int i;
        for (i = 0; page1 && i < 10; i++)
            unpatch_memory((uintptr_t)xpan_patches[i].addr);
        snprintf(b, sizeof(b), "Aspect: patch failed (0x%x)", (unsigned)rc);
        xpan_notify(b);
    }
    snprintf(b, sizeof(b), "apply[%d:%s] rc_res=%d rc=0x%x -> y0=%d encH=%d h2=%d\n",
             idx, presets[idx].name, rc_res, (unsigned)rc,
             (int)rd32(0xE1F8E11Cu), (int)rd32(0xE1F8F500u), (int)rd32(0xE22DBA74u));
    xpan_log(b);
    return rc;
}

/* ------------------------------------------------------------------- menu */

static void xpan_select(void *priv, int delta)
{
    int n = (int)(sizeof(presets) / sizeof(presets[0]));
    int next = (xpan_mode + delta) % n;

    (void)priv;
    if (next < 0) next += n;
    xpan_apply_mode(next);      /* sets xpan_mode itself, including 0 for OFF */
}

static MENU_UPDATE_FUNC(xpan_update)
{
    /* No file I/O here: this runs on every menu redraw. */
    MENU_SET_VALUE("%s", presets[xpan_mode].name);
    MENU_SET_HELP("Still JPEG 6000 x h + native LiveView window. Set Canon to 16:9.");
}

static void xpan_lv_select(void *priv, int delta)
{
    (void)priv;
    if (RECORDING)      /* this rewrites Canon's live frame-row table */
    {
        xpan_notify("LiveView rows: stop recording first");
        return;
    }
    menu_numeric_toggle(&xpan_lv_mode, delta, 0, 2);
    xpan_lv_apply();
    if (xpan_lv_mode == 0 || lv_backup_n > 0)
    {
        NotifyBox(2000, "LiveView: %s",
                  xpan_lv_mode == 2 ? "Alt rows (4/14/24)" :
                  xpan_lv_mode == 1 ? "Main rows (1/6/11/16/21/26)" : "off");
    }
}


/* ---- Canon cropping slot picker -------------------------------------------
 * Ratios the MMU window cannot produce (4:3, 1:1) come from Canon's own
 * "Cropping/aspect ratio" setting. The PropMgr id is not proven on R8 1.5.0, so
 * the choice is recorded in ML/SETTINGS/aspect.cfg and the user sets the Canon
 * menu to the matching slot - same contract fsgui used on its own screen. */
static void xpan_crop_write(int sel)
{
    static const char *labels[] = { "3:2  Full Frame", "XPan 2.71:1", "16:9 Cinema",
                                    "4:3  Medium", "1:1  Square" };
    FILE *f;
    if (RECORDING)
    {
        NotifyBox(2000, "Stills crop: stop recording first");
        return;
    }
    if (sel < 0 || sel >= (int)(sizeof labels / sizeof labels[0])) return;
    f = FIO_CreateFile("ML/SETTINGS/aspect.cfg");
    if (f)
    {
        FIO_WriteFile(f, (void *)labels[sel], (uint32_t)strlen(labels[sel]));
        FIO_CloseFile(f);
    }
    NotifyBox(2500, "Stills crop: %s\n(use Canon menu for this ratio)", labels[sel]);
}
static void xpan_crop_32(void *p, int s)  { (void)p; (void)s; xpan_crop_write(0); }
static void xpan_crop_xpan(void *p, int s){ (void)p; (void)s; xpan_crop_write(1); }
static void xpan_crop_169(void *p, int s) { (void)p; (void)s; xpan_crop_write(2); }
static void xpan_crop_43(void *p, int s)  { (void)p; (void)s; xpan_crop_write(3); }
static void xpan_crop_11(void *p, int s)  { (void)p; (void)s; xpan_crop_write(4); }

static struct menu_entry xpan_crop_menu[] = {
    { .name = "3:2  Full Frame",  .select = xpan_crop_32,   .help = "Canon 16:9 slot = OFF" },
    { .name = "XPan 2.71:1",      .select = xpan_crop_xpan, .help = "Needs the ROM ratio patch; recorded only" },
    { .name = "16:9 Cinema",      .select = xpan_crop_169,  .help = "Canon 16:9 slot, stock ratio" },
    { .name = "4:3  Medium",      .select = xpan_crop_43,   .help = "Canon 4:3 slot" },
    { .name = "1:1  Square",      .select = xpan_crop_11,   .help = "Canon 1:1 slot" },
    MENU_EOL,
};

static struct menu_entry xpan_sub_menu[] = {
    {
        .name   = "Native Aspect (MMU)",
        .select = xpan_select,
        .update = xpan_update,
        .help   = "Pick the shooting ratio: 3:1 / 2.39 / 2.35 / 2.00 / 1.85 / "
                  "65:24 XPan. Only ratios wider than 16:9 fit the stock window; "
                  "taller ones (4:3, 1:1) need Open Gate.",
    },
    {
        .name    = "LiveView Native",
        .priv    = &xpan_lv_mode,
        .min     = 0, .max = 2,
        .choices = (const char *[]) { "OFF", "Main rows", "Alt rows" },
        .select  = xpan_lv_select,
        .help    = "Native letterbox in Canon's frame-row table (no overlay, no ISR).",
    },
    {
        .name    = "Canon cropping slot",
        .select  = menu_open_submenu,
        .children = xpan_crop_menu,
        .help    = "Ratios the MMU window cannot make (4:3, 1:1): record the choice, then set "
                   "Canon's Cropping/aspect ratio menu to that slot.",
    },
    MENU_EOL,
};

static struct menu_entry xpan_menu[] = {
    {
        .name = "Aspect Ratio",
        .select = menu_open_submenu,
        .help = "Native aspect (MMU) + LiveView letterbox: 3:1 / 2.39 / 2.35 / "
                "2.00 / 1.85 / 65:24 / 16:9.",
        .children = xpan_sub_menu,
    },
};

/* ------------------------------------------------------------------ module */

/* Optional QEMU CI hook: only runs if ML/SETTINGS/XPAN_TEST.RUN exists.
 * Normal cards never have this file, so zero writes happen at boot. */
static void xpan_selftest(void)
{
    char b[180];
    uint32_t present = 0;

    if (FIO_GetFileSize("ML/SETTINGS/XPAN_TEST.RUN", &present) != 0) return;

    xpan_selftest_active = 1;
    xpan_apply_mode(1);
    snprintf(b, sizeof(b), "test[1]: row1 win=%d,%d y=%d,%d\n",
             (int)rd32(lv_rows_main[0].addr + 24u),
             (int)rd32(lv_rows_main[0].addr + LV_W7),
             (int)rd32(lv_rows_main[0].addr + LV_W9),
             (int)rd32(lv_rows_main[0].addr + LV_W11));
    xpan_log(b);
    xpan_restore();
    snprintf(b, sizeof(b), "test: restored row1=%d,%d,%d\n",
             (int)rd32(lv_rows_main[0].addr + LV_W7),
             (int)rd32(lv_rows_main[0].addr + LV_W9),
             (int)rd32(lv_rows_main[0].addr + LV_W11));
    xpan_log(b);
    xpan_selftest_active = 0;
}

/* ------------------------------------------------------- cross-module API */
/* Called weakly from fsgui.mo (LiveView Film Bar & Film Shelf Aspect UI).
 * Never register a CBR in xpan_mmu (lint Rule R5). */

int xpan_api_present(void)
{
    return 1;
}

int xpan_api_count(void)
{
    return (int)(sizeof(presets) / sizeof(presets[0]));
}

int xpan_api_mode(void)
{
    return xpan_mode;
}

const char *xpan_api_name(int idx)
{
    if (idx < 0 || idx >= xpan_api_count()) return "";
    return presets[idx].name;
}

int xpan_api_lv_mode(void)
{
    return xpan_lv_mode;
}

int xpan_api_set(int idx, int auto_lv)
{
    if (idx < 0 || idx >= xpan_api_count()) idx = 0;
    if (auto_lv && idx > 0 && xpan_lv_mode == 0)
        xpan_lv_mode = 1;
    return xpan_apply_mode(idx);
}

int xpan_api_set_lv_mode(int m)
{
    if (RECORDING)
    {
        xpan_notify("LiveView rows: stop recording first");
        return -1;
    }
    if (m < 0) m = 0;
    if (m > 2) m = 2;
    xpan_lv_mode = m;
    xpan_lv_apply();
    return 0;
}

static unsigned int xpan_init(void)
{
    if ((int)(sizeof(xpan_patches) / sizeof(xpan_patches[0])) != XPAN_WANT_PATCHES ||
        (int)(sizeof(presets) / sizeof(presets[0])) < 2)
    {
        NotifyBox(6000, "Native Aspect: patch map mismatch");
        return 0;
    }

    /* ZERO FIO in MODULE_INIT by default. */
#ifdef XPAN_QEMU_TEST
    xpan_selftest();
#endif
    /* xpan_mmu patches the LiveView window and the JPEG path, i.e. it is a STILLS
     * feature: it belongs in the Film menu next to Film Sim. Video aspect is a
     * different mechanism and is not this module. */
    menu_add("Film", xpan_menu, (int)(sizeof(xpan_menu) / sizeof(xpan_menu[0])));
    return 0;
}

static unsigned int xpan_deinit(void)
{
    if (!RECORDING)
        xpan_restore();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(xpan_init)
    MODULE_DEINIT(xpan_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(xpan_lv_mode)
MODULE_CONFIGS_END()
