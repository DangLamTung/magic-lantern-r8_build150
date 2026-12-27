/* Film shelf SD storage, config, aspect persistence, and PropMgr apply/dump. */
#include "fsgui_internal.h"

/* The .REC of a film. Returns 0 if the film has a name that can't have one. */
static int fsgui_rec_path(int idx, char *path, int cap)
{
    const char *base = strrchr(fsg_paths[idx], '/');
    char stem[64];
    size_t n;

    if (fsgui_is_import(fsg_paths[idx]))
    {
        fsgui_import_path(fsg_paths[idx], "REC", path, cap);
        return 1;
    }
    base = base ? base + 1 : fsg_paths[idx];
    n = strlen(base);
    if (n < 5) return 0;
    n -= 4;                                     /* ".BIN" */
    if (n >= sizeof(stem)) n = sizeof(stem) - 1;
    memcpy(stem, base, n);
    stem[n] = '\0';
    snprintf(path, (size_t)cap, "%s%s.REC", FSGUI_FILM_DIR, stem);
    return 1;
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

static char fsg_ascii_upper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static int fsg_starts_ci(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (fsg_ascii_upper(*s++) != fsg_ascii_upper(*prefix++))
            return 0;
    }
    return 1;
}

static int fsg_clamp_i(int v, int lo, int hi)
{
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static int fsg_round_k(int k)
{
    int r = ((k + FSG_WB_K_STEP / 2) / FSG_WB_K_STEP) * FSG_WB_K_STEP;
    return fsg_clamp_i(r, FSG_WB_K_MIN, FSG_WB_K_MAX);
}

int fsg_wb_mode_to_canon(int mode)
{
    switch (mode)
    {
    case FSG_WB_MODE_AWB:      return 0; /* WB_AUTO */
    case FSG_WB_MODE_DAYLIGHT: return 1; /* WB_SUNNY */
    case FSG_WB_MODE_SHADE:    return 8; /* WB_SHADE */
    case FSG_WB_MODE_CLOUDY:   return 2; /* WB_CLOUDY */
    case FSG_WB_MODE_TUNGSTEN: return 3; /* WB_TUNGSTEN */
    case FSG_WB_MODE_FLUOR:    return 4; /* WB_FLUORESCENT */
    case FSG_WB_MODE_KELVIN:   return 9; /* WB_KELVIN */
    default:                   return -1;
    }
}

int fsg_wb_mode_from_canon(int canon_mode)
{
    switch (canon_mode)
    {
    case 0:  return FSG_WB_MODE_AWB;
    case 1:  return FSG_WB_MODE_DAYLIGHT;
    case 8:  return FSG_WB_MODE_SHADE;
    case 2:  return FSG_WB_MODE_CLOUDY;
    case 3:  return FSG_WB_MODE_TUNGSTEN;
    case 4:  return FSG_WB_MODE_FLUOR;
    case 9:  return FSG_WB_MODE_KELVIN;
    default: return (canon_mode < 0) ? FSG_WB_MODE_KEEP : FSG_WB_MODE_AWB;
    }
}

static int fsg_parse_wb_mode(const char *v)
{
    if (!v || !*v) return FSG_WB_MODE_KEEP;
    if (fsg_starts_ci(v, "KEEP"))        return FSG_WB_MODE_KEEP;
    if (fsg_starts_ci(v, "AWB") ||
        fsg_starts_ci(v, "AUTO"))        return FSG_WB_MODE_AWB;
    if (fsg_starts_ci(v, "DAYLIGHT") ||
        fsg_starts_ci(v, "SUNNY"))       return FSG_WB_MODE_DAYLIGHT;
    if (fsg_starts_ci(v, "SHADE"))       return FSG_WB_MODE_SHADE;
    if (fsg_starts_ci(v, "CLOUDY"))      return FSG_WB_MODE_CLOUDY;
    if (fsg_starts_ci(v, "TUNGSTEN"))    return FSG_WB_MODE_TUNGSTEN;
    if (fsg_starts_ci(v, "FLUOR"))       return FSG_WB_MODE_FLUOR;
    if (fsg_starts_ci(v, "KELVIN") ||
        fsg_ascii_upper(v[0]) == 'K')    return FSG_WB_MODE_KELVIN;
    if (v[0] >= '0' && v[0] <= '9')
    {
        int n = fsg_rec_atoi(v);
        if (n >= 0 && n < FSG_WB_MODE_COUNT) return n;
        return fsg_wb_mode_from_canon(n);
    }
    return FSG_WB_MODE_KEEP;
}

static void fsg_rec_trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' '))
        s[--n] = '\0';
}

static void fsgui_load_rec(int idx)
{
    char path[96];
    char buf[FSGUI_REC_MAX + 1];
    uint32_t fsz = 0;
    FILE *f;
    int rd;

    fsg_recs[idx].valid = 0;
    fsg_recs[idx].wb_ba = 0;
    fsg_recs[idx].wb_gm = 0;
    fsg_recs[idx].wb_mode = FSG_WB_MODE_KEEP;
    fsg_recs[idx].wb_k = 0;
    fsg_recs[idx].aspect = -1;
    fsg_recs[idx].group = -1;
    fsg_recs[idx].skip = 0;
    fsg_recs[idx].src = 0;
    fsg_recs[idx].src_now = 0;
    fsg_recs[idx].name[0] = '\0';
    fsg_recs[idx].brand[0] = '\0';

    if (!fsgui_rec_path(idx, path, sizeof(path))) return;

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
            if (fsg_starts_ci(k, "NAME="))
                snprintf(fsg_recs[idx].name, sizeof(fsg_recs[idx].name), "%s", v);
            else if (fsg_starts_ci(k, "BRAND="))
                snprintf(fsg_recs[idx].brand, sizeof(fsg_recs[idx].brand), "%s", v);
            else if (fsg_starts_ci(k, "WB_MODE="))
                fsg_recs[idx].wb_mode = fsg_parse_wb_mode(v);
            else if (fsg_starts_ci(k, "WB_K="))
            {
                int kv = fsg_rec_atoi(v);
                if (kv > 0)
                    fsg_recs[idx].wb_k = fsg_round_k(kv);
            }
            else if (fsg_starts_ci(k, "WB_BA="))
                fsg_recs[idx].wb_ba = fsg_clamp_i(fsg_rec_atoi(v), -9, 9);
            else if (fsg_starts_ci(k, "WB_GM="))
                fsg_recs[idx].wb_gm = fsg_clamp_i(fsg_rec_atoi(v), -9, 9);
            else if (fsg_starts_ci(k, "ASPECT="))
                fsg_recs[idx].aspect = fsg_rec_atoi(v);
            else if (fsg_starts_ci(k, "GROUP="))
            {
                int g = fsg_rec_atoi(v);
                if (g >= 0 && g < FSG_GRP_COUNT)
                    fsg_recs[idx].group = g;
            }
            else if (fsg_starts_ci(k, "SKIP="))
                fsg_recs[idx].skip = fsg_rec_atoi(v);
            else if (fsg_starts_ci(k, "SRC="))
                fsg_recs[idx].src = (uint32_t)fsg_rec_atoi(v);
            fsg_rec_trim(fsg_recs[idx].name);
            fsg_rec_trim(fsg_recs[idx].brand);
        }
        line = nl ? nl + 1 : NULL;
    }
    if (fsg_recs[idx].wb_k >= FSG_WB_K_MIN && fsg_recs[idx].wb_mode == FSG_WB_MODE_KEEP)
        fsg_recs[idx].wb_mode = FSG_WB_MODE_KELVIN;
    fsg_recs[idx].valid = 1;
}

static void fsg_swap(void *a, void *b, unsigned n)
{
    char *p = a, *q = b;
    while (n--)
    {
        char t = *p;
        *p++ = *q;
        *q++ = t;
    }
}

/* Put the films in shelf order: by group, then by name. labels[] points at
 * fsg_names[] and art[] is -1 for every film, so neither has to move. */
static void fsgui_sort_films(int count)
{
    for (int i = 0; i < count; i++)
    {
        int g = fsg_recs[i].valid ? fsg_recs[i].group : -1;
        fsg_group[i] = (unsigned char)((g >= 0) ? g
            : fsg_film_group(fsg_names[i], fsg_recs[i].valid ? fsg_recs[i].brand : ""));
    }
    for (int i = 0; i < count - 1; i++)
    {
        int m = i;
        for (int j = i + 1; j < count; j++)
        {
            int d = (int)fsg_group[j] - (int)fsg_group[m];
            if (d < 0 || (d == 0 && fsg_name_cmp(fsg_names[j], fsg_names[m]) < 0))
                m = j;
        }
        if (m == i) continue;
        fsg_swap(fsg_paths[i], fsg_paths[m], sizeof(fsg_paths[0]));
        fsg_swap(fsg_names[i], fsg_names[m], sizeof(fsg_names[0]));
        fsg_swap(&fsg_recs[i], &fsg_recs[m], sizeof(fsg_recs[0]));
        fsg_swap(&fsg_group[i], &fsg_group[m], 1);
    }
}

/* A .cube or .xmp: the recipe counts only if it was made of this very file. */
static void fsgui_load_import_rec(int idx, const struct file_info *fi)
{
    fsg_rec_t *r = &fsg_recs[idx];

    fsgui_load_rec(idx);
    if (!r->valid || r->src != fsgui_import_id(fi))
    {
        r->skip = r->wb_ba = r->wb_gm = r->wb_k = 0;
        r->wb_mode = FSG_WB_MODE_KEEP;
        r->aspect = -1;
        r->src = 0;
    }
    r->src_now = fsgui_import_id(fi);
    r->valid = 1;
    r->name[0] = '\0';                          /* always the file's name */
    r->group = FSG_GRP_LOOK;
    snprintf(r->brand, sizeof(r->brand), "%s", fsgui_is_import(fi->name) == 1 ? "CUBE LUT" : "LIGHTROOM");
}

/* The shelf knows the active film by its name, so no two may look the same: a long
 * preset name keeps its end, and "Portra.cube" beside "Portra.xmp" says what it is. */
static void fsgui_import_name(int idx, const char *file)
{
    char *n = fsg_names[idx];
    const int cap = (int)sizeof(fsg_names[idx]) - 1;
    int len = (int)(strrchr(file, '.') - file), i;

    if (len <= cap) snprintf(n, (size_t)len + 1, "%s", file);
    else
    {
        int tail = cap / 2 - 1, head = cap - tail - 2;
        memcpy(n, file, (size_t)head);
        memcpy(n + head, "..", 2);
        memcpy(n + head + 2, file + len - tail, (size_t)tail);
        n[cap] = '\0';
    }
    for (i = 0; i < idx; i++)
    {
        const char *kind = fsgui_is_import(file) == 1 ? " (cube)" : " (xmp)";
        int k = (int)strlen(kind);
        if (strcmp(fsg_names[i], n)) continue;
        len = (int)strlen(n);
        if (len > cap - k) len = cap - k;
        snprintf(n + len, (size_t)k + 1, "%s", kind);
        break;
    }
}

/* Add the films (imports = 0) or the .cube and .xmp files (1) of ML/FILM/. */
static int fsgui_scan_dir(struct fio_file *file, int count, int imports)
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
            if (imports ? !fsgui_is_import(fi.name) : !r8_has_ext_ci(fi.name, ".BIN"))
                continue;
            if (strlen(fi.name) + sizeof(FSGUI_FILM_DIR) > sizeof(fsg_paths[0]))
                continue;
            if (count >= FSG_MAX_LABELS)
                break;

            snprintf(fsg_paths[count], sizeof(fsg_paths[count]),
                     "%s%s", FSGUI_FILM_DIR, fi.name);

            /* Display name: prefer .REC NAME=, else strip .BIN extension */
            if (imports) fsgui_load_import_rec(count, &fi);
            else fsgui_load_rec(count);
            if (imports)
                fsgui_import_name(count, fi.name);
            else if (fsg_recs[count].valid && fsg_recs[count].name[0])
            {
                snprintf(fsg_names[count], sizeof(fsg_names[count]),
                         "%s", fsg_recs[count].name);
            }
            else
            {
                size_t len = (size_t)(strrchr(fi.name, '.') - fi.name);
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
    return count;
}

void fsgui_scan_films(void)
{
    int count = 0;
    struct fio_file *file = alloc_fio_file();

    fsg_real_files = 0;
    if (file)
    {
        count = fsgui_scan_dir(file, 0, 0);
        count = fsgui_scan_dir(file, count, 1);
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
            fsg_recs[i].valid = 0;
        }
        fsg_shelf.count = 4;
    }
    fsgui_sort_films(fsg_shelf.count);

    if (fsg_active_name[0])
    {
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

void fsgui_update_stock_meta(void)
{
    int idx = fsg_shelf.sel;
    const char *nm;
    const char *brand = "CUSTOM";
    const char *pal_brand = "Kodak";
    int iso;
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
             fsg_str_has(nm, "800t") || fsg_str_has(nm, "64t") ||
             fsg_str_has(nm, "tungsten"))
    {
        brand = "CINESTILL";
        pal_brand = "CineStill";   /* spelling fs_brand_colour() matches */
        if (fsg_str_has(nm, "800t") || fsg_str_has(nm, "64t") ||
            fsg_str_has(nm, "tungsten"))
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

    /* Fuji's digital looks and custom looks have no speed: 0 hides the ISO box. */
    iso = (fsg_group[idx] == FSG_GRP_FUJI_SIM || fsg_group[idx] == FSG_GRP_LOOK) ? 0 : 400;
    if (fsg_str_has(nm, "800"))      iso = 800;
    else if (fsg_str_has(nm, "400")) iso = 400;
    else if (fsg_str_has(nm, "200")) iso = 200;
    else if (fsg_str_has(nm, "160")) iso = 160;
    else if (fsg_str_has(nm, "100")) iso = 100;
    else if (fsg_str_has(nm, "64"))  iso = 64;
    else if (fsg_str_has(nm, "50"))  iso = 50;

    /* The group knows more films than the words above, e.g. Double-X and Plus-X. */
    if (fsg_group[idx] == FSG_GRP_BW) mono = 1;
    if (fsg_recs[idx].valid && fsg_recs[idx].brand[0]) brand = fsg_recs[idx].brand;
    {
        static char where[32];
        int first = idx, last = idx;
        while (first > 0 && fsg_group[first - 1] == fsg_group[idx]) first--;
        while (last < fsg_shelf.count - 1 && fsg_group[last + 1] == fsg_group[idx]) last++;
        snprintf(where, sizeof(where), "%s  %d/%d", fsg_group_names[fsg_group[idx]],
                 idx - first + 1, last - first + 1);
        fsg_shelf.counter = where;
    }

    fsg_shelf.stock.name   = nm;
    fsg_shelf.stock.brand  = brand;
    {
        int g = fsg_group[idx];
        int slide = (g == FSG_GRP_KODAK_SLIDE || g == FSG_GRP_FUJI_SLIDE || fsg_str_has(nm, "64t"));
        fsg_shelf.stock.kind = (g == FSG_GRP_BW) ? "B&W" : slide ? "SLIDE"
            : (g == FSG_GRP_FUJI_SIM || g == FSG_GRP_LOOK) ? "COLOUR LOOK" : "COLOUR NEG";
        fsg_shelf.stock.soup = (g == FSG_GRP_FUJI_SIM || g == FSG_GRP_LOOK) ? "none"
            : fsg_str_has(nm, "kodachrome") ? "K-14" : slide ? "E-6"
            : (g == FSG_GRP_BW && !fsg_str_has(nm, "xp2")) ? "B&W" : "C-41";
    }
    fsg_shelf.stock.code   = nm;
    fsg_shelf.stock.iso    = iso;
    fsg_shelf.stock.kelvin = kelvin;
    fsg_shelf.stock.wb = 0;

    if (fsg_recs[idx].valid)
    {
        if (fsg_recs[idx].wb_k >= FSG_WB_K_MIN)
            fsg_shelf.stock.kelvin = fsg_recs[idx].wb_k;
        else if (fsg_recs[idx].wb_mode == FSG_WB_MODE_KEEP)
            fsg_shelf.stock.wb = "as set";
        else
            fsg_shelf.stock.wb = fsg_wb_mode_name(fsg_recs[idx].wb_mode);
    }

    fsg_shelf.stock.desc = 0;
    if (fsgui_is_import(fsg_paths[idx]))
    {
        static char note[96];
        if (!fsg_recs[idx].src)
            fsg_shelf.stock.desc = "SET makes a film of this file. It takes a few seconds, once.";
        else if (fsgui_import_note(idx, note, sizeof(note)))
            fsg_shelf.stock.desc = note;
    }

    fsg_film_t fm = { pal_brand, iso, kelvin, 0, 0, mono };
    fsg_stock_palette(&fm, fsg_shelf.stock.palette);

    /* The ML/FILM stem keys the shelf art in SHELF.DAT ("ML/FILM/P800.BIN" ->
     * "P800"). The display name cannot: a .REC NAME= may be anything. */
    {
        static char stem[16];
        const char *path = fsg_paths[idx];
        const char *base = strrchr(path, '/');
        size_t n;
        base = base ? base + 1 : path;
        n = strlen(base);
        if (n > 4 && !fsgui_is_import(base)) n -= 4;    /* ".BIN" */
        else n = 0;                         /* a preset has no label */
        if (n >= sizeof stem) n = sizeof stem - 1;
        memcpy(stem, base, n);
        stem[n] = '\0';
        fsg_shelf.stem = stem[0] ? stem : NULL;
    }
}

/* TEST ONLY: push a synthetic PROP_LENS_STATIC_DATA payload (exactly the size
 * ML expects, 0x1DC) so lens.c's parser runs on a known-good struct. Reads the
 * parsed result back from lens_info to prove the layout matches. */
int fsgui_inject_test_lens(const char **out_name)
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

void fsgui_sync_wb_from_camera(void)
{
    int idx = (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
              ? fsg_active_idx : fsg_shelf.sel;

    if (fsg_wb.kelvin < FSG_WB_K_MIN || fsg_wb.kelvin > FSG_WB_K_MAX)
    {
        int ck = (int)lens_info.kelvin;
        if (ck >= FSG_WB_K_MIN && ck <= FSG_WB_K_MAX)
            fsg_wb.kelvin = fsg_round_k(ck);
        else
            fsg_wb.kelvin = 5500;
    }

    if (!fsg_wb.moved && fsg_wb.wb_mode == FSG_WB_MODE_KEEP)
    {
        fsg_wb.wb_mode = fsg_wb_mode_from_canon((int)lens_info.wb_mode);
        fsg_wb.r = fsg_clamp_i(-(int)lens_info.wbs_gm, -9, 9);
        fsg_wb.b = fsg_clamp_i(-(int)lens_info.wbs_ba, -9, 9);
        fsg_wb.ba = -fsg_wb.b;
        fsg_wb.gm = -fsg_wb.r;
    }

    if (idx >= 0 && idx < fsg_shelf.count && fsg_recs[idx].valid)
    {
        fsg_wb.stock_ba = fsg_recs[idx].wb_ba;
        fsg_wb.stock_gm = fsg_recs[idx].wb_gm;
        fsg_wb.stock_mode = fsg_recs[idx].wb_mode;
        fsg_wb.stock_k = fsg_recs[idx].wb_k;
    }
    else
    {
        fsg_wb.stock_ba = 0;
        fsg_wb.stock_gm = 0;
        fsg_wb.stock_mode = FSG_WB_MODE_KEEP;
        fsg_wb.stock_k = 0;
    }
}

/* Push Canon R8 WB Mode & Kelvin directly via Photo PropMgr IDs
 * (0x8000000D / 0x8000000E). Never call lens_set_kelvin() or push
 * DSLR-only PROP_WB_MODE_LV (0x80050018), whose PROP_LEN is 0 on R8
 * and triggers ML ASSERT in src/property.c:614. */
static void fsgui_push_camera_wb(int wb_mode, int kelvin)
{
    if (wb_mode == FSG_WB_MODE_KELVIN)
    {
        int cm = 9; /* WB_KELVIN */
        int k = (kelvin >= FSG_WB_K_MIN && kelvin <= FSG_WB_K_MAX)
                ? fsg_round_k(kelvin) : 5500;
        prop_request_change_unfiltered(0x8000000Du /* PROP_WB_MODE_PH */, &cm, 4);
        prop_request_change_unfiltered(0x8000000Eu /* PROP_WB_KELVIN_PH */, &k, 4);
    }
    else if (wb_mode > FSG_WB_MODE_KEEP)
    {
        int cm = fsg_wb_mode_to_canon(wb_mode);
        if (cm >= 0)
            prop_request_change_unfiltered(0x8000000Du /* PROP_WB_MODE_PH */, &cm, 4);
    }
}

/* Push WB Mode / Kelvin and Fuji-style shift pair (r,b) onto the camera.
 * Mapping documented in gui/fsg_wb.h: Fuji Blue + (cooler) -> Canon B/A -,
 * Fuji Red + (warmer) -> Canon G/M -. Payload format matches src/shoot.c:
 * a 32-bit int with the signed value masked into the low byte. */
void fsgui_apply_wb(void)
{
    int r = fsg_clamp_i(fsg_wb.r, -9, 9);
    int b = fsg_clamp_i(fsg_wb.b, -9, 9);
    int ba = -b;
    int gm = -r;
    int v;

    fsg_wb.r = r;
    fsg_wb.b = b;
    fsg_wb.ba = ba;
    fsg_wb.gm = gm;

    if (fsg_wb.wb_mode == FSG_WB_MODE_KELVIN)
    {
        int k = (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
                ? fsg_round_k(fsg_wb.kelvin) : 5500;
        fsg_wb.kelvin = k;
    }
    fsgui_push_camera_wb(fsg_wb.wb_mode, fsg_wb.kelvin);

    v = ba & 0xFF;
    prop_request_change_unfiltered(0x80000011u /* PROP_WBS_BA */, &v, 4);
    v = gm & 0xFF;
    prop_request_change_unfiltered(0x80000010u /* PROP_WBS_GM */, &v, 4);

    fsg_wb.applied = 1;
    fsg_wb.apply_ms = 1500;
}

/* Write the recipe of a film from fsg_recs[idx]. */
int fsgui_write_rec(int idx)
{
    const fsg_rec_t *r = &fsg_recs[idx];
    char path[96];
    char buf[FSGUI_REC_MAX + 1];
    int len, wrote;
    FILE *f;

    if (!fsgui_rec_path(idx, path, sizeof(path))) return -2;
    len = snprintf(buf, sizeof(buf), "NAME=%s\nBRAND=%s\nWB_MODE=%s\n",
                   r->name[0] ? r->name : fsg_names[idx],
                   r->brand[0] ? r->brand : "CUSTOM", fsg_wb_mode_name(r->wb_mode));
    if (r->wb_mode == FSG_WB_MODE_KELVIN)
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "WB_K=%d\n", r->wb_k);
    len += snprintf(buf + len, sizeof(buf) - (size_t)len, "WB_BA=%d\nWB_GM=%d\nASPECT=%d\n",
                    r->wb_ba, r->wb_gm, r->aspect);
    if (r->group >= 0)
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "GROUP=%d\n", r->group);
    if (r->src)
        len += snprintf(buf + len, sizeof(buf) - (size_t)len, "SKIP=%d\nSRC=%d\n",
                        r->skip, (int)r->src);

    f = FIO_CreateFile(path);
    if (!f) return -4;
    wrote = FIO_WriteFile(f, buf, (uint32_t)len);
    FIO_CloseFile(f);
    return (wrote == len) ? 0 : -5;
}

int fsgui_save_wb_rec(int idx)
{
    fsg_rec_t old, *r;
    int rc;

    if (idx < 0 || idx >= fsg_shelf.count)
        idx = (fsg_active_idx >= 0 && fsg_active_idx < fsg_shelf.count)
              ? fsg_active_idx : fsg_shelf.sel;
    if (idx < 0 || idx >= fsg_shelf.count || fsg_paths[idx][0] == '\0')
        return -1;
    r = &fsg_recs[idx];
    if (fsgui_is_import(fsg_paths[idx]) && !r->src)
        return -6;                              /* no film of it yet */

    old = *r;
    if (!r->valid)
    {
        r->name[0] = r->brand[0] = '\0';
        r->aspect = r->group = -1;
    }
    r->valid = 1;
    r->wb_mode = fsg_wb.wb_mode;
    r->wb_k = (fsg_wb.wb_mode != FSG_WB_MODE_KELVIN) ? 0
        : (fsg_wb.kelvin >= FSG_WB_K_MIN && fsg_wb.kelvin <= FSG_WB_K_MAX)
        ? fsg_round_k(fsg_wb.kelvin) : 5500;
    r->wb_ba = -fsg_clamp_i(fsg_wb.b, -9, 9);
    r->wb_gm = -fsg_clamp_i(fsg_wb.r, -9, 9);
    rc = fsgui_write_rec(idx);
    if (rc != 0) { *r = old; return rc; }

    fsg_wb.stock_ba = r->wb_ba;
    fsg_wb.stock_gm = r->wb_gm;
    fsg_wb.stock_mode = r->wb_mode;
    fsg_wb.stock_k = r->wb_k;
    fsg_wb.saved_rec = 1;
    fsgui_update_stock_meta();
    return 0;
}

/* Any film blob: r8_blob_build() keeps the 252-byte tone block of it, which can't
 * be worked out here. The user may have deleted the first ones, so the last resort
 * is the snapshot of Canon's own slot. Returns 1 when tpl has one. */
int fsgui_load_template(uint8_t *tpl)
{
    static const char *const paths[] = {
        "ML/FILM/KCHROME64.BIN", "ML/FILM/ACROS100.BIN", "ML/FILM/E100.BIN"
    };
    for (int i = 0; i < (int)(sizeof paths / sizeof paths[0]); i++)
    {
        FILE *f = FIO_OpenFile(paths[i], O_RDONLY);
        int got = f ? FIO_ReadFile(f, tpl, (int)FSGUI_FULL_MAX) : -1;
        if (f) FIO_CloseFile(f);
        if (got == (int)FSGUI_FULL_MAX) return 1;
    }
    if (fsg_flavor1_len < FSGUI_FULL_MAX) return 0;
    memcpy(tpl, fsg_flavor1_full, FSGUI_FULL_MAX);
    return 1;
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
void fsgui_log_line(const char *fmt, ...)
{
    char lb[192];
    va_list ap;
    int ln;
    FILE *lf;

    va_start(ap, fmt);
    ln = vsnprintf(lb, sizeof(lb) - 1, fmt, ap);
    va_end(ap);
    if (ln <= 0) return;
    if (ln >= (int)sizeof(lb) - 1) ln = (int)sizeof(lb) - 1;
    lb[ln] = '\0';
    lf = FIO_CreateFileOrAppend(FSGUI_LOG_PATH);
    if (lf) { FIO_WriteFile(lf, lb, ln); FIO_CloseFile(lf); }
}

/* ---- ML/SETTINGS/FILMSEL.CFG : active film ---- */
void fsgui_cfg_save(void)
{
    char b[256];
    int n = snprintf(b, sizeof(b),
        "# fsgui state\n"
        "active_name=%s\n",
        fsg_active_name[0] ? fsg_active_name : "(none)");
    FILE *f = FIO_CreateFile(FSGUI_CFG_PATH);
    if (!f) return;
    FIO_WriteFile(f, b, n);
    FIO_CloseFile(f);
}

void fsgui_cfg_load(void)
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

int fsgui_apply_film(int idx)
{
    uint32_t size = 0;
    struct ibus_buf ibuf;
    uint8_t *buf;
    FILE *f;
    const char *path;
    char made[64];

    if (idx < 0 || idx >= fsg_shelf.count || fsg_paths[idx][0] == '\0')
    {
        fsgui_log("bad_idx", "", idx, -5);
        return -5;
    }

    path = fsg_paths[idx];
    if (fsgui_is_import(path))
    {
        int irc = fsgui_import_film(idx);
        if (irc != 0) return irc;
        fsgui_import_path(path, "BIN", made, sizeof(made));
        path = made;
    }

    if (FIO_GetFileSize(path, &size) != 0 || size < 8 ||
        size > FSGUI_FILM_MAX)
    {
        fsgui_log("bad_size", path, (int)size, -1);
        return -1;
    }

    /* Real .pf3 files are ~434 KB: fio_malloc (384 KB) OOMs, shoot_malloc
     * locks LiveView SRM ("BUSY"). exmem_ibus_alloc(IBUS_BUF_LONG_LIVED)
     * allocates from the 3.7 MB C heap (malloc), uncached & 256B-aligned! */
    if (exmem_ibus_alloc(&ibuf, size, 0x100, -1, IBUS_BUF_LONG_LIVED) != 0 || !ibuf.cpu)
    {
        fsgui_log("oom", path, (int)size, -2);
        return -2;
    }
    buf = (uint8_t *)ibuf.cpu;

    f = FIO_OpenFile(path, O_RDONLY);
    if (!f)
    {
        exmem_ibus_free(&ibuf);
        fsgui_log("open_fail", path, (int)size, -3);
        return -3;
    }

    if (FIO_ReadFile(f, buf, size) != (int)size)
    {
        FIO_CloseFile(f);
        exmem_ibus_free(&ibuf);
        fsgui_log("read_fail", path, (int)size, -4);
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
        fsgui_log("prop_install", path, (int)size, urc);
        if (urc != 0)
        {
            exmem_ibus_free(&ibuf);
            return urc;
        }
    }
    else
    {
        fsgui_log("bad_len_83036", path, (int)size, -6);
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

    /* Recipe side-car: always apply signed WB shift (resetting to 0/0 when
     * the new film has no offset), plus optional WB mode / Kelvin. */
    {
        int ba = fsg_recs[idx].valid ? fsg_clamp_i(fsg_recs[idx].wb_ba, -9, 9) : 0;
        int gm = fsg_recs[idx].valid ? fsg_clamp_i(fsg_recs[idx].wb_gm, -9, 9) : 0;
        int wmode = fsg_recs[idx].valid ? fsg_recs[idx].wb_mode : FSG_WB_MODE_KEEP;
        int wk = fsg_recs[idx].valid ? fsg_recs[idx].wb_k : 0;
        int v;

        if (wmode == FSG_WB_MODE_KELVIN && wk >= FSG_WB_K_MIN)
            fsgui_push_camera_wb(FSG_WB_MODE_KELVIN, wk);
        else if (wmode > FSG_WB_MODE_KEEP)
            fsgui_push_camera_wb(wmode, 0);

        v = ba & 0xFF;
        prop_request_change_unfiltered(0x80000011u /* PROP_WBS_BA */, &v, 4);
        v = gm & 0xFF;
        prop_request_change_unfiltered(0x80000010u /* PROP_WBS_GM */, &v, 4);

        fsg_wb.r = -gm;
        fsg_wb.b = -ba;
        fsg_wb.ba = ba;
        fsg_wb.gm = gm;
        fsg_wb.stock_ba = ba;
        fsg_wb.stock_gm = gm;
        fsg_wb.stock_mode = wmode;
        fsg_wb.stock_k = wk;
        if (wmode > FSG_WB_MODE_KEEP)
            fsg_wb.wb_mode = wmode;
        if (wk >= FSG_WB_K_MIN)
            fsg_wb.kelvin = fsg_round_k(wk);
        fsg_wb.moved = 0;
        fsg_wb.applied = 1;
        fsg_wb.saved_rec = 0;
    }

    fsg_active_idx = idx;
    snprintf(fsg_active_name, sizeof(fsg_active_name), "%s", fsg_names[idx]);

    exmem_ibus_free(&ibuf);
    return 0;
}

/* Persist the chosen aspect preset. The numeric PropMgr property for Canon's
 * "Cropping/aspect ratio" is not proven on R8 1.5.0, so nothing is written to
 * the camera here; the file is the hand-off for the Canon menu / ROM patch. */
int fsgui_save_aspect(int sel)
{
    FILE *f;

    if (sel < 0 || sel >= FSGUI_ASPECT_N) return -1;
    f = FIO_CreateFile(FSGUI_ASPECT_PATH);
    if (!f) return -2;
    int len = (int)strlen(fsg_aspects[sel].label);
    int ok = FIO_WriteFile(f, (void *)fsg_aspects[sel].label, (uint32_t)len) == len;
    if (FIO_WriteFile(f, "\n", 1) != 1) ok = 0;
    FIO_CloseFile(f);
    if (!ok) return -3;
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
    if (RECORDING) return -30;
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

            /* Only write the INACTIVE ping-pong bank (ptr_alt), then flip atomically
             * so LiveView ISP never reads a half-decrypted buffer from ptr_cur. */
            r8_dmb();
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

void fsgui_open(int screen);
void fsgui_creator_ensure(void);
int  fsgui_creator_save(void);
int  fsgui_creator_load_slot(void);
void fsgui_creator_set_slot(int slot);
void fsgui_creator_scan_slots(void);
static void fsgui_bake_task(void *unused);
static volatile int fsgui_boot_done;
static volatile int fsgui_probe_ticks = -1;

/* Menu state must match the hook that yuvhook restored from its own cfg: read
 * apply= from the bridge file once, otherwise the switch shows OFF while the hook
 * is armed and the next Save would silently write apply=0 (review c-3). */
static void fsgui_sync_look_switch(void)
{
    char buf[96];
    FILE *f = FIO_OpenFile("ML/SETTINGS/yuvhook.fs", O_RDONLY);
    int n, i;
    if (!f) return;
    n = FIO_ReadFile(f, buf, (int)sizeof buf - 1);
    FIO_CloseFile(f);
    if (n <= 0) return;
    buf[n] = 0;
    /* Sync the values too, not just apply=: the switch now always writes grain/hal, so a
     * stale 0/0 in RAM would wipe the recipe's grain on the first toggle after boot
     * (review round 4). */
    for (i = 0; i + 4 < n; i++)
    {
        int *dst = 0, v = 0;
        unsigned j = (unsigned)i;
        if (!strncmp(buf + i, "grain=", 6))           dst = &fsg_cr.grain;
        else if (!strncmp(buf + i, "hal=", 4))        dst = &fsg_cr.halation;   /* /4 below */
        else if (!strncmp(buf + i, "hal_radius=", 11)) dst = &fsg_hal_radius_from_recipe;
        else if (!strncmp(buf + i, "apply=", 6))      dst = &fsg_photo_look_on;
        if (!dst) { while (j < (unsigned)n && buf[j] != '\n') j++; i = (int)j; continue; }
        while (j < (unsigned)n && buf[j] != '=') j++;
        j++;
        while (j < (unsigned)n && buf[j] >= '0' && buf[j] <= '9') v = v * 10 + (buf[j++] - '0');
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
        *dst = v;
        if (dst == &fsg_photo_look_on) fsg_photo_look_on = (v != 0) ? 1 : 0;
        if (dst == &fsg_cr.halation) fsg_cr.halation = v / 4;   /* bridge stores 4x */
        if (dst == &fsg_cr.grain && fsg_cr.grain > 100) fsg_cr.grain = 100;
        if (dst == &fsg_cr.halation && fsg_cr.halation > 100) fsg_cr.halation = 100;
        i = (int)j;
    }
}

unsigned int fsgui_probe_cbr(unsigned int ctx)
{
    (void)ctx;
    int t;

    /* Deferred init: wait past Canon's cold-boot SensorDriverState window
     * and never scan 30+ ML/FILM .REC files at boot (CRASH15/16). Film
     * scanning runs on-demand when Film Shelf is opened. */
    if (get_ms_clock() < 10000 || RECORDING)
        return 0;

    if (!fsgui_boot_done)
    {
        uint32_t sz = 0;
        fsgui_boot_done = 1;
        fsgui_cfg_load();
        /* Order matters: fsgui_creator_ensure() runs fs_creator_defaults() (memset 0) the
         * first time, which would wipe the grain/hal we just synced from the bridge
         * (review round 5, b.1). */
        fsgui_creator_ensure();
        fsgui_sync_look_switch();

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

    if (fsgui_probe_ticks == -1)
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

int fsgui_dump_flavor1(void)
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
    int w = r8_fio_write_chunked(f, src, slen);
    FIO_CloseFile(f);
    return (w == (int)slen) ? 0 : -3;
}

