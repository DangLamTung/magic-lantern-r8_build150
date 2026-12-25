/* Colour Creator .fs persistence, look-switch bridge, and on-camera bake task. */
#include "fsgui_internal.h"
#include "../fspost/se/se.h"
#include "../fspost/se/stock.h"
#include "../fspost/se/look.h"
#include "../fspost/se/se_bake.h"
#include "r8_blob.h"

/* ------------------------------------------------------------------ *
 *  Colour Creator: state, keys, and baking it into a Picture Style
 * ------------------------------------------------------------------ */

void fsgui_creator_ensure(void)
{
    const char *stock = fsg_active_name[0] ? fsg_active_name : "WHEEL";
    if (!fsg_cr_ready)
    {
        fs_creator_defaults(&fsg_cr, stock);
        fsg_cr_ready = 1;
        return;
    }
    /* the header should name the film that is actually active now (review F23) */
    if (fsg_cr.stock != stock)
    {
        fsg_cr.stock = stock;
        fsg_cr.dirty = 1;
    }
}


/* ---- Colour Creator: save / load the wheel recipe (.fs) --------------------
 *
 * The creator's own footer promises "PLAY save" and the slots screen promises
 * "SET load", but the module never did either, so a dialled wheel could not
 * leave the camera. Both live here now; the keys only raise flags because key
 * handlers must not touch the card, and the draw loop calls these. */


/* ---- Film-sim bridge: hand the recipe's GRAIN/HALATION to yuvhook --------
 *
 * The .fs recipe already carries GRAIN, GRAIN_SIZE and HALATION, but nothing
 * consumed them for the actual photo: they only ever fed the PC-side baked
 * engine. yuvhook (which grades the YUV plane in-shutter) now watches this tiny
 * file, so saving or loading a film sim also sets the grain/halation that ends
 * up in the JPEG.
 *
 * Scale: the recipe speaks 0..100 for both; yuvhook's halation level is 0..400
 * where 120 is a normal CineStill-style glow, so it gets 4x.
 */
static int fsgui_push_film_look(int grain, int halation, int radius)
{
    char txt[96];
    int n;
    FILE *f;

    if (grain < 0) grain = 0;
    if (halation < 0) halation = 0;
    if (radius <= 0) radius = 16;
    /* apply follows the switch, not a hardcoded 1: saving a recipe used to arm the
     * hook silently while the Grain+Halation switch still read OFF (review c-3). */
    n = snprintf(txt, sizeof txt,
                 "grain=%d\nhal=%d\nhal_radius=%d\napply=%d\n",
                 grain, halation * 4, radius, fsg_photo_look_on ? 1 : 0);
    if (n <= 0) return -1;
    f = FIO_CreateFile("ML/SETTINGS/yuvhook.fs");
    if (!f) return -1;
    FIO_WriteFile(f, txt, n);
    FIO_CloseFile(f);
    return 0;
}

/* Every slot is its own file and its own look name. */
void fsgui_creator_set_slot(int slot)
{
    if (slot < 0 || slot >= FS_CREATOR_SLOTS) slot = 0;
    fsg_cr.slot_cur  = slot;
    fsg_cr.slot_name = fsg_cr.slot_file[slot];
    fsg_cr.look_name = fsg_cr.slot_file[slot];
}

/* Mark the slots that already have a file, once, so the slot screen does not call
 * a saved recipe EMPTY. Draw task only (SD access). */
void fsgui_creator_scan_slots(void)
{
    static int done;
    int i;

    if (done) return;
    done = 1;
    for (i = 0; i < FS_CREATOR_SLOTS; i++)
    {
        char path[32];
        uint32_t sz = 0;
        if (fsg_cr.slot_label[i]) continue;
        snprintf(path, sizeof path, "ML/FILM/%s.fs", fsg_cr.slot_file[i]);
        if (FIO_GetFileSize(path, &sz) == 0 && sz > 0)
            fsg_cr.slot_label[i] = "SAVED";
    }
}

const char *fsgui_creator_slot_path(void)
{
    static char path[32];
    const char *f = fsg_cr.slot_file[fsg_cr.slot_cur]
                        ? fsg_cr.slot_file[fsg_cr.slot_cur] : "WHEEL";
    snprintf(path, sizeof path, "ML/FILM/%s.fs", f);
    return path;
}

int fsgui_creator_save(void)
{
    char *recipe = malloc(4096);
    const char *name = fsg_cr.look_name ? fsg_cr.look_name : "WHEEL";
    const char *path = fsgui_creator_slot_path();
    int len, wrote;
    FILE *f;

    if (!recipe) { fsg_cr.save_err = 1; return -1; }
    len = fs_creator_write(&fsg_cr, recipe, 4096, name);
    if (len <= 0) { free(recipe); fsg_cr.save_err = 1; return -1; }

    f = FIO_CreateFile(path);
    if (!f) { free(recipe); fsg_cr.save_err = 1; return -1; }
    wrote = FIO_WriteFile(f, recipe, len);
    FIO_CloseFile(f);
    free(recipe);
    if (wrote != len) { fsg_cr.save_err = 1; return -1; }

    fsg_cr.save_err = 0;
    fsg_cr.saved = 1;
    fsg_cr.dirty = 0;
    fsg_cr.saved_name = name;
    snprintf(fsg_slot_names[fsg_cr.slot_cur],
             sizeof fsg_slot_names[fsg_cr.slot_cur], "%s", name);
    fsg_cr.slot_label[fsg_cr.slot_cur] = fsg_slot_names[fsg_cr.slot_cur];
    fsgui_log_line("creator: saved %s (%d B)", path, len);
    fsgui_push_film_look(fsg_cr.grain, fsg_cr.halation, 16);
    return 0;
}

/* Everything the recipe describes, back to neutral: a key the file does not have
 * must not keep the value of the wheel that was open before. */
static void fsgui_creator_neutral(void)
{
    int i;
    for (i = 0; i < FS_CREATOR_WEDGES; i++)
    {
        fsg_cr.sat[i] = 100;
        fsg_cr.rot[i] = 0;
        fsg_cr.lum[i] = 100;
    }
    fsg_cr.shadow = fsg_cr.highlight = 0;
    fsg_cr.grain = fsg_cr.grain_size = fsg_cr.halation = 0;
    fsg_cr.chrome = fsg_cr.fx_blue = 0;
    fsg_hal_radius_from_recipe = 16;
}

/* Parse the part of a .fs recipe the creator owns: what fs_creator_write() emits. */
static int fsgui_creator_parse(const char *txt, int len)
{
    const char *p = txt, *end = txt + len;
    int sat = 0, rot = 0, lum = 0;

    while (p < end)
    {
        const char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        if (!strncmp(p, "NAME", 4))
        {
            const char *v = p + 4;
            int n = 0;
            while (v < nl && (*v == ' ' || *v == '\t')) v++;
            while (v < nl && n < (int)sizeof fsg_slot_names[0] - 1)
                fsg_slot_names[fsg_cr.slot_pick][n++] = *v++;
            while (n > 0 && (fsg_slot_names[fsg_cr.slot_pick][n-1] == ' ' ||
                             fsg_slot_names[fsg_cr.slot_pick][n-1] == '\r'))
                n--;
            fsg_slot_names[fsg_cr.slot_pick][n] = 0;
            if (n) fsg_cr.slot_label[fsg_cr.slot_pick] = fsg_slot_names[fsg_cr.slot_pick];
        }
        else if (!strncmp(p, "HUE_SAT", 7) || !strncmp(p, "HUE_ROT", 7) ||
                 !strncmp(p, "HUE_LUM", 7))
        {
            int *dst = (p[4] == 'S') ? fsg_cr.sat : (p[4] == 'R') ? fsg_cr.rot : fsg_cr.lum;
            const char *v = p + 7;
            int i;
            (void)sat; (void)rot; (void)lum;
            for (i = 0; i < FS_CREATOR_WEDGES && v < nl; i++)
            {
                int sign = 1, val = 0, any = 0;
                while (v < nl && (*v == ',' || *v == ' ' || *v == '\t')) v++;
                if (v < nl && (*v == '-' || *v == '+')) { sign = (*v == '-') ? -1 : 1; v++; }
                while (v < nl && *v >= '0' && *v <= '9') { val = val * 10 + (*v - '0'); v++; any = 1; }
                if (any) dst[i] = sign * val;
                while (v < nl && *v != ',') v++;
            }
        }
        else if (!strncmp(p, "CURVE ", 6))
        {
            /* five "in,out" points; the ones at 64 and 192 carry the two handles */
            const char *v = p + 6;
            int in64 = -1, in192 = -1;
            while (v < nl)
            {
                int a = 0, b = 0;
                while (v < nl && (*v < '0' || *v > '9')) v++;
                while (v < nl && *v >= '0' && *v <= '9') a = a * 10 + (*v++ - '0');
                if (v >= nl || *v != ',') break;
                v++;
                while (v < nl && *v >= '0' && *v <= '9') b = b * 10 + (*v++ - '0');
                if (a == 64)  in64  = b;
                if (a == 192) in192 = b;
            }
            if (in64 >= 0 && in192 >= 0)
                fs_creator_tone_from_curve(&fsg_cr, in64, in192);
        }
        else if (!strncmp(p, "COLOR_CHROME", 12) || !strncmp(p, "FX_BLUE", 7))
        {
            int *dst = (p[0] == 'C') ? &fsg_cr.chrome : &fsg_cr.fx_blue;
            const char *v = p + ((p[0] == 'C') ? 12 : 7);
            while (v < nl && (*v == ' ' || *v == '\t')) v++;
            *dst = (v < nl && *v == 'S') ? 2 : (v < nl && *v == 'W') ? 1 : 0;
        }
        else if (!strncmp(p, "GRAIN_SIZE", 10))
        {
            const char *v = p + 10;
            int val = 0;
            while (v < nl && (*v == ' ' || *v == '\t')) v++;
            while (v < nl && *v >= '0' && *v <= '9') val = val * 10 + (*v++ - '0');
            fsg_cr.grain_size = val;
        }
        else if (!strncmp(p, "GRAIN", 5))
        {
            const char *v = p + 5;
            int val = 0;
            while (v < nl && (*v == ' ' || *v == '\t')) v++;
            while (v < nl && *v >= '0' && *v <= '9') val = val * 10 + (*v++ - '0');
            fsg_cr.grain = val;
        }
        else if (!strncmp(p, "HALATION", 8))
        {
            const char *v = p + 8;
            int k = 0, val;
            /* HALATION <amount> <hue> <radius> */
            while (k < 3 && v < nl)
            {
                while (v < nl && (*v == ' ' || *v == '\t')) v++;
                val = 0;
                while (v < nl && *v >= '0' && *v <= '9') val = val * 10 + (*v++ - '0');
                if (k == 0) fsg_cr.halation = val;
                if (k == 2) fsg_hal_radius_from_recipe = val;
                k++;
                while (v < nl && *v != ' ') v++;
            }
        }
        p = (nl < end) ? nl + 1 : end;
    }
    return 0;
}

int fsgui_creator_load_slot(void)
{
    char *buf = malloc(4096);
    const char *fname = fsg_cr.slot_file[fsg_cr.slot_pick]
                            ? fsg_cr.slot_file[fsg_cr.slot_pick] : "WHEEL";
    char path[32];
    FILE *f;
    int n;

    if (!buf) { NotifyBox(3000, "Creator: out of memory"); return -1; }
    snprintf(path, sizeof path, "ML/FILM/%s.fs", fname);
    f = FIO_OpenFile(path, O_RDONLY);
    if (!f)
    {
        /* an empty slot starts a neutral wheel, as the slot screen says */
        free(buf);
        fsgui_creator_neutral();
        fsgui_creator_set_slot(fsg_cr.slot_pick);
        fsg_cr.saved = 0;
        fsg_cr.dirty = 0;
        NotifyBox(3000, "Creator: %s is empty, new wheel", path);
        return 0;
    }
    n = FIO_ReadFile(f, buf, 4095);
    FIO_CloseFile(f);
    if (n <= 0) { free(buf); NotifyBox(3000, "Creator: empty recipe"); return -1; }

    buf[n] = 0;
    fsgui_creator_neutral();
    fsgui_creator_parse(buf, n);
    free(buf);
    fsgui_creator_set_slot(fsg_cr.slot_pick);
    fsg_cr.saved = 1;
    fsg_cr.dirty = 0;
    fsg_cr.saved_name = fsg_cr.look_name;
    fsgui_push_film_look(fsg_cr.grain, fsg_cr.halation, fsg_hal_radius_from_recipe);
    fsgui_log_line("creator: loaded %s", path);
    NotifyBox(2500, "Creator: loaded %s", path);
    return 0;
}


/* ---- Film-sim switch: grain + halation on the photo ---------------------- */

static void fsgui_push_look_switch(void)
{
    char txt[96];
    int n;
    FILE *f;
    /* Always write grain/hal: writing them only when non-zero meant dragging a slider
     * back to 0 never reached yuvhook, so the JPEG kept the old grain (review N2). The
     * values are synced from this same file at boot, so they cannot be stale. */
    n = snprintf(txt, sizeof txt,
                 "grain=%d\nhal=%d\nhal_radius=%d\napply=%d\n",
                 fsg_cr.grain, fsg_cr.halation * 4, fsg_hal_radius_from_recipe,
                 fsg_photo_look_on ? 1 : 0);
    if (n <= 0) return;
    f = FIO_CreateFile("ML/SETTINGS/yuvhook.fs");
    if (!f) return;
    FIO_WriteFile(f, txt, n);
    FIO_CloseFile(f);
}

/* Called when the grain/halation sliders change. menu.c invokes entry->select INSTEAD
 * of its own numeric toggle whenever .select is present (menu.c:4427/4525), so this
 * has to move the value itself or the slider freezes (review round 2, N2). The bridge
 * file is pushed even when the value reaches 0, otherwise turning grain off never
 * reaches yuvhook (N2 second half). */
void fsgui_sel_look_push(void *p, int s)
{
    menu_numeric_toggle((int *)p, s, 0, 100);
    fsgui_push_look_switch();
}

void fsgui_sel_look_toggle(void *p, int s)
{
    (void)p; (void)s;
    fsg_photo_look_on = !fsg_photo_look_on;
    fsgui_push_look_switch();
    NotifyBox(2000, "Grain+halation in photo: %s", fsg_photo_look_on ? "ON" : "OFF");
}

void fsgui_sel_creator_save(void *p, int s)
{
    (void)p; (void)s;
    fsgui_creator_ensure();
    if (fsgui_creator_save() == 0)
        NotifyBox(3000, "Saved %s", fsgui_creator_slot_path());
    else
        NotifyBox(3000, "Save failed (see FSGUI.LOG)");
}

void fsgui_sel_creator_load(void *p, int s)
{
    (void)p; (void)s;
    fsgui_creator_ensure();
    fsgui_creator_load_slot();
}

/* Receives n rows of the engine's output and keeps the first n*n pixels. */
static int fsgui_bake_emit(void *vc, const uint8_t *row, int width)
{
    struct
    {
        uint8_t *px;
        int row;
    } *c = (void *)vc;

    if (c->row >= 17 || width != se_bake_width(17)) return 1;
    memcpy(c->px + (size_t)c->row * (size_t)(17 * 17) * 3u, row,
           (size_t)(17 * 17) * 3u);
    c->row++;
    return 0;
}

/* The creator writes a .fs recipe; this turns that recipe into the 83,036-byte
 * Canon User Def blob the shelf already knows how to install, and leaves both on
 * the card. Everything runs through the camera's own engine, so no desktop step
 * is needed. */
static volatile int fsg_bake_busy;

int fsgui_bake_wheel(char *msg, int cap)
{
    enum { N = 17, SIZE = N * N * N * 3 };
    char *fs_text = NULL;
    uint8_t *cube = NULL;
    static uint8_t rowbuf[1024];
    /* .bss, not stack: with the blob builder this call already sat at ~28 KB and
     * a camera task stack is 8-12 KB (review F1). */
    static se_stock st;
    static se_look lk;
    se_arena ar;
    se_look_run *run = NULL;
    uint8_t *arena = NULL, *tpl = NULL;
    uint32_t tsz = 0;
    uint8_t *blob = NULL;
    struct { uint8_t *px; int row; } ctx;
    const char *name;
    int len, rc = 0;
    FILE *f;

    {
        uint32_t fl = cli();
        int was_busy = fsg_bake_busy;
        if (!was_busy) fsg_bake_busy = 1;
        sei(fl);
        if (was_busy) { snprintf(msg, cap, "bake already running"); return -1; }
    }
#define BLOB_FAIL(...) do { free(fs_text); free(cube); fsg_bake_busy = 0; snprintf(msg, cap, __VA_ARGS__); return -1; } while (0)

    fs_text = malloc(4096);
    cube = malloc(SIZE);
    if (!fs_text || !cube) BLOB_FAIL("out of memory");

    fsgui_creator_ensure();
    name = fsg_cr.look_name ? fsg_cr.look_name : "WHEEL";

    len = fs_creator_write(&fsg_cr, fs_text, 4096, name);
    if (len <= 0) BLOB_FAIL("recipe too long");

    f = FIO_CreateFile("ML/FILM/BAKED.fs");
    if (!f) BLOB_FAIL("cannot write BAKED.fs");
    FIO_WriteFile(f, fs_text, len);
    FIO_CloseFile(f);

    /* the template carries the 252-byte tone block that cannot be derived from
     * the engine; any film blob on the card has the same bytes there */
    tpl = (uint8_t *)fio_malloc(FSGUI_FULL_MAX);
    if (!tpl) BLOB_FAIL("no heap for template");
    /* Fallbacks, because the user may have deleted the film we first picked
     * (review F11); last resort is the PROP snapshot the module already holds. */
    {
        static const char *const tpl_paths[] = {
            "ML/FILM/KCHROME64.BIN", "ML/FILM/ACROS100.BIN", "ML/FILM/E100.BIN"
        };
        int ti, got = -1;
        for (ti = 0; ti < (int)(sizeof tpl_paths / sizeof tpl_paths[0]) && got != (int)FSGUI_FULL_MAX; ti++)
        {
            FILE *tf = FIO_OpenFile(tpl_paths[ti], O_RDONLY);
            got = tf ? FIO_ReadFile(tf, tpl, (int)FSGUI_FULL_MAX) : -1;
            if (tf) FIO_CloseFile(tf);
        }
        if (got != (int)FSGUI_FULL_MAX && fsg_flavor1_len >= FSGUI_FULL_MAX)
        {
            memcpy(tpl, fsg_flavor1_full, FSGUI_FULL_MAX);
            got = (int)FSGUI_FULL_MAX;
        }
        tsz = (uint32_t)got;
    }
    if ((int)tsz != (int)FSGUI_FULL_MAX)
    {
        fio_free(tpl);
        BLOB_FAIL("no usable template on card");
    }

    if (se_stock_parse(fs_text, (size_t)len, &st) != SE_OK)
    {
        fio_free(tpl);
        BLOB_FAIL("recipe parse failed");
    }
    se_look_from_stock(&st, 1, &lk);
    lk.grain = 0;
    lk.hal_amount = 0;

    {
        size_t need = se_bake_arena_bytes(&lk, N) + 4096;
        arena = (uint8_t *)fio_malloc(need);
        if (!arena) { fio_free(tpl); BLOB_FAIL("no heap for engine"); }
        se_arena_init(&ar, arena, need);
    }
    if (se_look_begin(&run, &lk, se_bake_width(N), &ar) != SE_OK)
    {
        rc = -1;
    }
    else
    {
        ctx.px = cube;
        ctx.row = 0;
        if (se_bake_cube(run, N, rowbuf, fsgui_bake_emit, &ctx) != SE_OK) rc = -1;
        else if (se_look_end(run, fsgui_bake_emit, &ctx) != SE_OK) rc = -1;
        else if (ctx.row != N) rc = -1;
    }

    if (rc == 0)
    {
        r8_blob_keys_from_rom();
        /* in place: the template buffer becomes the blob */
        blob = tpl;
        if (r8_blob_build(blob, tpl, name, cube) != 0) rc = -1;
    }
    if (rc == 0)
    {
        f = FIO_CreateFile("ML/FILM/BAKED.BIN");
        if (!f) rc = -1;
        else
        {
            /* A short write (card full) used to be reported as success and the
             * shelf then refused the file without saying why (review F10). */
            int wrote = FIO_WriteFile(f, blob, FSGUI_FULL_MAX);
            FIO_CloseFile(f);
            if (wrote != (int)FSGUI_FULL_MAX)
            {
                FIO_RemoveFile("ML/FILM/BAKED.BIN");
                fio_free(tpl);
                if (arena) { fio_free(arena); arena = 0; }
                BLOB_FAIL("write failed (%d/%d)", wrote, (int)FSGUI_FULL_MAX);
            }
            f = FIO_CreateFile("ML/FILM/BAKED.REC");
            if (f)
            {
                char rec[96];
                int rn = snprintf(rec, sizeof rec, "NAME=%s\nBRAND=ML\nWB_BA=0\nWB_GM=0\nASPECT=-1\n", name);
                FIO_WriteFile(f, rec, rn);
                FIO_CloseFile(f);
            }
            fsg_cr.saved = 1;
            fsg_cr.saved_name = name;
            fsg_cr.save_err = 0;
            snprintf(msg, cap, "baked ML/FILM/BAKED.BIN");
        }
    }

    if (arena) fio_free(arena);
    if (tpl) fio_free(tpl);
    free(fs_text);
    free(cube);
    /* Clearing the flag on the success path as well: it used to be cleared only by
     * BLOB_FAIL, so from the second bake on the menu always answered "bake already
     * running" until the camera was rebooted (review c-2). */
    fsg_bake_busy = 0;
    if (rc != 0)
    {
        fsg_cr.save_err = 1;
        if (msg[0] == 0) snprintf(msg, cap, "bake failed");
    }
    return rc;
}

/* The three things that are genuinely "look" tuning, kept one level down so the
 * Film menu is a two-line, icon-led entry point. */
void fsgui_sel_creator_wheel(void *p, int s)
{
    (void)p; (void)s;
    fsgui_creator_ensure();
    fsg_cr_sig_valid = 0;      /* force a full repaint when the screen opens */
    fsgui_open(4);
}

void fsgui_sel_bake(void *p, int s)
{
    char msg[64];
    (void)p; (void)s;
    msg[0] = 0;
    if (fsgui_bake_wheel(msg, sizeof msg) == 0)
        NotifyBox(4000, "fsgui: %s\nFilm Shelf > BAKED to apply.", msg);
    else
        NotifyBox(5000, "fsgui: %s", msg);
}


/* Test-only one-shot bake task.
 *
 * The normal trigger lives in the draw task, but this module's draw task runs at
 * priority 0x1e and the QEMU model never schedules it, so the bake path could
 * not be exercised at all there. A file-gated task at a normally-scheduled
 * priority lets one card cycle (or the model) prove recipe -> engine -> cube ->
 * blob -> SD without a key press. No such file on a normal card, so nothing runs.
 */
static void fsgui_bake_task(void *unused)
{
    char msg[64];
    int rc;
    (void)unused;
    msg[0] = 0;
    rc = fsgui_bake_wheel(msg, sizeof msg);
    fsgui_log_line("bake(task) rc=%d %s", rc, msg);
    FIO_RemoveFile("ML/SETTINGS/FSGUI_BAKE.RUN");
}

