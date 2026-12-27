/* fsgui_import.c - .cube and Lightroom .xmp files on the film shelf.
 *
 * They lie in ML/FILM/ next to the .BIN films. The first time one is applied it is
 * turned into a film, ML/FILM/IMPORT/<number>.BIN with a .REC beside it; after that
 * the film is used until the source file changes. The number is a hash of the
 * file name, because preset names are long and only 8.3 names are sure to work.
 */
#include "fsgui_internal.h"
#include "fsg_import.h"
#include "r8_blob.h"

#define IMPORT_DIR     "ML/FILM/IMPORT/"
#define IMPORT_VERSION 2u           /* raise it when the conversion changes */
#define BOUNCE         (32 * 1024)

static uint32_t hash(uint32_t h, const void *data, unsigned n)
{
    const unsigned char *p = data;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static const char *file_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

int fsgui_is_import(const char *path)
{
    return r8_has_ext_ci(path, ".CUBE") ? 1 : r8_has_ext_ci(path, ".XMP") ? 2 : 0;
}

uint32_t fsgui_import_id(const struct file_info *fi)
{
    uint32_t h = hash(2166136261u + IMPORT_VERSION, &fi->size, sizeof fi->size);
    h = hash(h, &fi->timestamp, sizeof fi->timestamp);
    h &= 0x7FFFFFFFu;               /* it is read back as an int */
    return h ? h : 1u;              /* 0 means "not made yet" */
}

/* The converted film (ext "BIN") or its recipe (ext "REC"). */
void fsgui_import_path(const char *path, const char *ext, char *out, int cap)
{
    const char *n = file_name(path);
    uint32_t h = 2166136261u;
    for (; *n; n++)
    {
        char c = (*n >= 'a' && *n <= 'z') ? (char)(*n - 32) : *n;   /* FAT ignores case */
        h = hash(h, &c, 1);
    }
    snprintf(out, (size_t)cap, IMPORT_DIR "%08x.%s", (unsigned)h, ext);
}

/* What the file asked for and the film does not have, for the screen. */
int fsgui_import_note(int idx, char *out, int cap)
{
    static const struct { int bit; const char *text; } parts[] = {
        { FSG_XMP_NO_DETAIL, "clarity/dehaze" }, { FSG_XMP_NO_GRAIN, "grain" },
        { FSG_XMP_NO_VIGNETTE, "vignette" },     { FSG_XMP_NO_LOCAL, "masks" },
        { FSG_XMP_NO_POINT, "point color" },     { FSG_XMP_NO_TINT, "WB shift" },
        { FSG_XMP_NO_AUTO, "auto tone" },        { FSG_XMP_NO_PROFILE, "its profile" },
    };
    int i, n = 0, skip = fsg_recs[idx].valid ? fsg_recs[idx].skip : 0;

    out[0] = '\0';
    for (i = 0; i < (int)(sizeof parts / sizeof parts[0]); i++)
    {
        if (!(skip & parts[i].bit)) continue;
        n += snprintf(out + n, (size_t)(cap - n), "%s%s", n ? ", " : "Left out: ", parts[i].text);
        if (n >= cap - 1) break;
    }
    return out[0] != '\0';
}

const char *fsgui_apply_error(int rc)
{
    switch (rc)
    {
    case FSGUI_IMP_NO_TEMPLATE: return "needs one normal film in ML/FILM";
    case FSGUI_IMP_BLOB:        return "colours outside what a film can hold";
    case FSGUI_IMP_WRITE:       return "can't write to the card";
    case FSGUI_IMP_READ:        return "can't read the file";
    case FSGUI_IMP_RECORDING:   return "stop recording first";
    default:                    return rc <= FSGUI_IMP_ERR ? fsg_import_error(FSGUI_IMP_ERR - rc) : 0;
    }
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

static int write_file(const char *path, const void *data, int n)
{
    FILE *f = FIO_CreateFile(path);
    int wrote;
    if (!f) return 0;
    wrote = FIO_WriteFile(f, data, (size_t)n);
    FIO_CloseFile(f);
    if (wrote == n) return 1;
    FIO_RemoveFile(path);
    return 0;
}

static int read_look(const char *path, int kind, uint8_t *cube, fsg_rec_t *rec)
{
    card_t card;
    fsg_src_t *src = malloc(sizeof *src);
    fsg_xmp_t *x = malloc(sizeof *x);
    int rc = FSGUI_IMP_ERR - FSG_IMP_E_MEM;

    memset(&card, 0, sizeof card);
    card.buf = fio_malloc(BOUNCE);
    if (!src || !x || !card.buf) goto done;
    memset(src, 0, sizeof *src);
    src->read = card_read;
    src->ctx = &card;

    card.f = FIO_OpenFile(path, O_RDONLY);
    if (!card.f) { rc = FSGUI_IMP_READ; goto done; }
    if (kind == 1)
        rc = fsg_cube_read(src, fsg_import_log_name(file_name(path)), cube);
    else
        rc = fsg_xmp_read(src, x);
    FIO_CloseFile(card.f);

    if (rc == FSG_IMP_OK && kind == 2)
    {
        rc = fsg_xmp_bake(x, cube, breathe);
        rec->skip = x->skipped | (x->look_missing ? FSG_XMP_NO_PROFILE : 0);
        if (x->temperature > 0.0f)
        {
            int k = ((int)x->temperature + FSG_WB_K_STEP / 2) / FSG_WB_K_STEP * FSG_WB_K_STEP;
            rec->wb_mode = FSG_WB_MODE_KELVIN;
            rec->wb_k = k < FSG_WB_K_MIN ? FSG_WB_K_MIN : k > FSG_WB_K_MAX ? FSG_WB_K_MAX : k;
        }
        fsg_xmp_free(x);
    }
    rc = (rc == FSG_IMP_OK) ? 0 : FSGUI_IMP_ERR - rc;
done:
    if (card.buf) fio_free(card.buf);
    free(src);
    free(x);
    return rc;
}

/* Make the film of shelf entry idx if it is not there yet. 0 = ready. */
int fsgui_import_film(int idx)
{
    char path[64];
    const char *src = fsg_paths[idx];
    fsg_rec_t *rec = &fsg_recs[idx];
    uint8_t *cube, *tpl;
    uint32_t size = 0;
    int rc;

    fsgui_import_path(src, "BIN", path, sizeof path);
    if (rec->src && FIO_GetFileSize(path, &size) == 0 && size == FSGUI_FULL_MAX) return 0;
    if (RECORDING) return FSGUI_IMP_RECORDING;

    bmp_fill(COLOR_BLACK, 0, 440, 720, 40);
    bmp_printf(FONT_MED, 20, 446, "Converting %s ...", fsg_names[idx]);

    cube = malloc(FSG_IMP_SIZE);
    tpl = fio_malloc(FSGUI_FULL_MAX);
    if (!cube || !tpl) rc = FSGUI_IMP_ERR - FSG_IMP_E_MEM;
    else if (!fsgui_load_template(tpl)) rc = FSGUI_IMP_NO_TEMPLATE;
    else rc = read_look(src, fsgui_is_import(src), cube, rec);

    if (rc == 0)
    {
        r8_blob_keys_from_rom();
        if (r8_blob_build(tpl, tpl, fsg_names[idx], cube) != 0) rc = FSGUI_IMP_BLOB;
    }
    if (rc == 0)
    {
        FIO_CreateDirectory("ML/FILM/IMPORT");
        if (!write_file(path, tpl, (int)FSGUI_FULL_MAX)) rc = FSGUI_IMP_WRITE;
    }
    if (rc == 0)
    {
        /* The recipe marks the film as made, so it is written last. */
        rec->src = rec->src_now;
        if (fsgui_write_rec(idx) != 0) { rec->src = 0; rc = FSGUI_IMP_WRITE; }
        fsgui_update_stock_meta();
    }
    fsgui_log_line("import %s -> %s rc=%d left_out=%x\n", src, path, rc, rec->skip);
    if (cube) free(cube);
    if (tpl) fio_free(tpl);
    return rc;
}
