/* looks.c - .cube LUTs and Lightroom .xmp presets as Picture Styles.
 *
 * The files lie in ML/LOOKS/ or in one folder below it. "Preset Looks" in the Film menu
 * lists them; SET turns one into a film file, ML/LOOKS/CACHE/<number>.BIN, and applies it.
 * After that the film file is used until the source changes. The number is a hash of the
 * path, because preset names are long and only 8.3 names are sure to work.
 *
 * Only the module fsgui writes to User Def 1 and keeps the user's own white balance; this
 * one calls it. Without fsgui the list says so and does nothing.
 */
#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <bmp.h>
#include <fio-ml.h>
#include <property.h>
#include <string.h>
#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_fio.h"
#include "look_read.h"

/* modules/fsgui/fsgui_storage.c */
extern WEAK_FUNC(ret_0) int fsgui_present(void);
extern WEAK_FUNC(ret_0) int fsgui_film_from_cube(const char *path, const char *name, const uint8_t *cube);
extern WEAK_FUNC(ret_0) int fsgui_apply_file(const char *path, const char *name, int kelvin);
extern WEAK_FUNC(ret_0) const char *fsgui_apply_error(int rc);
extern WEAK_FUNC(ret_0) const char *fsgui_live_name(void);
extern WEAK_FUNC(ret_0) uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                                       void *entry, void *arg, void **stack_mem);

#define LOOKS_DIR      "ML/LOOKS/"
#define CACHE_NAME     "CACHE"
#define CACHE_DIR      LOOKS_DIR CACHE_NAME "/"
#define LOOKS_VERSION  2u           /* raise it when the conversion changes */
#define FILM_SIZE      83036u
#define BOUNCE         (32 * 1024)
#define MAX_LOOKS      80           /* in one folder */
#define MAX_FOLDERS    24
#define NAME_CAP       35           /* what the menu shows */
#define E_RECORDING    (-30)        /* as in fsgui */
#define E_READ         (-3)
#define E_LOOK         (-100)       /* minus a LOOK_E_* */

typedef struct
{
    char     file[72];
    char     name[NAME_CAP];
    uint32_t id;                    /* changes with the file's size and date */
} look_t;

static look_t *looks;
static int     looks_n;
static int     looks_more;          /* files that did not fit */
static char    folders[MAX_FOLDERS][40];    /* [0] = ML/LOOKS itself */
static int     folders_n = 1;
static int     folder;
static volatile int busy;           /* 1 = reading the folder, 2 = making or applying a look */
static volatile int scanned;
static volatile int working = -1;   /* its row */
static volatile int failed = -1;
static char    fail_text[64];
static void   *task_stack;

static uint32_t hash(uint32_t h, const void *data, unsigned n)
{
    const unsigned char *p = data;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static int look_kind(const char *file)      /* 1 .cube, 2 .xmp, 0 neither */
{
    return r8_has_ext_ci(file, ".CUBE") ? 1 : r8_has_ext_ci(file, ".XMP") ? 2 : 0;
}

static uint32_t look_id(const struct file_info *fi)
{
    uint32_t h = hash(2166136261u + LOOKS_VERSION, &fi->size, sizeof fi->size);
    return hash(h, &fi->timestamp, sizeof fi->timestamp);
}

static void look_path(const look_t *l, char *out, int cap)
{
    if (folder) snprintf(out, (size_t)cap, LOOKS_DIR "%s/%s", folders[folder], l->file);
    else        snprintf(out, (size_t)cap, LOOKS_DIR "%s", l->file);
}

/* The film file (ext "BIN") or its note (ext "TXT"). */
static void cache_path(const look_t *l, const char *ext, char *out, int cap)
{
    char path[128];
    uint32_t h = 2166136261u;
    look_path(l, path, sizeof path);
    for (const char *n = path; *n; n++)
    {
        char c = (*n >= 'a' && *n <= 'z') ? (char)(*n - 32) : *n;   /* FAT ignores case */
        h = hash(h, &c, 1);
    }
    snprintf(out, (size_t)cap, CACHE_DIR "%08x.%s", (unsigned)h, ext);
}

/* ---- the list */

static int name_less(const char *a, const char *b)
{
    for (;; a++, b++)
    {
        int x = (*a >= 'a' && *a <= 'z') ? *a - 32 : (unsigned char)*a;
        int y = (*b >= 'a' && *b <= 'z') ? *b - 32 : (unsigned char)*b;
        if (x != y) return x < y;
        if (!x) return 0;
    }
}

/* The file name without its ending. A long one keeps both ends, where presets differ. */
static void look_name(char *out, const char *file)
{
    int len = (int)(strrchr(file, '.') - file), i;
    const int cap = NAME_CAP - 1;

    if (len <= cap)
        memcpy(out, file, (size_t)len);
    else
    {
        int tail = cap / 2 - 1, head = cap - tail - 2;
        memcpy(out, file, (size_t)head);
        memcpy(out + head, "..", 2);
        memcpy(out + head + 2, file + len - tail, (size_t)tail);
        len = cap;
    }
    out[len] = '\0';
    for (i = 0; i < len; i++)
        if (out[i] < 32 || out[i] > 126) out[i] = '_';
}

static void scan_folders(struct fio_file *file)
{
    struct fio_dirent *d = FIO_FindFirstEx(LOOKS_DIR, file);

    folders[0][0] = '\0';
    folders_n = 1;
    if (IS_ERROR(d)) return;
    do
    {
        struct file_info fi = convert_fio_file_info(file);
        if (!(fi.mode & ATTR_DIRECTORY) || !fi.name[0] || fi.name[0] == '.') continue;
        if (!strcmp(fi.name, CACHE_NAME) || strlen(fi.name) >= sizeof folders[0]) continue;
        if (folders_n < MAX_FOLDERS)
            snprintf(folders[folders_n++], sizeof folders[0], "%s", fi.name);
    }
    while (FIO_FindNextEx(d, file) == 0);
    FIO_FindClose(d);

    for (int i = 1; i < folders_n; i++)
        for (int j = i; j > 1 && name_less(folders[j], folders[j - 1]); j--)
        {
            char t[sizeof folders[0]];
            memcpy(t, folders[j], sizeof t);
            memcpy(folders[j], folders[j - 1], sizeof t);
            memcpy(folders[j - 1], t, sizeof t);
        }
}

static void scan_looks(struct fio_file *file)
{
    char dir[64];
    struct fio_dirent *d;

    looks_n = looks_more = 0;
    snprintf(dir, sizeof dir, folder ? LOOKS_DIR "%s/" : LOOKS_DIR, folders[folder]);
    d = FIO_FindFirstEx(dir, file);
    if (IS_ERROR(d)) return;
    do
    {
        struct file_info fi = convert_fio_file_info(file);
        look_t l;
        int at;

        if ((fi.mode & ATTR_DIRECTORY) || !fi.name[0] || fi.name[0] == '.') continue;
        if (!look_kind(fi.name)) continue;
        if (looks_n >= MAX_LOOKS || strlen(fi.name) >= sizeof l.file) { looks_more++; continue; }
        snprintf(l.file, sizeof l.file, "%s", fi.name);
        look_name(l.name, fi.name);
        l.id = look_id(&fi);
        for (at = looks_n; at > 0 && name_less(l.file, looks[at - 1].file); at--)
            looks[at] = looks[at - 1];
        looks[at] = l;
        looks_n++;
    }
    while (FIO_FindNextEx(d, file) == 0);
    FIO_FindClose(d);

    /* "Gold.cube" beside "Gold.xmp": the name also tells which one is on */
    for (int i = 1; i < looks_n; i++)
    {
        char *n = looks[i].name;
        if (strcmp(n, looks[i - 1].name)) continue;
        n[MIN((int)strlen(n), NAME_CAP - 7)] = '\0';
        snprintf(n + strlen(n), 7, "%s", look_kind(looks[i].file) == 1 ? " cube" : " xmp");
    }
}

static void scan_task(void *unused)
{
    struct fio_file *file = alloc_fio_file();
    (void)unused;

    if (file)
    {
        if (!scanned) scan_folders(file);
        scan_looks(file);
        if (!scanned)                       /* begin where there is something */
            while (!looks_n && folder < folders_n - 1)
            {
                folder++;
                scan_looks(file);
            }
        free(file);
    }
    failed = -1;
    scanned = 1;
    busy = 0;
}

static int run(void *entry, int what, void *arg)
{
    if (busy || RECORDING) return 0;
    busy = what;
    if (task_stack) { free(task_stack); task_stack = NULL; }
    if (task_create_own_stack("looks", 0x1e, 0x2000, entry, arg, &task_stack)) return 1;
    busy = 0;
    return 0;
}

/* ---- reading: the card fills a DMA-safe buffer, the reader gets copies */

typedef struct
{
    FILE    *f;
    uint8_t *buf;
    int      pos, len;
    int      calls;
} card_t;

static int card_read(void *ctx, void *out, int n)
{
    card_t *c = ctx;
    if (c->pos >= c->len)
    {
        c->pos = 0;
        c->len = FIO_ReadFile(c->f, c->buf, BOUNCE);
        if (c->len <= 0) { c->len = 0; return 0; }
        if (++c->calls % 4 == 0) msleep(10);    /* let the camera breathe */
    }
    if (n > c->len - c->pos) n = c->len - c->pos;
    memcpy(out, c->buf + c->pos, (size_t)n);
    c->pos += n;
    return n;
}

static void breathe(void) { msleep(10); }

typedef struct { int kelvin; int skipped; } extra_t;    /* what a film file can't hold */

static int read_look(const char *path, const char *file, uint8_t *cube, extra_t *ex)
{
    card_t card;
    look_src_t *src = malloc(sizeof *src);
    look_xmp_t *x = malloc(sizeof *x);
    int rc = E_LOOK - LOOK_E_MEM, kind = look_kind(file);

    memset(&card, 0, sizeof card);
    card.buf = fio_malloc(BOUNCE);
    if (!src || !x || !card.buf) goto done;
    memset(src, 0, sizeof *src);
    src->read = card_read;
    src->ctx = &card;

    card.f = FIO_OpenFile(path, O_RDONLY);
    if (!card.f) { rc = E_READ; goto done; }
    rc = (kind == 1) ? look_cube_read(src, look_log_name(file), cube) : look_xmp_read(src, x);
    FIO_CloseFile(card.f);

    /* the reader is done: give its buffers back before the work begins */
    fio_free(card.buf);
    card.buf = NULL;
    free(src);
    src = NULL;

    if (rc == LOOK_OK && kind == 2)
    {
        rc = look_xmp_bake(x, cube, breathe);
        ex->skipped = x->skipped | (x->look_missing ? LOOK_XMP_NO_PROFILE : 0);
        if (x->temperature > 0.0f)
            ex->kelvin = COERCE(((int)x->temperature + 50) / 100 * 100, 2500, 10000);
        look_xmp_free(x);
    }
    rc = (rc == LOOK_OK) ? 0 : E_LOOK - rc;
done:
    if (card.buf) fio_free(card.buf);
    free(src);
    free(x);
    return rc;
}

/* ---- the note beside a film file. It is written last, so it also says "ready". */

static int note_value(const char *text, const char *key)
{
    const char *p = strstr(text, key);
    int v = 0;
    if (!p) return 0;
    for (p += strlen(key); *p >= '0' && *p <= '9'; p++) v = v * 10 + (*p - '0');
    return v;
}

static int cache_ready(const look_t *l, extra_t *ex)
{
    char path[48], text[96], id[24];
    uint32_t size = 0;
    FILE *f;
    int n;

    cache_path(l, "BIN", path, sizeof path);
    if (FIO_GetFileSize(path, &size) != 0 || size != FILM_SIZE) return 0;
    cache_path(l, "TXT", path, sizeof path);
    f = FIO_OpenFile(path, O_RDONLY);
    if (!f) return 0;
    n = FIO_ReadFile(f, text, sizeof text - 1);
    FIO_CloseFile(f);
    if (n <= 0) return 0;
    text[n] = '\0';
    snprintf(id, sizeof id, "ID=%08x\n", (unsigned)l->id);
    if (strncmp(text, id, strlen(id))) return 0;
    ex->kelvin = note_value(text, "WB_K=");
    ex->skipped = note_value(text, "SKIP=");
    return 1;
}

static int cache_note(const look_t *l, const extra_t *ex)
{
    char path[48], text[96];
    int n, ok;
    FILE *f;

    n = snprintf(text, sizeof text, "ID=%08x\nWB_K=%d\nSKIP=%d\n", (unsigned)l->id, ex->kelvin, ex->skipped);
    cache_path(l, "TXT", path, sizeof path);
    f = FIO_CreateFile(path);
    if (!f) return -9;
    ok = FIO_WriteFile(f, text, (size_t)n) == n;
    FIO_CloseFile(f);
    if (!ok) FIO_RemoveFile(path);
    return ok ? 0 : -9;
}

static int make_film(const look_t *l, extra_t *ex)
{
    char src[128], path[48];
    uint8_t *cube = malloc(LOOK_SIZE);
    int rc;

    if (!cube) return E_LOOK - LOOK_E_MEM;
    look_path(l, src, sizeof src);
    rc = read_look(src, l->file, cube, ex);
    if (rc == 0)
    {
        cache_path(l, "TXT", path, sizeof path);
        FIO_RemoveFile(path);               /* the old film is not ready any more */
        FIO_CreateDirectory(LOOKS_DIR CACHE_NAME);
        cache_path(l, "BIN", path, sizeof path);
        rc = fsgui_film_from_cube(path, l->name, cube);
    }
    free(cube);
    return rc ? rc : cache_note(l, ex);
}

/* What the file asked for and a colour table does not have. */
static int left_out(int skipped, char *out, int cap)
{
    static const struct { int bit; const char *text; } parts[] = {
        { LOOK_XMP_NO_DETAIL, "clarity/dehaze" }, { LOOK_XMP_NO_GRAIN, "grain" },
        { LOOK_XMP_NO_VIGNETTE, "vignette" },     { LOOK_XMP_NO_LOCAL, "masks" },
        { LOOK_XMP_NO_POINT, "point color" },     { LOOK_XMP_NO_TINT, "WB shift" },
        { LOOK_XMP_NO_AUTO, "auto tone" },        { LOOK_XMP_NO_PROFILE, "its profile" },
    };
    int n = 0;

    out[0] = '\0';
    for (int i = 0; i < COUNT(parts) && n < cap - 1; i++)
        if (skipped & parts[i].bit)
            n += snprintf(out + n, (size_t)(cap - n), "%s%s", n ? ", " : "Left out: ", parts[i].text);
    return n > 0;
}

static void apply_task(void *arg)
{
    const look_t *l = &looks[(int)arg];
    extra_t ex = { 0, 0 };
    char path[48], note[96];
    int rc = 0;

    failed = -1;
    working = (int)arg;
    if (!cache_ready(l, &ex))
    {
        ex.kelvin = ex.skipped = 0;
        rc = make_film(l, &ex);
    }
    if (rc == 0 && RECORDING) rc = E_RECORDING;
    if (rc == 0)
    {
        cache_path(l, "BIN", path, sizeof path);
        rc = fsgui_apply_file(path, l->name, ex.kelvin);
    }
    working = -1;
    if (rc == 0)
    {
        int more = left_out(ex.skipped, note, sizeof note);
        gui_stop_menu();
        NotifyBox(more ? 4000 : 1500, "Look: %s%s%s", l->name, more ? "\n" : "", more ? note : "");
    }
    else
    {
        snprintf(fail_text, sizeof fail_text, "%s",
                 rc <= E_LOOK ? look_read_error(E_LOOK - rc) : fsgui_apply_error(rc));
        failed = (int)arg;
    }
    busy = 0;
}

/* ---- menu. The rows are ordinary menu entries; those past the last look are hidden. */

static struct menu_entry looks_rows[MAX_LOOKS + 2];
static char row_names[MAX_LOOKS][8];

static void show_rows(void)
{
    for (int i = 0; i < MAX_LOOKS; i++)
        looks_rows[i + 1].shidden = !(scanned && busy != 1 && i < looks_n);
}

static MENU_UPDATE_FUNC(folder_update)
{
    if (!scanned && !busy) run(scan_task, 1, 0);
    show_rows();
    MENU_SET_VALUE("%s", folder ? folders[folder] : "ML/LOOKS");
    MENU_SET_RINFO("%d", looks_n);
    if (!fsgui_present())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Turn on the module fsgui (Film Sim) first.");
    else if (RECORDING)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not while recording.");
    else if (busy == 1)
        MENU_SET_WARNING(MENU_WARN_INFO, "Reading the folder ...");
    else if (!looks_n)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Copy .cube or Lightroom .xmp files to ML/LOOKS.");
    else if (looks_more)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "%d more files: use folders of up to %d.", looks_more, MAX_LOOKS);
}

static MENU_SELECT_FUNC(folder_select)
{
    if (busy || !scanned) return;
    folder = MOD(folder + (delta < 0 ? -1 : 1), folders_n);
    run(scan_task, 1, 0);
}

static MENU_UPDATE_FUNC(look_update)
{
    int i = (int)entry->priv;
    const char *live;

    if (busy == 1 || i >= looks_n) return;
    live = fsgui_present() ? fsgui_live_name() : "";
    MENU_SET_NAME("%s", looks[i].name);
    MENU_SET_VALUE("%s", i == working ? "WAIT..." : i == failed ? "FAILED"
                       : !strcmp(live, looks[i].name) ? "ON" : "");
    MENU_SET_RINFO("%s", look_kind(looks[i].file) == 1 ? "cube" : "xmp");
    MENU_SET_ENABLED(!strcmp(live, looks[i].name));
    if (!fsgui_present())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Turn on the module fsgui (Film Sim) first.");
    else if (i == working)
        MENU_SET_WARNING(MENU_WARN_INFO, "The first time takes a few seconds.");
    else if (i == failed)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Not applied: %s.", fail_text);
}

static MENU_SELECT_FUNC(look_select)
{
    int i = (int)priv;
    if (delta < 0 || i >= looks_n || !fsgui_present()) return;
    run(apply_task, 2, (void *)i);
}

static struct menu_entry looks_menu[] =
{
    {
        .name     = "Preset Looks",
        .select   = menu_open_submenu,
        .children = looks_rows,
        .submenu_width = 710,
        .help     = "Lightroom presets (.xmp) and .cube LUTs from ML/LOOKS as a Picture Style.",
        .help2    = "\"No Film\" in this menu brings your own look back.",
    },
};

static unsigned int looks_init(void)
{
    looks = malloc(MAX_LOOKS * sizeof *looks);
    if (!looks) return 1;

    looks_rows[0].name = "Folder";
    looks_rows[0].select = folder_select;
    looks_rows[0].update = folder_update;
    looks_rows[0].icon_type = IT_DICE;
    looks_rows[0].help = "Folders inside ML/LOOKS, one level.";
    for (int i = 0; i < MAX_LOOKS; i++)
    {
        struct menu_entry *e = &looks_rows[i + 1];
        snprintf(row_names[i], sizeof row_names[i], "Look %d", i + 1);
        e->name = row_names[i];             /* shown is the look's own name */
        e->priv = (void *)i;
        e->select = look_select;
        e->update = look_update;
        e->icon_type = IT_ACTION;
        e->shidden = 1;
        e->help = "SET: make this look the picture's colour (LiveView, JPEG, video).";
    }
    looks_rows[MAX_LOOKS + 1].priv = MENU_EOL_PRIV;
    menu_add("Film", looks_menu, COUNT(looks_menu));
    return 0;
}

static unsigned int looks_deinit(void)
{
    for (int i = 0; i < 100 && busy; i++) msleep(50);
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(looks_init)
    MODULE_DEINIT(looks_deinit)
MODULE_INFO_END()
