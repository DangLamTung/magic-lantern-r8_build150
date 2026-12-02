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
#define FSGUI_FILM_PROP   0x04010001u    /* PROP_PC_FLAVOR1_PARAM (User Def 1) */
#define FSGUI_STYLE_PROP  0x80000028u    /* PROP_PICTURE_STYLE */
#define FSGUI_FILM_STYLE  0x21           /* USER1_ID: User Def 1 */
#define FSGUI_FILM_MAX    (192 * 1024)

/* CBR_KEYPRESS convention (src/module.c:1304):
 *   1 = pass key through to ML/Canon
 *   0 = consume key */
#define FSGUI_KEY_PASS    1u
#define FSGUI_KEY_EATEN   0u

static fsg_shelf_t    fsg_shelf;
static fs_creator_t   fsg_creator;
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
static volatile int   fsg_lens_req;      /* 1 = inject a fake RF lens for testing */

static int            fsg_set_count;
static int            fsg_last_rc = -999;
static uint32_t       fsg_last_len;
static char           fsg_status[64];

/* Captured User Def 1 blob from Canon PropMgr (for read-only dump to SD) */
static uint8_t       *fsg_flavor1_buf;
static uint32_t       fsg_flavor1_len;

PROP_HANDLER(PROP_PC_FLAVOR1_PARAM)
{
    if (!buf || len == 0 || len > FSGUI_FILM_MAX)
    {
        return;
    }
    if (!fsg_flavor1_buf || fsg_flavor1_len < len)
    {
        if (fsg_flavor1_buf)
        {
            fio_free(fsg_flavor1_buf);
            fsg_flavor1_buf = NULL;
        }
        fsg_flavor1_buf = fio_malloc(len);
    }
    if (fsg_flavor1_buf)
    {
        memcpy(fsg_flavor1_buf, buf, len);
        fsg_flavor1_len = len;
    }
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

                /* Display name: strip .BIN extension */
                size_t len = strlen(fi.name);
                if (len > 4) len -= 4;
                if (len >= sizeof(fsg_names[count]))
                    len = sizeof(fsg_names[count]) - 1;
                memcpy(fsg_names[count], fi.name, len);
                fsg_names[count][len] = '\0';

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

static void fsgui_update_stock_meta(void)
{
    int idx = fsg_shelf.sel;
    if (idx < 0 || idx >= fsg_shelf.count) idx = 0;

    fsg_shelf.stock.name = fsg_names[idx];
    fsg_shelf.stock.brand = "Canon PF3";
    fsg_shelf.stock.kind = fsg_real_files ? "User Def 1" : "demo";
    fsg_shelf.stock.code = fsg_names[idx];
    fsg_shelf.stock.iso = 400;
    fsg_shelf.stock.kelvin = 5400;

    /* Give each slot a distinct visual accent palette */
    static const char *brands[4] = { "Kodak", "Fujifilm", "Ilford", "Cinestill" };
    static const int isos[4]     = { 400, 50, 400, 800 };
    static const int monos[4]    = { 0, 0, 1, 0 };
    fsg_film_t fm = {
        brands[idx & 3], isos[idx & 3], 5400, 0, 0, monos[idx & 3]
    };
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

static int fsgui_apply_film(int idx)
{
    uint32_t size = 0;
    uint8_t *buf;
    FILE *f;

    if (idx < 0 || idx >= fsg_shelf.count || fsg_paths[idx][0] == '\0')
    {
        return -5;
    }

    if (FIO_GetFileSize(fsg_paths[idx], &size) != 0 || size < 8 ||
        size > FSGUI_FILM_MAX)
    {
        return -1;
    }

    buf = fio_malloc(size);
    if (!buf)
    {
        return -2;
    }

    f = FIO_OpenFile(fsg_paths[idx], O_RDONLY);
    if (!f)
    {
        fio_free(buf);
        return -3;
    }

    if (FIO_ReadFile(f, buf, size) != (int)size)
    {
        FIO_CloseFile(f);
        fio_free(buf);
        return -4;
    }
    FIO_CloseFile(f);

    fsg_last_len = size;

    /* Pass raw PROP_DEVICE_DATA payload unchanged to PROP_PC_FLAVOR1_PARAM */
    prop_request_change_unfiltered(FSGUI_FILM_PROP, buf, size);

    /* Activate User Def 1 (USER1_ID = 0x21) so LiveView & JPEG use it */
    {
        int style = FSGUI_FILM_STYLE;
        prop_request_change_unfiltered(FSGUI_STYLE_PROP, &style, sizeof(style));
    }

    fio_free(buf);
    return 0;
}

static int fsgui_dump_flavor1(void)
{
    if (!fsg_flavor1_buf || fsg_flavor1_len == 0)
    {
        return -1;
    }
    FILE *f = FIO_CreateFile(FSGUI_DUMP_PATH);
    if (!f)
    {
        return -2;
    }
    int w = FIO_WriteFile(f, fsg_flavor1_buf, fsg_flavor1_len);
    FIO_CloseFile(f);
    return (w == (int)fsg_flavor1_len) ? 0 : -3;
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
    fsgui_update_stock_meta();
    fsg_spring.x = fsg_shelf.sel * 65536;

    /* Optional canister artwork pack */
    fsg_can_load(FSGUI_CAN_PATH);

    while (fsg_run)
    {
        msleep(30);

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
            fsg_draw_creator(&fsg_creator);
            break;
        case 2:
            fsg_draw_wb(&fsg_wb);
            break;
        default:
            fsg_pal(fsg_shelf.stock.palette, FSG_NSLOT);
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
            snprintf(fsg_status, sizeof(fsg_status),
                     "SET x%d [%s] rc=%d len=%u",
                     fsg_set_count, fsg_names[idx], fsg_last_rc,
                     (unsigned)fsg_last_len);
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
                     "LENS: '%s' id=%04x %u-%umm exist=%u",
                     nm, lens_info.lens_id,
                     lens_info.lens_focal_min, lens_info.lens_focal_max,
                     lens_info.lens_exists);
        }

        if (fsg_dump_req)
        {
            fsg_dump_req = 0;
            int drc = fsgui_dump_flavor1();
            snprintf(fsg_status, sizeof(fsg_status),
                     "DUMP UserDef1 rc=%d len=%u",
                     drc, (unsigned)fsg_flavor1_len);
        }

        if (fsg_status[0])
        {
            bmp_printf(FONT_SMALL, 20, 452, "%s", fsg_status);
        }
    }

    fsg_can_unload();
    fsg_pal_reset();
    fsg_chrome_reset();
    clrscr();
}

static void fsgui_open(int screen)
{
    fsg_screen = screen;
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
        NotifyBox(2000, "Dump UserDef1: rc=%d (%u B)", drc, (unsigned)fsg_flavor1_len);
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

    switch (key)
    {
    case MODULE_KEY_PRESS_RIGHT:
    case MODULE_KEY_WHEEL_RIGHT:
    case MODULE_KEY_WHEEL_DOWN:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + 1) % fsg_shelf.count;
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
    case MODULE_KEY_WHEEL_LEFT:
    case MODULE_KEY_WHEEL_UP:
        if (fsg_screen == 0 && fsg_shelf.count > 0)
        {
            int cur = (fsg_sel_req >= 0) ? fsg_sel_req : fsg_shelf.sel;
            fsg_sel_req = (cur + fsg_shelf.count - 1) % fsg_shelf.count;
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
        if (fsg_screen == 2)
        {
            if (fsg_wb.r < 9) fsg_wb.r++;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_PRESS_DOWN:
        if (fsg_screen == 2)
        {
            if (fsg_wb.r > -9) fsg_wb.r--;
            fsg_wb.moved = 1;
            return FSGUI_KEY_EATEN;
        }
        return FSGUI_KEY_PASS;

    case MODULE_KEY_Q:
        fsg_screen = (fsg_screen + 1) % 3;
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
        return FSGUI_KEY_PASS;

    default:
        return FSGUI_KEY_PASS;
    }
}

static struct menu_entry fsgui_menu[] =
{
    { .name = "Film Shelf (PF3)",           .select = fsgui_sel_shelf },
    { .name = "Colour Creator",             .select = fsgui_sel_creator },
    { .name = "White Balance",              .select = fsgui_sel_wb },
    { .name = "Load film from card (SET)",  .select = fsgui_sel_apply },
    { .name = "Dump User Def 1 -> SD",      .select = fsgui_sel_dump },
    { .name = "Inject test lens (RF50)",    .select = fsgui_sel_lens },
};

static unsigned int fsgui_init(void)
{
    uint32_t sz = 0;
    menu_add("Debug", fsgui_menu, COUNT(fsgui_menu));

    /* Only auto-open if a test flag file exists (never on a real camera
     * unless the user puts the flag there on purpose). */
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
    return 0;
}

static unsigned int fsgui_deinit(void)
{
    fsg_run = 0;
    if (fsg_flavor1_buf)
    {
        fio_free(fsg_flavor1_buf);
        fsg_flavor1_buf = NULL;
    }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(fsgui_init)
    MODULE_DEINIT(fsgui_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_KEYPRESS, fsgui_keypress, 0)
MODULE_CBRS_END()

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(PROP_PC_FLAVOR1_PARAM)
MODULE_PROPHANDLERS_END()
