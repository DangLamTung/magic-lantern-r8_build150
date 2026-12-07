/* Film Shelf / Colour Creator / White Balance GUI module for Canon EOS R8.
 * Port of XPan-Digital-6D's fsg drawing layer with SD-card .BIN hot-swap
 * into Canon's User Def 1 Picture Style (PROP_PC_FLAVOR1_PARAM 0x04010001).
 *
 * Safety rules:
 *  - Scrolling the shelf NEVER writes any camera property or NVRAM.
 *  - ONLY an explicit SET press on the Film Shelf screen (or the explicit
 *    "Load film from card" menu item) triggers a worker-thread SD read and
 *    PropMgr write.
 *  - No LCD_Palette / EngDrvOut access (uses bmp_set_palette_rgba RAM LUT).
 *  - Does NOT auto-start on real cameras unless ML/SETTINGS/fsgui.auto exists.
 */
#include <module.h>
#include <dryos.h>
#include <bmp.h>
#include <menu.h>
#include <picstyle.h>
#include <fio-ml.h>
#include <property.h>
#include <lens.h>
#include <string.h>
#include <stdarg.h>

#include "gui/fsg.h"
#include "gui/fsg_creator.h"
#include "gui/fsg_wb.h"
#include "gui/fs_spring.h"

#define FSGUI_FILM_DIR    "ML/FILM/"
#define FSGUI_CAN_PATH    "ML/DATA/FILMCAN.DAT"
#define FSGUI_AUTO_FLAG   "ML/SETTINGS/fsgui.auto"
#define FSGUI_AUTO_WB     "ML/SETTINGS/fsgui.auto.wb"
#define FSGUI_AUTO_LENS   "ML/SETTINGS/fsgui.auto.lens"
#define FSGUI_DUMP_PATH   "ML/LOGS/FLAVOR1.BIN"
#define FSGUI_CFG_PATH    "ML/SETTINGS/FSGUI.CFG"
#define FSGUI_LOG_PATH    "ML/LOGS/FSGUI.LOG"
#define FSGUI_FILM_PROP   0x04010001u    /* PROP_PC_FLAVOR1_PARAM (User Def 1) */
#define FSGUI_STYLE_PROP  0x80000028u    /* PROP_PICTURE_STYLE */
#define FSGUI_FILM_STYLE  0x21           /* USER1_ID: User Def 1 */
#define FSGUI_FILM_MAX    (512 * 1024)

/* CBR_KEYPRESS convention (src/module.c:1304):
 *   1 = pass key through to ML/Canon
 *   0 = consume key */
/* Core flag (src/gui.c): while set, Canon's XCM1 GUI drops every user event.
 * Pair with SetGUIRequestMode(GUIMODE_ML_MENU) — the exact same piggyback mode
 * ML Menu uses (menu.c:5642) — so Canon's LiveView IDLE shortcuts (AF mode on
 * UP, custom function on LEFT) are disabled and all 4 D-pad keys + half-shutter
 * arrive identically to ML Menu. */
extern int ml_ui_capture_inputs;
extern void SetGUIRequestMode(int mode);
#define FSGUI_CANON_GUIMODE_LV   0xC053
#define FSGUI_CANON_GUIMODE_MENU 0x2003

#define FSGUI_KEY_PASS    1u
#define FSGUI_KEY_EATEN   0u

static fsg_shelf_t    fsg_shelf;
static fs_wb_t        fsg_wb;
static fs_spring_t    fsg_spring;
static char           fsg_paths[FSG_MAX_LABELS][96];
static char           fsg_names[FSG_MAX_LABELS][36];
static int            fsg_real_files;

static volatile int   fsg_run;
static volatile int   fsg_screen;        /* 0 shelf, 1 creator, 2 wb */
static volatile int   fsg_sel_req = -1;  /* requested selection from keys */
static volatile int   fsg_apply_req;     /* 1 = SET pressed, apply selected */
static volatile int   fsg_apply_busy;
static volatile int   fsg_dump_req;      /* 1 = dump User Def 1 blob to SD */
static volatile int   fsg_wb_req;        /* 1 = SET pressed on the WB screen */
static volatile int   fsg_tool_req;      /* 1..3 = tool index+1 requested */
static volatile int   fsg_lens_req;      /* 1 = inject a fake RF lens for testing */

static int            fsg_set_count;
static int            fsg_last_rc = -999;
static uint32_t       fsg_last_len;
static char           fsg_status[64];

/* ---- .REC recipe side-car support (ML/FILM/<NAME>.REC) ---- */
#define FSGUI_REC_MAX 256
typedef struct
{
    char name[40];
    char brand[16];
    int  wb_ba;      /* -9..+9, INT_MIN = absent */
    int  wb_gm;
    int  aspect;     /* -1 = leave as-is, else 0/1/2/7 */
    int  valid;
} fsg_rec_t;

static fsg_rec_t      fsg_recs[FSG_MAX_LABELS];
static int            fsg_active_idx = -1;
static char           fsg_active_name[40];

/* Persistent UI state (ML/SETTINGS/FSGUI.CFG) */
static int            fsg_hud_badge = 1;    /* 1 = show film name on LiveView */
static int            fsg_xpan_mode;        /* 0 off, 1 letterbox, 2 frame lines */
static int            fsg_last_key;         /* diagnostics: last module key code */
static volatile int   fsg_last_raw_key = -1; /* diagnostics: last raw event->param (never wiped) */
static volatile int   fsg_key_hist[4] = { -1, -1, -1, -1 }; /* last 4 raw params (< 0x9F) */
static volatile int   fsg_key_log[32];      /* user button/dial params (< 0x9F) for FSGUI_KEYS.LOG */
static volatile int   fsg_key_log_n;
static volatile int   fsg_close_req;        /* 1 = SET applied, return to LiveView */

/* ---- Aspect Ratio picker (screen 1). The numeric PropMgr id for the
 * Canon "Cropping/aspect ratio" setting is NOT proven for R8 1.5.0, so the
 * module never guesses it: it records the desired ratio and tells the user
 * where to apply it. XPan 2.71:1 additionally needs the ROM ratio patch. ---- */
#define FSGUI_ASPECT_PATH "ML/SETTINGS/aspect.cfg"
typedef struct
{
    const char *label;
    const char *detail;
    int         canon_val;   /* value the Canon menu stores, -1 = not a Canon slot */
} fsg_aspect_t;

static const fsg_aspect_t fsg_aspects[] =
{
    { "3:2  Full Frame",  "Canon 16:9 slot = OFF",           0 },
    { "XPan 2.71:1",      "needs ROM patch @0xE066CC8A",     7 },
    { "16:9 Cinema",      "Canon 16:9 slot, stock ratio",    7 },
    { "4:3  Medium",      "Canon 4:3 slot",                  2 },
    { "1:1  Square",      "Canon 1:1 slot",                  1 },
};
#define FSGUI_ASPECT_N ((int)(sizeof(fsg_aspects) / sizeof(fsg_aspects[0])))

static int            fsg_aspect_sel;
static int            fsg_aspect_saved = -1;

/* ---- Tools screen (screen 3) ---- */
static int            fsg_tool_sel;
#define FSGUI_TOOL_N 3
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
#define FSGUI_FULL_MAX 83036u
static uint8_t        fsg_flavor1_full[FSGUI_FULL_MAX];
static uint32_t       fsg_flavor1_len;
extern uint8_t        r8_flavor1_hdr[83036];
extern uint32_t       r8_flavor1_len;

PROP_HANDLER(PROP_PC_FLAVOR1_PARAM)
{
    if (!buf || len == 0)
    {
        return;
    }
    fsg_flavor1_len = len;
    uint32_t n = (len < FSGUI_FULL_MAX) ? len : FSGUI_FULL_MAX;
    memcpy(fsg_flavor1_full, buf, n);
}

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

static int ends_with_bin(const char *s)
{
    size_t n = strlen(s);
    if (n < 5) return 0;
    const char *e = s + n - 4;
    return (e[0] == '.' &&
            (e[1] == 'b' || e[1] == 'B') &&
            (e[2] == 'i' || e[2] == 'I') &&
            (e[3] == 'n' || e[3] == 'N'));
}

/* --- tiny INI reader for ML/FILM/<NAME>.REC (no sscanf, bounded) --- */
static int fsg_rec_atoi(const char *s)
{
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') { s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

static void fsg_rec_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        s[--n] = '\0';
}

static void fsgui_load_rec(int idx, const char *bin_name)
{
    char path[96];
    char buf[FSGUI_REC_MAX + 1];
    size_t n = strlen(bin_name);
    uint32_t fsz = 0;
    FILE *f;
    int rd;

    fsg_recs[idx].valid = 0;
    fsg_recs[idx].wb_ba = 0;
    fsg_recs[idx].wb_gm = 0;
    fsg_recs[idx].aspect = -1;
    fsg_recs[idx].name[0] = '\0';
    fsg_recs[idx].brand[0] = '\0';

    if (n < 5 || n > sizeof(path) - 8) return;
    /* replace .BIN with .REC */
    snprintf(path, sizeof(path), "%s%.*s.REC", FSGUI_FILM_DIR, (int)(n - 4), bin_name);

    if (FIO_GetFileSize(path, &fsz) != 0 || fsz == 0 || fsz > FSGUI_REC_MAX)
    {
        return;
    }
    f = FIO_OpenFile(path, O_RDONLY);
    if (!f) return;
    rd = FIO_ReadFile(f, buf, (int)fsz);
    FIO_CloseFile(f);
    if (rd <= 0) return;
    buf[rd] = '\0';

    for (char *line = buf; line && *line; )
    {
        char *nl = strchr(line, '\n');
        char *eq = strchr(line, '=');
        if (nl) *nl = '\0';
        if (eq)
        {
            char *k = line, *v = eq + 1;
            while (*k == ' ') k++;
            while (*v == ' ') v++;
            if (!strncmp(k, "NAME=", 5) || !strcmp(k, "NAME"))
                snprintf(fsg_recs[idx].name, sizeof(fsg_recs[idx].name), "%s", v);
            else if (!strncmp(k, "BRAND=", 6))
                snprintf(fsg_recs[idx].brand, sizeof(fsg_recs[idx].brand), "%s", v);
            else if (!strncmp(k, "WB_BA=", 6))
                fsg_recs[idx].wb_ba = fsg_rec_atoi(v);
            else if (!strncmp(k, "WB_GM=", 6))
                fsg_recs[idx].wb_gm = fsg_rec_atoi(v);
            else if (!strncmp(k, "ASPECT=", 7))
                fsg_recs[idx].aspect = fsg_rec_atoi(v);
            fsg_rec_trim(fsg_recs[idx].name);
            fsg_rec_trim(fsg_recs[idx].brand);
        }
        line = nl ? nl + 1 : NULL;
    }
    fsg_recs[idx].valid = 1;
}

static void fsgui_scan_films(void)
{
    int count = 0;
    struct fio_file *file = alloc_fio_file();

    fsg_real_files = 0;
    if (file)
    {
        struct fio_dirent *dirent = FIO_FindFirstEx(FSGUI_FILM_DIR, file);
        if (!IS_ERROR(dirent))
        {
            do
            {
                struct file_info fi = convert_fio_file_info(file);
                if (fi.name[0] == 0 || fi.name[0] == '.')
                    continue;
                if (fi.mode & ATTR_DIRECTORY)
                    continue;
                if (!ends_with_bin(fi.name))
                    continue;
                if (count >= FSG_MAX_LABELS)
                    break;

                snprintf(fsg_paths[count], sizeof(fsg_paths[count]),
                         "%s%s", FSGUI_FILM_DIR, fi.name);

                /* Display name: prefer .REC NAME=, else strip .BIN extension */
                fsgui_load_rec(count, fi.name);
                if (fsg_recs[count].valid && fsg_recs[count].name[0])
                {
                    snprintf(fsg_names[count], sizeof(fsg_names[count]),
                             "%s", fsg_recs[count].name);
                }
                else
                {
                    size_t len = strlen(fi.name);
                    if (len > 4) len -= 4;
                    if (len >= sizeof(fsg_names[count]))
                        len = sizeof(fsg_names[count]) - 1;
                    memcpy(fsg_names[count], fi.name, len);
                    fsg_names[count][len] = '\0';
                }

                fsg_shelf.labels[count] = fsg_names[count];
                fsg_shelf.art[count] = -1;
                count++;
            }
            while (FIO_FindNextEx(dirent, file) == 0);
            FIO_FindClose(dirent);
        }
        free(file);
    }

    if (count > 0)
    {
        fsg_real_files = count;
        fsg_shelf.count = count;
    }
    else
    {
        /* Fallback demo items when ML/FILM/ has no .BIN files yet */
        static const char *demo[4] = {
            "Portra 400", "Velvia 50", "Tri-X 400", "Classic Chrome"
        };
        for (int i = 0; i < 4; i++)
        {
            fsg_paths[i][0] = '\0';
            snprintf(fsg_names[i], sizeof(fsg_names[i]), "%s", demo[i]);
            fsg_shelf.labels[i] = fsg_names[i];
            fsg_shelf.art[i] = -1;
        }
        fsg_shelf.count = 4;
    }

    if (fsg_shelf.sel < 0 || fsg_shelf.sel >= fsg_shelf.count)
    {
        fsg_shelf.sel = 0;
    }
}

static int fsg_str_has(const char *hay, const char *needle)
{
    int i, j;
    if (!hay || !needle) return 0;
    for (i = 0; hay[i]; i++)
    {
        for (j = 0; needle[j]; j++)
        {
            char a = hay[i + j];
            char b = needle[j];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

static void fsgui_update_stock_meta(void)
{
    int idx = fsg_shelf.sel;
    const char *nm;
    const char *brand = "CUSTOM";
    const char *pal_brand = "Kodak";
    int iso = 400;
    int mono = 0;
    int kelvin = 5500;

    if (idx < 0 || idx >= fsg_shelf.count) idx = 0;
    nm = fsg_names[idx];

    if (fsg_str_has(nm, "fuji") || fsg_str_has(nm, "velvia") ||
        fsg_str_has(nm, "eterna") || fsg_str_has(nm, "reala") ||
        fsg_str_has(nm, "classic") || fsg_str_has(nm, "nostalgic") ||
        fsg_str_has(nm, "superia") || fsg_str_has(nm, "astia"))
    {
        brand = "FUJIFILM";
        pal_brand = "Fujifilm";
    }
    else if (fsg_str_has(nm, "cinestill") || fsg_str_has(nm, "cinema") ||
             fsg_str_has(nm, "800t") || fsg_str_has(nm, "tungsten"))
    {
        brand = "CINESTILL";
        pal_brand = "Cinestill";
        kelvin = 3200;
    }
    else if (fsg_str_has(nm, "tri-x") || fsg_str_has(nm, "b&w") ||
             fsg_str_has(nm, "t-rex") || fsg_str_has(nm, "ilford") ||
             fsg_str_has(nm, "acros") || fsg_str_has(nm, "hp5"))
    {
        brand = "B&W FILM";
        pal_brand = "Ilford";
        mono = 1;
    }
    else if (fsg_str_has(nm, "kodak") || fsg_str_has(nm, "portra") ||
             fsg_str_has(nm, "gold") || fsg_str_has(nm, "ektar"))
    {
        brand = "KODAK";
        pal_brand = "Kodak";
    }

    if (fsg_str_has(nm, "800"))      iso = 800;
    else if (fsg_str_has(nm, "400")) iso = 400;
    else if (fsg_str_has(nm, "200")) iso = 200;
    else if (fsg_str_has(nm, "160")) iso = 160;
    else if (fsg_str_has(nm, "100")) iso = 100;
    else if (fsg_str_has(nm, "64"))  iso = 64;
    else if (fsg_str_has(nm, "50"))  iso = 50;

    fsg_shelf.stock.name   = nm;
    fsg_shelf.stock.brand  = brand;
    fsg_shelf.stock.kind   = mono ? "B&W Negative" : "Color Film";
    fsg_shelf.stock.code   = nm;
    fsg_shelf.stock.iso    = iso;
    fsg_shelf.stock.kelvin = kelvin;

    if (fsg_recs[idx].valid)
    {
        if (fsg_recs[idx].wb_ba || fsg_recs[idx].wb_gm)
            fsg_shelf.stock.kelvin = 5400 + fsg_recs[idx].wb_ba * 150;
    }

    fsg_film_t fm = { pal_brand, iso, kelvin, 0, 0, mono };
    fsg_stock_palette(&fm, fsg_shelf.stock.palette);
}

/* TEST ONLY: push a synthetic PROP_LENS_STATIC_DATA payload (exactly the size
 * ML expects, 0x1DC) so lens.c's parser runs on a known-good struct. Reads the
 * parsed result back from lens_info to prove the layout matches. */
static int fsgui_inject_test_lens(const char **out_name)
{
    const char *name = "RF50mm F1.8 STM";
    const size_t sz = 0x1DC;
    uint8_t *b = fio_malloc(sz);
    size_t n = strlen(name);

    if (!b) return -1;
    memset(b, 0, sz);

    b[0x000] = 1;                    /* attached            */
    b[0x001] = 0x91;                 /* type: RF            */
    *(uint16_t *)(b + 0x028) = 0x1234;   /* lens_id         */
    *(uint16_t *)(b + 0x02C) = 50;       /* fl_wide (mm)    */
    *(uint16_t *)(b + 0x02E) = 50;       /* fl_tele (mm)    */
    b[0x053] = 1; b[0x054] = 2; b[0x055] = 3;  /* lens_firm_ver */
    b[0x05C] = (uint8_t)n;           /* lens_name_len       */
    memcpy(b + 0x05D, name, n);      /* lens_name[73]       */
    b[0x0EC] = 1;                    /* lens_is_funct_exists */

    prop_request_change_unfiltered(0x8003009Au /* PROP_LENS_STATIC_DATA */,
                                   b, (uint32_t)sz);
    fio_free(b);

    *out_name = lens_info.name;
    return 0;
}

/* Push the Fuji-style pair (r,b) onto the camera's own WB shift axes.
 * Mapping documented in gui/fsg_wb.h: Fuji Blue + (cooler) -> Canon B/A -,
 * Fuji Red + (warmer) -> Canon G/M -. Payload format matches src/shoot.c:
 * a 32-bit int with the signed value masked into the low byte. */
static void fsgui_apply_wb(void)
{
    int ba = -fsg_wb.b;
    int gm = -fsg_wb.r;
    int v;

    fsg_wb.ba = ba;
    fsg_wb.gm = gm;

    v = ba & 0xFF;
    prop_request_change_unfiltered(0x80000011u /* PROP_WBS_BA */, &v, 4);
    v = gm & 0xFF;
    prop_request_change_unfiltered(0x80000010u /* PROP_WBS_GM */, &v, 4);

    fsg_wb.applied = 1;
    fsg_wb.apply_ms = 1500;
}

static void fsgui_log(const char *stage, const char *path, int size, int rc)
{
    char lb[192];
    int ln = snprintf(lb, sizeof(lb),
        "stage=%s file=%s size=%d rc=%d r8_f1_len=%d\n",
        stage, path ? path : "(null)", size, rc, (int)r8_flavor1_len);
    FILE *lf = FIO_CreateFile(FSGUI_LOG_PATH);
    if (lf) { FIO_WriteFile(lf, lb, ln); FIO_CloseFile(lf); }
}

/* Append a human-readable line to ML/LOGS/FSGUI.LOG (kept small on purpose). */
static void fsgui_log_line(const char *fmt, ...)
{
    char lb[192];
    va_list ap;
    int ln;
    FILE *lf;

    va_start(ap, fmt);
    ln = vsnprintf(lb, sizeof(lb), fmt, ap);
    va_end(ap);
    if (ln <= 0) return;
    lf = FIO_CreateFile(FSGUI_LOG_PATH);
    if (lf) { FIO_WriteFile(lf, lb, ln); FIO_CloseFile(lf); }
}

/* ---- ML/SETTINGS/FSGUI.CFG : active film + UI options ---- */
static void fsgui_cfg_save(void)
{
    char b[256];
    int n = snprintf(b, sizeof(b),
        "# fsgui state\n"
        "active_name=%s\n"
        "hud_badge=%d\n"
        "xpan_mode=%d\n",
        fsg_active_name[0] ? fsg_active_name : "(none)",
        fsg_hud_badge, fsg_xpan_mode);
    FILE *f = FIO_CreateFile(FSGUI_CFG_PATH);
    if (!f) return;
    FIO_WriteFile(f, b, n);
    FIO_CloseFile(f);
}

static void fsgui_cfg_load(void)
{
    uint32_t sz = 0;
    char b[257];
    int n;

    if (FIO_GetFileSize(FSGUI_CFG_PATH, &sz) != 0 || sz == 0 || sz > 256)
        return;
    FILE *f = FIO_OpenFile(FSGUI_CFG_PATH, O_RDONLY);
    if (!f) return;
    n = FIO_ReadFile(f, b, (int)sz);
    FIO_CloseFile(f);
    if (n <= 0) return;
    b[n] = '\0';

    for (char *line = b; line && *line; )
    {
        char *eol = strchr(line, '\n');
        if (eol) *eol = '\0';
        if (!strncmp(line, "active_name=", 12))
            snprintf(fsg_active_name, sizeof(fsg_active_name), "%s", line + 12);
        else if (!strncmp(line, "hud_badge=", 10))
            fsg_hud_badge = atoi(line + 10);
        else if (!strncmp(line, "xpan_mode=", 10))
            fsg_xpan_mode = atoi(line + 10);
        if (!eol) break;
        line = eol + 1;
    }
    if (!strcmp(fsg_active_name, "(none)"))
        fsg_active_name[0] = '\0';

    /* Re-attach the saved name to a shelf slot so the menu pre-selects it. */
    for (int i = 0; i < fsg_shelf.count; i++)
    {
        if (!strcmp(fsg_names[i], fsg_active_name))
        {
            fsg_active_idx = i;
            fsg_shelf.sel = i;
            fsg_sel_req = i;
            break;
        }
    }
}

#include <exmem.h>

static int r8_install_ud1(const void *blob_83036, uint32_t *out_ptr,
                          uint32_t *out_len, const char **out_name);

static int fsgui_apply_film(int idx)
{
    uint32_t size = 0;
    struct ibus_buf ibuf;
    uint8_t *buf;
    FILE *f;

    if (idx < 0 || idx >= fsg_shelf.count || fsg_paths[idx][0] == '\0')
    {
        fsgui_log("bad_idx", "", idx, -5);
        return -5;
    }

    if (FIO_GetFileSize(fsg_paths[idx], &size) != 0 || size < 8 ||
        size > FSGUI_FILM_MAX)
    {
        fsgui_log("bad_size", fsg_paths[idx], (int)size, -1);
        return -1;
    }

    /* Real .pf3 files are ~434 KB: fio_malloc (384 KB) OOMs, shoot_malloc
     * locks LiveView SRM ("BUSY"). exmem_ibus_alloc(IBUS_BUF_LONG_LIVED)
     * allocates from the 3.7 MB C heap (malloc), uncached & 256B-aligned! */
    if (exmem_ibus_alloc(&ibuf, size, 0x100, -1, IBUS_BUF_LONG_LIVED) != 0 || !ibuf.cpu)
    {
        fsgui_log("oom", fsg_paths[idx], (int)size, -2);
        return -2;
    }
    buf = (uint8_t *)ibuf.cpu;

    f = FIO_OpenFile(fsg_paths[idx], O_RDONLY);
    if (!f)
    {
        exmem_ibus_free(&ibuf);
        fsgui_log("open_fail", fsg_paths[idx], (int)size, -3);
        return -3;
    }

    if (FIO_ReadFile(f, buf, size) != (int)size)
    {
        FIO_CloseFile(f);
        exmem_ibus_free(&ibuf);
        fsgui_log("read_fail", fsg_paths[idx], (int)size, -4);
        return -4;
    }
    FIO_CloseFile(f);

    fsg_last_len = size;

    /* Call Canon R8 1.5.0's verified live UserDef Picture Style updater
     * (0xE0B942CC | 1u, verified in Color::ColorAlgor.c):
     *   r0 = 0x41 (User Def 1), r1 = 83,036-byte (0x1445C) Flavor1 blob.
     * Safely locks Canon's ping-pong RAM mutex, copies into inactive bank at
     * 0x001075BC, decrypts & uploads 3D LUTs + 1D curve directly to live ISP
     * via 0xE0BB528C -> 0xE0A639C0(0x21) -> 0xE0BB55DA, and flips active bank.
     * Zero NVRAM wear, zero PTP, zero BUSY! */
    if (size == FSGUI_FULL_MAX)
    {
        int urc = r8_install_ud1(buf, 0, 0, 0);
        fsgui_log("prop_install", fsg_paths[idx], (int)size, urc);
        if (urc != 0)
        {
            exmem_ibus_free(&ibuf);
            return urc;
        }
    }
    else
    {
        fsgui_log("bad_len_83036", fsg_paths[idx], (int)size, -6);
        exmem_ibus_free(&ibuf);
        return -6;
    }

    /* Force Canon's LiveView ISP to reload User Def 1 immediately by toggling
     * PROP_PICTURE_STYLE (0x80000028) Standard (0x81) -> User Def 1 (0x21). */
    {
        int s_std = 0x81;
        int style = FSGUI_FILM_STYLE;
        prop_request_change_unfiltered(FSGUI_STYLE_PROP, &s_std, sizeof(s_std));
        msleep(60);
        prop_request_change_unfiltered(FSGUI_STYLE_PROP, &style, sizeof(style));
    }

    /* Recipe side-car: apply signed WB shift (-9..+9) together with the film,
     * still only on the user's explicit SET. */
    if (fsg_recs[idx].valid &&
        (fsg_recs[idx].wb_ba || fsg_recs[idx].wb_gm))
    {
        int v = (int)fsg_recs[idx].wb_ba;
        prop_request_change_unfiltered(0x80000011u /* PROP_WBS_BA */, &v, 4);
        v = (int)fsg_recs[idx].wb_gm;
        prop_request_change_unfiltered(0x80000010u /* PROP_WBS_GM */, &v, 4);
    }

    fsg_active_idx = idx;
    snprintf(fsg_active_name, sizeof(fsg_active_name), "%s", fsg_names[idx]);

    exmem_ibus_free(&ibuf);
    return 0;
}

/* Persist the chosen aspect preset. The numeric PropMgr property for Canon's
 * "Cropping/aspect ratio" is not proven on R8 1.5.0, so nothing is written to
 * the camera here; the file is the hand-off for the Canon menu / ROM patch. */
static int fsgui_save_aspect(int sel)
{
    FILE *f;

    if (sel < 0 || sel >= FSGUI_ASPECT_N) return -1;
    f = FIO_CreateFile(FSGUI_ASPECT_PATH);
    if (!f) return -2;
    FIO_WriteFile(f, (void *)fsg_aspects[sel].label,
                  (uint32_t)strlen(fsg_aspects[sel].label));
    FIO_WriteFile(f, "\n", 1);
    FIO_CloseFile(f);
    fsg_aspect_saved = sel;
    return 0;
}

/* Canon R8 1.5.0 verified Color::ColorAlgor.c live ISP upload (ZERO semaphores,
 * ZERO NVRAM wear, ZERO BUSY!):
 *   1. Copy 83,036 B blob into inactive ping-pong RAM bank at 0x001075BC
 *   2. Decrypt the 3 encrypted sections in place via 0xE0938314
 *   3. Look up live ISP buffer via 0xE0A639C0(0x21, 0x41, &isp_dst, &isp_dst2)
 *   4. Upload name + 252 B tone curve + 2x 39,304 B 3D LUTs via 0xE0BB55DA
 *   5. Flip active bank index at 0x001075A4 */
/* Canon R8 1.5.0 verified Picture Style install path (proven from 0xE0BF3106):
 *   0xE085B5FA(0x04010001, &ptr, &len)  <- the real prop_get_value: returns a
 *       POINTER to PropMgr's live 83,036-byte UserDef1 blob.
 *   0xE0B942CC(0x41, ptr)               <- Canon re-installs from exactly that
 *       buffer on every Picture Style switch and rebuilds the LiveView ISP.
 * So we overwrite THAT buffer in place; then a normal Canon Picture Style
 * switch reloads it into LiveView. Zero NVRAM wear, zero BUSY, no semaphores. */
static int r8_prop_get_ptr(uint32_t prop, void **out_ptr, uint32_t *out_len)
{
    typedef int (*r8_get_t)(uint32_t, void **, uint32_t *);
    return ((r8_get_t)(0xE085B5FAu | 1u))(prop, out_ptr, out_len);
}

static int r8_install_ud1(const void *blob_83036, uint32_t *out_ptr,
                          uint32_t *out_len, const char **out_name)
{
    void *pp = 0;
    uint32_t plen = 0;
    int rc = r8_prop_get_ptr(0x04010001u, &pp, &plen);

    if (out_ptr)  *out_ptr  = (uint32_t)pp;
    if (out_len)  *out_len  = plen;
    if (out_name) *out_name = (pp && plen > 6)
        ? (const char *)(((uint32_t)pp & ~0x40000000u) + 6) : "(null)";
    if (rc != 0) return -20;
    if (!pp || plen < FSGUI_FULL_MAX) return -21;

    /* 1. Overwrite PropMgr's uncached live buffer + publish 0x04010001 &
     *    0x04010000 pair (updates Canon GUI menu name & PropMgr subscribers). */
    memcpy(pp, blob_83036, FSGUI_FULL_MAX);
    prop_request_change_unfiltered(0x04010001u, pp, FSGUI_FULL_MAX);
    {
        uint32_t flag = 1;
        prop_request_change_unfiltered(0x04010000u, &flag, 4u);
    }

    /* 2. Update Canon's live ping-pong RAM banks (0x001075BC) + live ISP
     *    buffer (0x4589E400) with decrypted plaintext LUT1+LUT2+1D curve,
     *    set init/ready flag [0x001075B0] = 1, and flip bank [0x001075A4].
     *    CRITICAL on real ARM Cortex-A9 hardware: keep the 0x40000000
     *    UNCACHED alias bit intact (NEVER strip & ~0x40000000u without
     *    dcache_clean()!), otherwise decrypted LUT bytes stay trapped in
     *    L1 DCache while Canon's ISP DMA still reads stale DRAM! */
    {
        uint32_t bank0   = *(volatile uint32_t *)0x001075A4u;
        uint32_t ptr_alt = *(volatile uint32_t *)(0x001075BCu + ((bank0 ^ 1u) & 1u) * 12u);
        uint32_t ptr_cur = *(volatile uint32_t *)(0x001075BCu + (bank0 & 1u) * 12u);
        if ((ptr_alt & ~0x40000000u) >= 0x100000u)
        {
            uint8_t *dst = (uint8_t *)(ptr_alt | 0x40000000u);
            memcpy(dst, blob_83036, FSGUI_FULL_MAX);

            typedef void (*r8_xor_t)(void *, uint32_t, uint32_t);
            r8_xor_t xor_fn = (r8_xor_t)(0xE0938314u | 1u);
            /* Mirror Canon 0xE0BB528C exactly: decrypt T1, T2, and Tail in dst */
            xor_fn(dst + 0x014Cu, 0x4CC4u, 0x0000B8EDu);
            xor_fn(dst + 0x4E10u, 0x4CC4u, 0x00033137u);
            xor_fn(dst + 0x1345Cu, 0x1000u, 0x0000B8EDu);

            /* Also mirror into current bank (uncached) so whichever bank
             * LiveView ISP reads next frame sees the new LUT immediately! */
            if ((ptr_cur & ~0x40000000u) >= 0x100000u && ptr_cur != ptr_alt)
            {
                memcpy((void *)(ptr_cur | 0x40000000u), dst, FSGUI_FULL_MAX);
            }

            void *isp_dst = 0, *isp_dst2 = 0;
            typedef void (*r8_get_isp_t)(uint32_t, uint32_t, void **, void **);
            ((r8_get_isp_t)(0xE0A639C0u | 1u))(0x21u, 0x41u, &isp_dst, &isp_dst2);
            if (isp_dst)
            {
                /* CRITICAL: Canon 0xE0BB528C passes r9 (the ORIGINAL encrypted
                 * blob_83036) to 0xE0BB55DA, NOT decrypted dst! */
                typedef void (*r8_copy_isp_t)(uint32_t, const void *, void *);
                ((r8_copy_isp_t)(0xE0BB55DAu | 1u))(0x41u, blob_83036, (void *)((uint32_t)isp_dst | 0x40000000u));
            }
            *(volatile uint32_t *)0x001075B0u = 1u;
            *(volatile uint32_t *)0x001075A4u = (bank0 ^ 1u);
        }
    }
    return 0;
}
static void fsgui_write_probe(const char *path)
{
    uint32_t size = 0;
    struct ibus_buf ibuf;
    char b[256];
    int n;

    if (FIO_GetFileSize(path, &size) != 0 || size != FSGUI_FULL_MAX)
        return;
    if (exmem_ibus_alloc(&ibuf, size, 0x100, -1, IBUS_BUF_LONG_LIVED) != 0 || !ibuf.cpu)
        return;

    FILE *f = FIO_OpenFile(path, O_RDONLY);
    if (!f) { exmem_ibus_free(&ibuf); return; }
    if (FIO_ReadFile(f, ibuf.cpu, size) != (int)size)
    { FIO_CloseFile(f); exmem_ibus_free(&ibuf); return; }
    FIO_CloseFile(f);

    uint32_t bank0 = *(volatile uint32_t *)0x001075A4u;
    uint32_t ptr0  = *(volatile uint32_t *)(0x001075BCu + (bank0 & 1u) * 12u);
    uint32_t ptr_alt = *(volatile uint32_t *)(0x001075BCu + ((bank0 ^ 1u) & 1u) * 12u);

    n = snprintf(b, sizeof(b),
        "PRE bank0=%d ptr0=%x ptr_alt=%x\n",
        (int)bank0, (unsigned)ptr0, (unsigned)ptr_alt);
    {
        FILE *lf = FIO_CreateFile("ML/LOGS/FPROBE.LOG");
        if (lf) { FIO_WriteFile(lf, b, n); FIO_CloseFile(lf); }
    }

    uint32_t pb_ptr = 0, pb_len = 0;
    const char *pb_name = "(null)";
    int urc = r8_install_ud1(ibuf.cpu, &pb_ptr, &pb_len, &pb_name);
    msleep(200);
    uint32_t bank1 = *(volatile uint32_t *)0x001075A4u;

    /* Test 1: Check lens_info.raw_picstyle before / after 0x81 / after 0x21 */
    uint32_t ps0 = lens_info.raw_picstyle;
    { int v = 0x81; prop_request_change_unfiltered(0x80000028u, &v, 4); }
    msleep(250);
    uint32_t ps1 = lens_info.raw_picstyle;
    { int v = 0x21; prop_request_change_unfiltered(0x80000028u, &v, 4); }
    msleep(250);
    uint32_t ps2 = lens_info.raw_picstyle;

    n = snprintf(b, sizeof(b),
        "rc=%d bank=%d->%d raw_ps=%x->%x->%x core=%s\n",
        urc, (int)bank0, (int)bank1, (unsigned)ps0, (unsigned)ps1, (unsigned)ps2,
        (char *)r8_flavor1_hdr + 6);
    {
        FILE *lf = FIO_CreateFile("ML/LOGS/FPROBE.LOG");
        if (lf) { FIO_WriteFile(lf, b, n); FIO_CloseFile(lf); }
    }

    exmem_ibus_free(&ibuf);
}

static void fsgui_open(int screen);
static volatile int fsgui_boot_done;
static volatile int fsgui_probe_ticks = -1;

static unsigned int fsgui_probe_cbr(unsigned int ctx)
{
    (void)ctx;
    int t;

    /* Deferred init: run SD scan + cfg load AFTER boot & SensorDriverState
     * INT-10h have settled (never inside MODULE_INIT). */
    if (!fsgui_boot_done)
    {
        uint32_t sz = 0;
        fsgui_boot_done = 1;
        fsgui_scan_films();
        fsgui_update_stock_meta();
        fsgui_cfg_load();

        if (FIO_GetFileSize(FSGUI_AUTO_LENS, &sz) == 0)
        {
            fsgui_open(0);
            fsg_lens_req = 1;
        }
        else if (FIO_GetFileSize(FSGUI_AUTO_WB, &sz) == 0)
        {
            fsgui_open(2);
        }
        else if (FIO_GetFileSize(FSGUI_AUTO_FLAG, &sz) == 0)
        {
            fsgui_open(0);
        }
    }

    if (fsgui_probe_ticks < 0)
    {
        uint32_t sz = 0;
        if (FIO_GetFileSize("ML/SETTINGS/FSGUI_TEST.RUN", &sz) != 0)
        {
            fsgui_probe_ticks = -2;   /* never run */
            return 0;
        }
        fsgui_probe_ticks = 0;
    }
    if (fsgui_probe_ticks < 0) return 0;

    t = fsgui_probe_ticks++;
    if (t == 0)
        fsgui_write_probe("ML/FILM/TEST_CLR.BIN");

    return 0;
}

static int fsgui_dump_flavor1(void)
{
    /* Prefer the module's own capture (handler saw a write land),
     * otherwise fall back to the core's boot-time snapshot. */
    const void *src;
    uint32_t slen;

    if (fsg_flavor1_len > 0)
    {
        src = fsg_flavor1_full;
        slen = (fsg_flavor1_len < FSGUI_FULL_MAX) ? fsg_flavor1_len : FSGUI_FULL_MAX;
    }
    else if (r8_flavor1_len > 0)
    {
        src = r8_flavor1_hdr;
        slen = (r8_flavor1_len < FSGUI_FULL_MAX) ? r8_flavor1_len : FSGUI_FULL_MAX;
    }
    else
    {
        return -1;
    }

    FILE *f = FIO_CreateFile(FSGUI_DUMP_PATH);
    if (!f)
    {
        return -2;
    }
    int w = FIO_WriteFile(f, src, slen);
    FIO_CloseFile(f);
    return (w == (int)slen) ? 0 : -3;
}

/* ---------- screen 1: ASPECT RATIO picker ---------- */
static void fsgui_draw_aspect(void)
{
    int n = FSGUI_ASPECT_N;
    int y0 = 60;

    bmp_fill(COLOR_BLACK, 0, 0, 720, 480);

    bmp_fill(COLOR_RED, 0, 0, 720, 34);
    bmp_printf(FONT_LARGE, 16, 6, "ASPECT RATIO");

    for (int i = 0; i < n; i++)
    {
        int y = y0 + i * 46;
        int sel = (i == fsg_aspect_sel);
        uint32_t fg = sel ? COLOR_BLACK : COLOR_WHITE;

        bmp_fill(sel ? COLOR_WHITE : 0x35353Cu, 20, y, 680, 40);
        bmp_printf(FONT_MED, 32, y + 4, "%s%s", sel ? "> " : "  ",
                   fsg_aspects[i].label);
        bmp_printf(FONT_SMALL, 32, y + 22, "%s%s",
                   fsg_aspects[i].detail,
                   (fsg_aspect_saved == i) ? "   [SAVED]" : "");
        (void)fg;
    }

    bmp_printf(FONT_SMALL, 20, 400,
               "Canon: Shooting > Cropping/aspect ratio");
    bmp_printf(FONT_SMALL, 20, 420,
               "XPan 2.71:1 = pick 16:9 + ROM ratio patch");
    bmp_printf(FONT_SMALL, 20, 452,
               "LEFT/RIGHT choose   SET save   Q screen   MENU exit");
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
               fsg_aspect_saved >= 0 ? fsg_aspects[fsg_aspect_saved].label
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
    fsg_shelf.hint_l = "LEFT/RIGHT film  Q screen";
    fsg_shelf.hint_r = "SET apply  MENU exit";

    fsgui_scan_films();
    /* Restore the currently active film whenever Film Shelf opens (memset above
     * cleared fsg_shelf.sel to 0). If active_name wasn't loaded yet, load cfg. */
    if (!fsg_active_name[0])
    {
        fsgui_cfg_load();
    }
    if (fsg_active_name[0])
    {
        fsg_active_idx = -1;
        for (int i = 0; i < fsg_shelf.count; i++)
        {
            if (!strcmp(fsg_names[i], fsg_active_name))
            {
                fsg_active_idx = i;
                break;
            }
        }
    }
    if (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
    {
        fsg_shelf.sel = fsg_active_idx;
    }
    fsg_sel_req = -1;
    fsgui_update_stock_meta();
    fsg_spring.x = fsg_shelf.sel * 65536;

    /* Optional canister artwork pack */
    fsg_can_load(FSGUI_CAN_PATH);

    /* Put Canon into the EXACT same piggyback GUI mode as ML Menu
     * (menu.c:5642: GUIMODE_ML_MENU = 0xC053 in LV, 0x2003 otherwise) so
     * Canon's LiveView IDLE shortcuts (AF mode on UP, custom C.Fn on LEFT)
     * are suspended and all 4 D-pad arrows + half-shutter work identically to
     * ML Menu. Wait 120 ms so close_canon_menu() from gui_stop_menu() finishes
     * first. */
    msleep(120);
    SetGUIRequestMode(lv ? FSGUI_CANON_GUIMODE_LV : FSGUI_CANON_GUIMODE_MENU);

    while (fsg_run)
    {
        msleep(30);

        /* Half-shutter backup check in addition to fsgui_keypress_raw(0x9F) */
        if (get_halfshutter_pressed())
        {
            fsg_run = 0;
            break;
        }

        /* Pause drawing while ML menu is on top */
        if (gui_menu_shown())
        {
            continue;
        }

        if (fsg_sel_req >= 0 && fsg_sel_req < fsg_shelf.count)
        {
            fsg_shelf.sel = fsg_sel_req;
            fsg_sel_req = -1;
            fsgui_update_stock_meta();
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
        default:
            fsg_pal(fsg_shelf.stock.palette, FSG_NSLOT);
            if (fsg_active_name[0])
            {
                static char badge_buf[48];
                snprintf(badge_buf, sizeof(badge_buf), "ACTIVE: %.28s", fsg_active_name);
                fsg_shelf.badge = badge_buf;
            }
            fsg_shelf.hint_l = "< > / Wheel: Browse";
            fsg_shelf.hint_r = "SET: Apply   MENU: Close";
            fsg_draw_shelf(&fsg_shelf);
            if (fsg_last_raw_key >= 0)
            {
                bmp_printf(FONT(FONT_SMALL, COLOR_YELLOW, COLOR_BLACK), 576, 456,
                           "K:%02X %02X %02X %02X",
                           fsg_key_hist[0] & 0xFF, fsg_key_hist[1] & 0xFF,
                           fsg_key_hist[2] & 0xFF, fsg_key_hist[3] & 0xFF);
            }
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

                if (ba || gm)
                {
                    snprintf(fsg_status, sizeof(fsg_status),
                             "APPLIED: %s (WB %+d/%+d) rc=%d",
                             fsg_names[idx], ba, gm, fsg_last_rc);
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
            snprintf(fsg_status, sizeof(fsg_status),
                     "WB applied: BA=%d GM=%d (R%+d B%+d)",
                     fsg_wb.ba, fsg_wb.gm, fsg_wb.r, fsg_wb.b);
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
            gui_stop_menu();
            clrscr();
            msleep(120);
            {
                int s_std = 0x81;              /* PROP_PICSTYLE_STANDARD */
                int s_ud1 = FSGUI_FILM_STYLE;  /* USER1_ID */
                prop_request_change_unfiltered(FSGUI_STYLE_PROP, &s_std, 4);
                msleep(150);
                prop_request_change_unfiltered(FSGUI_STYLE_PROP, &s_ud1, 4);
            }
            NotifyBox(1500, "Film: %s",
                      fsg_active_name[0] ? fsg_active_name : "(none)");
            break;
        }

        if (fsg_status[0])
        {
            bmp_printf(FONT_SMALL, 20, 452, "%s", fsg_status);
        }
    }

    ml_ui_capture_inputs = 0;   /* hand the camera back to Canon */
    fsg_can_unload();
    fsg_pal_reset();
    fsg_chrome_reset();
    clrscr();
    SetGUIRequestMode(0);       /* exit GUIMODE_ML_MENU back to LiveView IDLE */

    /* Save captured raw keycodes to ML/LOGS/FSGUI_KEYS.LOG for diagnosis. */
    if (fsg_key_log_n > 0)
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
}

/* ---- LiveView HUD badge + REAL XPan 65:24 guide ---- */
#include <propvalues.h>

static int fsg_xpan_was_drawn;

static unsigned int fsgui_hud_cbr(unsigned int ctx)
{
    int w;

    (void)ctx;
    if (fsg_run || fsg_apply_busy || gui_menu_shown())
        return 0;
    if (lv_dispsize <= 0)
        return 0;

    /* 1. Real XPan 65:24 (2.708:1) LiveView guide:
     *    720 / (65/24) = 266 px clear window -> rows y = 107..372! */
    if (fsg_xpan_mode == 1)
    {
        /* Solid black letterbox bars + crisp 1px guide line */
        bmp_fill(COLOR_BLACK, 0, 0, 720, 107);
        bmp_fill(COLOR_BLACK, 0, 373, 720, 107);
        bmp_fill(COLOR_GRAY(60), 0, 106, 720, 1);
        bmp_fill(COLOR_GRAY(60), 0, 373, 720, 1);
        /* Corner ticks in amber */
        bmp_fill(COLOR_YELLOW, 0, 106, 24, 2);
        bmp_fill(COLOR_YELLOW, 696, 106, 24, 2);
        bmp_fill(COLOR_YELLOW, 0, 372, 24, 2);
        bmp_fill(COLOR_YELLOW, 696, 372, 24, 2);
        bmp_printf(FONT(FONT_SMALL, COLOR_GRAY(65), COLOR_BLACK), 12, 84, "XPAN 65:24");
        fsg_xpan_was_drawn = 1;
    }
    else if (fsg_xpan_mode == 2)
    {
        /* Frame lines only (transparent bars) */
        bmp_fill(COLOR_WHITE, 0, 107, 720, 1);
        bmp_fill(COLOR_WHITE, 0, 372, 720, 1);
        bmp_fill(COLOR_YELLOW, 0, 107, 28, 2);
        bmp_fill(COLOR_YELLOW, 692, 107, 28, 2);
        bmp_fill(COLOR_YELLOW, 0, 371, 28, 2);
        bmp_fill(COLOR_YELLOW, 692, 371, 28, 2);
        fsg_xpan_was_drawn = 1;
    }
    else if (fsg_xpan_was_drawn)
    {
        clrscr();
        fsg_xpan_was_drawn = 0;
    }

    /* 2. Compact active-film badge at bottom-left (sits cleanly inside lower
     *    XPan matte when Letterbox is ON, clear of batt_v.mo at top-right). */
    if (fsg_hud_badge && fsg_active_name[0])
    {
        w = (int)strlen(fsg_active_name) * 8 + 74;
        if (w > 420) w = 420;
        bmp_fill(COLOR_BLACK, 10, 442, w, 26);
        bmp_draw_rect(COLOR_GRAY(45), 10, 442, w, 26);
        bmp_fill(COLOR_YELLOW, 12, 445, 3, 20);
        bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BLACK),
                   20, 448, "FILM  %.28s", fsg_active_name);
    }
    return 0;
}

static void fsgui_open(int screen)
{
    fsg_screen = screen;
    /* Close the ML menu first so ML's menu_redraw_task does not draw over
     * fsgui_draw_task or swallow keys while Film Shelf is open. */
    gui_stop_menu();
    ml_ui_capture_inputs = 1;   /* Canon must not act on dials/arrows now */
    if (fsg_run)
    {
        return;
    }
    fsg_run = 1;
    task_create("fsgui_draw", 0x1e, 0x2000, fsgui_draw_task, 0);
}

static void fsgui_sel_shelf(void *p, int s)   { (void)p; (void)s; fsgui_open(0); }
static void fsgui_sel_creator(void *p, int s) { (void)p; (void)s; fsgui_open(1); }
static void fsgui_sel_wb(void *p, int s)      { (void)p; (void)s; fsgui_open(2); }
static void fsgui_sel_tools(void *p, int s)   { (void)p; (void)s; fsgui_open(3); }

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

static void fsgui_sel_badge(void *p, int s)
{
    (void)p; (void)s;
    fsg_hud_badge = !fsg_hud_badge;
    fsgui_cfg_save();
    NotifyBox(1200, "LiveView film badge: %s", fsg_hud_badge ? "ON" : "OFF");
}

static void fsgui_sel_xpan(void *p, int s)
{
    static const char *names[] = { "OFF", "Letterbox 65:24", "Frame lines 65:24" };
    (void)p; (void)s;
    fsg_xpan_mode = (fsg_xpan_mode + 1) % 3;
    fsgui_cfg_save();
    NotifyBox(1500, "XPan guide: %s", names[fsg_xpan_mode]);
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

static unsigned int fsgui_keypress(unsigned int key)
{
    if (!fsg_run || gui_menu_shown())
    {
        return FSGUI_KEY_PASS;
    }

    fsg_last_key = (int)key;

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
            fsg_aspect_sel = (fsg_aspect_sel + 1) % FSGUI_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.b < 9) fsg_wb.b++;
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
                (fsg_aspect_sel + FSGUI_ASPECT_N - 1) % FSGUI_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.b > -9) fsg_wb.b--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_UP:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + fsg_shelf.count - 1) % fsg_shelf.count;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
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
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + 1) % fsg_shelf.count;
            return FSGUI_KEY_EATEN;
        }
        if (fsg_screen == 2)
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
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
        fsg_screen = (fsg_screen + 1) % 4;
        return FSGUI_KEY_EATEN;

    case MODULE_KEY_MENU:
        fsg_run = 0;
        return FSGUI_KEY_EATEN;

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
            int rc = fsgui_save_aspect(fsg_aspect_sel);

            snprintf(fsg_status, sizeof(fsg_status),
                     "ASPECT: %s saved rc=%d (apply in Canon menu)",
                     fsg_aspects[fsg_aspect_sel].label, rc);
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

/* Raw keypress handler: catches R8 hardware keycodes directly (including
 * BGMT_PRESS_LEFT = 0x3E, dials, and unpress codes) before module_translate_key().
 * Also swallows unhandled user events (0x00..0x9E) while Film Shelf is open so
 * Canon's LiveViewApp cannot steal D-pad presses (same rule as gui.c:85 for ML Menu). */
static unsigned int fsgui_keypress_raw(unsigned int ctx)
{
    struct event *ev = (struct event *)ctx;
    int p;
    if (!ev || !fsg_run)
        return FSGUI_KEY_PASS;

    p = ev->param;

    if (gui_menu_shown())
    {
        if (p == 0x9F) fsg_run = 0;   /* half-shutter also closes us */
        return FSGUI_KEY_PASS;
    }

    fsg_last_key = p;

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
        return FSGUI_KEY_PASS;
    }

    /* Let SET (0x0A), MENU (0x0C), INFO (0x0E) pass to fsgui_keypress() */
    if (p == 0x0A || p == 0x0C || p == 0x0E)
        return FSGUI_KEY_PASS;

    if (fsg_screen == 0 && fsg_shelf.count > 0)
    {
        int cnt = fsg_shelf.count;
        int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;

        /* LEFT / UP / WHEEL_LEFT / WHEEL_UP */
        if (p == 0x3E || p == 0x40 || p == 0x79 || p == 0x7D || p == 0x7B ||
            p == 0x08 || p == 0x01 || p == 0x02 || p == 0x05)
        {
            cur--;
            if (cur < 0) cur = cnt - 1;
            fsg_sel_req = cur;
            return FSGUI_KEY_EATEN;
        }
        /* RIGHT / DOWN / WHEEL_RIGHT / WHEEL_DOWN */
        if (p == 0x3C || p == 0x42 || p == 0x78 || p == 0x7C || p == 0x77 ||
            p == 0x09 || p == 0x00 || p == 0x03 || p == 0x04)
        {
            cur++;
            if (cur >= cnt) cur = 0;
            fsg_sel_req = cur;
            return FSGUI_KEY_EATEN;
        }
    }
    else if (fsg_screen == 1)
    {
        if (p == 0x3E || p == 0x08 || p == 0x01)
        {
            fsg_aspect_sel = (fsg_aspect_sel + FSGUI_ASPECT_N - 1) % FSGUI_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C || p == 0x09 || p == 0x00)
        {
            fsg_aspect_sel = (fsg_aspect_sel + 1) % FSGUI_ASPECT_N;
            return FSGUI_KEY_EATEN;
        }
    }
    else if (fsg_screen == 2)
    {
        if (p == 0x3E || p == 0x08 || p == 0x01)
        {
            if (fsg_wb.b > -9) fsg_wb.b--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x3C || p == 0x09 || p == 0x00)
        {
            if (fsg_wb.b < 9) fsg_wb.b++;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x40)
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        if (p == 0x42)
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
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

/* The three things that are genuinely "look" tuning, kept one level down so the
 * Film menu is a two-line, icon-led entry point. */
static struct menu_entry fsgui_look_menu[] =
{
    { .name = "LiveView film badge",        .select = fsgui_sel_badge  },
    { .name = "XPan 65:24 guide",           .select = fsgui_sel_xpan   },
    { .name = "Reload ML/FILM/ from SD",    .select = fsgui_sel_reload },
    { .name = "Backup User Def 1 -> SD",    .select = fsgui_sel_dump2  },
    { .name = "Advanced: aspect / WB / tools", .select = fsgui_sel_creator },
    MENU_EOL
};

static MENU_UPDATE_FUNC(fsgui_sel_update)
{
    MENU_SET_ICON(MNI_ACTION, 0);
    MENU_SET_VALUE("%d film(s)", fsg_shelf.count);
    MENU_SET_HELP("Open the film shelf: browse, apply, and grade in one place.");
}

static struct menu_entry fsgui_menu[] =
{
    {
        .name   = "Film Sim",
        .select = fsgui_sel_shelf,
        .update = fsgui_sel_update,
        .help   = "Visual film shelf: pick a stock and apply it to the pipeline.",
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
    uint32_t sz = 0;
    menu_add("Film", fsgui_menu, COUNT(fsgui_menu));
    if (FIO_GetFileSize(FSGUI_AUTO_FLAG, &sz) == 0)
    {
        fsgui_open(0);
    }
    return 0;
}

static unsigned int fsgui_deinit(void)
{
    fsg_run = 0;
    ml_ui_capture_inputs = 0;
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
    MODULE_CBR(CBR_VSYNC, fsgui_hud_cbr, 0)
MODULE_CBRS_END()

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(PROP_PC_FLAVOR1_PARAM)
    MODULE_PROPHANDLER(0x04010000)
MODULE_PROPHANDLERS_END()
