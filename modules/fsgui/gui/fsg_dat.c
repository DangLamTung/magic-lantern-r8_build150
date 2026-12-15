/*
 * fsg_dat.c - the canister artwork reader.
 *
 * FILMCAN.DAT holds fifteen 35 mm film canisters as indexed images plus the
 * palette they were made from. It is the artwork that ships with the FilmRoll
 * module; this file only reads the user's own copy off the card, it does not
 * carry a pixel of it.
 *
 * The format is described entirely by its own header, which is what makes it
 * safe to parse: the loader recomputes the expected file size from the header
 * and refuses the file unless it matches exactly, so a truncated copy or a BMP
 * with the same name can never be walked off the end of the buffer.
 *
 * Compiled for the camera and for the desktop preview alike; the only
 * difference is fsg_file_*() (FIO vs stdio).
 */
#include <string.h>

#include "fsg.h"

static unsigned char *can_px;      /* can_w * can_h bytes, allocated on demand */
static int can_rgb[FSG_PAL_N];

static unsigned char *can_thumbs;  /* count * tw*th bytes, or NULL */
static const char *can_src;   /* the path the records came from */
static void *can_fp;      /* the open file, kept for the record reads */
static int can_n;         /* records in the file */
static int can_ncol;      /* palette entries */
static int can_w, can_h;  /* image geometry */
static int can_tw, can_th;/* thumbnail geometry */
static int can_off;       /* first image record */
static int can_cur = -1;  /* record the picture currently shows */

static int le16(const unsigned char *p) { return p[0] | (p[1] << 8); }

void fsg_can_unload(void)
{
  if (can_fp) fsg_file_close(can_fp);
  if (can_thumbs) fsg_free(can_thumbs);
  if (can_px) fsg_free(can_px);
  can_thumbs = NULL;
  can_px = NULL;
  can_fp = NULL;
  can_n = can_ncol = can_w = can_h = can_tw = can_th = can_off = 0;
  can_cur = -1;
  fsg_img_set(NULL, 0, 0);
}

int fsg_can_load(const char *path)
{
  unsigned char h[16];
  unsigned char pal[FSG_PAL_N * 3];
  int size = 0, need;

  fsg_can_unload();
  if (!path || !path[0]) return 0;

  can_fp = fsg_file_open(path, &size);
  if (!can_fp) return 0;

  if (size < 16 || fsg_file_read(can_fp, h, 16) != 16 ||
      memcmp(h, "FCAN", 4)) {
    fsg_can_unload();
    return 0;
  }

  can_n    = le16(h + 4);
  can_ncol = le16(h + 6);
  can_w    = le16(h + 8);
  can_h    = le16(h + 10);
  can_tw   = le16(h + 12);
  can_th   = le16(h + 14);

  /* Every field is bounded before it is used in arithmetic: the header is the
   * only thing standing between a wrong file and an overrun. */
  if (can_n <= 0 || can_n > 64 || can_ncol <= 0 || can_ncol > FSG_PAL_N ||
      can_w <= 0 || can_w > FSG_CAN_MAXW || can_h <= 0 ||
      can_h > FSG_CAN_MAXH || can_tw < 0 || can_tw > FSG_CAN_MAXW ||
      can_th < 0 || can_th > FSG_CAN_MAXH) {
    fsg_can_unload();
    return 0;
  }

  need = 16 + 3 * can_ncol + can_n * (can_w * can_h + can_tw * can_th);
  if (size != need) {          /* exact: a short file has no usable record */
    fsg_can_unload();
    return 0;
  }

  if (fsg_file_read(can_fp, pal, can_ncol * 3) != can_ncol * 3) {
    fsg_can_unload();
    return 0;
  }
  for (int i = 0; i < can_ncol; i++)
    can_rgb[i] = (pal[3 * i] << 16) | (pal[3 * i + 1] << 8) | pal[3 * i + 2];

  can_off = 16 + 3 * can_ncol;
  can_src = path;
  return 1;
}

int fsg_can_count(void) { return can_n; }

/* Which file the records came from, for the log. */
const char *fsg_can_using(void) { return can_src ? can_src : "?"; }

/* The thumbnails sit in one block after all the images. Read the whole block
 * once into heap memory, so the strip can draw any of them without touching the
 * card again; a card that cannot spare 15 * 40 * 56 bytes simply keeps the film
 * names it used to show. */
int fsg_can_thumbs(void)
{
  int per, total;

  if (can_thumbs) return 1;
  if (!can_fp || can_tw <= 0 || can_th <= 0) return 0;

  per = can_tw * can_th;
  total = can_n * per;
  can_thumbs = (unsigned char *)fsg_alloc(total);
  if (!can_thumbs) return 0;

  if (!fsg_file_seek(can_fp, can_off + can_n * can_w * can_h) ||
      fsg_file_read(can_fp, can_thumbs, total) != total) {
    fsg_free(can_thumbs);
    can_thumbs = NULL;
    return 0;
  }
  return 1;
}

const unsigned char *fsg_can_thumb(int index, int *w, int *h)
{
  if (!can_thumbs || index < 0 || index >= can_n) return NULL;
  if (w) *w = can_tw;
  if (h) *h = can_th;
  return can_thumbs + (size_t)index * can_tw * can_th;
}

int fsg_can_pick(int index)
{
  int off;

  if (!can_fp || index < 0 || index >= can_n) return 0;
  if (!can_px) {
    can_px = (unsigned char *)fsg_alloc(can_w * can_h);
    if (!can_px) return 0;
  }

  if (index != can_cur) {
    off = can_off + index * can_w * can_h;
    if (!fsg_file_seek(can_fp, off) ||
        fsg_file_read(can_fp, can_px, can_w * can_h) != can_w * can_h) {
      /* can_px is now half written: stop showing whatever is in it */
      fsg_can_hide();
      can_cur = -1;
      return 0;
    }
    can_cur = index;
  }
  fsg_img_set(can_px, can_w, can_h);
  return 1;
}

/* Give the picture back to the drawer, keeping the file open: the caller is
 * showing a stock this file has no record for, and it must stop programming the
 * canister palette or the drawn cassette would use the wrong colours. */
void fsg_can_hide(void)
{
  can_cur = -1;
  fsg_img_set(NULL, 0, 0);
}

int fsg_can_ready(void) { return can_cur >= 0; }

void fsg_can_reprogram(void)
{
  if (can_cur >= 0) fsg_pal(can_rgb, can_ncol);
}

/* ======================================================================
 * SHELF.DAT -- the Film Shelf's per-film art (ML/FILMSIM/SHELF.DAT)
 *
 * Layout (little endian), written by tools/shelf_art/make_shelf_dat.py:
 *   0   "FSHF", u16 version=2, u16 nfilms, u16 npal, u16 maxw, u16 maxh,
 *       u16 0, u32 dir_off, u32 data_off, 8 reserved       (32 bytes)
 *   32  scene[24][3]            ColorChecker scene colours
 *   104 pal[npal][3]            one palette shared by every label
 *   dir_off: nfilms * 130 byte records
 *       0 stem[12]  12 brand  13 flags  14 w  16 h  18 label_off(u32)
 *       22 film[24][3]  94 scope[18][2] (int8)
 *       130 iso(u16)  132 kind(u8: 1 neg 2 slide 3 b&w 4 look)  133 0
 *   data_off: label bitmaps, w*h palette indices each
 * Size must equal data_off + sum(w*h) exactly; every field is bounded before it
 * is used, so a wrong file with the right name is refused, not walked.
 * ====================================================================== */
#define SH_HDR   32
#define SH_REC   134
#define SH_MAXN  64

static void *sh_fp;
static int sh_n, sh_npal, sh_maxw, sh_maxh;
static unsigned char sh_scene[FSG_SHELF_NSCENE * 3];
static unsigned char sh_pal[FSG_SHELF_MAXPAL * 3];
static unsigned char *sh_dir;      /* sh_n * SH_REC */
static unsigned char *sh_lab;      /* sh_maxw * sh_maxh */
static fsg_shelf_art_t sh_art;
static char sh_cur[16];
static int sh_cur_valid, sh_cur_ok;

static unsigned le32(const unsigned char *p)
{
  return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) |
         ((unsigned)p[3] << 24);
}

void fsg_shelf_unload(void)
{
  if (sh_fp) fsg_file_close(sh_fp);
  if (sh_dir) fsg_free(sh_dir);
  if (sh_lab) fsg_free(sh_lab);
  sh_fp = NULL;
  sh_dir = sh_lab = NULL;
  sh_n = sh_npal = sh_maxw = sh_maxh = 0;
  sh_cur_valid = sh_cur_ok = 0;
  sh_cur[0] = 0;
  memset(&sh_art, 0, sizeof sh_art);
}

int fsg_shelf_load(const char *path)
{
  unsigned char h[SH_HDR];
  unsigned dir_off, data_off, total;
  int size = 0;

  fsg_shelf_unload();
  if (!path || !path[0]) return 0;
  sh_fp = fsg_file_open(path, &size);
  if (!sh_fp) return 0;

  if (size < SH_HDR || fsg_file_read(sh_fp, h, SH_HDR) != SH_HDR ||
      memcmp(h, "FSHF", 4) || le16(h + 4) != 2) {
    fsg_shelf_unload();
    return 0;
  }
  sh_n    = le16(h + 6);
  sh_npal = le16(h + 8);
  sh_maxw = le16(h + 10);
  sh_maxh = le16(h + 12);
  dir_off  = le32(h + 16);
  data_off = le32(h + 20);

  if (sh_n <= 0 || sh_n > SH_MAXN || sh_npal <= 0 || sh_npal > FSG_SHELF_MAXPAL ||
      sh_maxw <= 0 || sh_maxw > FSG_CAN_MAXW || sh_maxh <= 0 ||
      sh_maxh > FSG_CAN_MAXH ||
      dir_off != (unsigned)(104 + 3 * sh_npal) ||
      data_off != dir_off + (unsigned)(SH_REC * sh_n) ||
      (unsigned)size < data_off) {
    fsg_shelf_unload();
    return 0;
  }

  if (fsg_file_read(sh_fp, sh_scene, sizeof sh_scene) != (int)sizeof sh_scene ||
      fsg_file_read(sh_fp, sh_pal, sh_npal * 3) != sh_npal * 3) {
    fsg_shelf_unload();
    return 0;
  }

  sh_dir = (unsigned char *)fsg_alloc(sh_n * SH_REC);
  sh_lab = (unsigned char *)fsg_alloc(sh_maxw * sh_maxh);
  if (!sh_dir || !sh_lab ||
      fsg_file_read(sh_fp, sh_dir, sh_n * SH_REC) != sh_n * SH_REC) {
    fsg_shelf_unload();
    return 0;
  }

  /* The file must be exactly the header, the directory and the label bitmaps
   * the directory describes. */
  total = data_off;
  for (int i = 0; i < sh_n; i++) {
    const unsigned char *r = sh_dir + i * SH_REC;
    int w = le16(r + 14), hh = le16(r + 16);
    unsigned off = le32(r + 18);
    if (r[13] & 1) {
      if (w <= 0 || w > sh_maxw || hh <= 0 || hh > sh_maxh ||
          off < data_off || off + (unsigned)(w * hh) > (unsigned)size) {
        fsg_shelf_unload();
        return 0;
      }
      total += (unsigned)(w * hh);
    }
  }
  if (total != (unsigned)size) {
    fsg_shelf_unload();
    return 0;
  }
  return 1;
}

int fsg_shelf_ready(void) { return sh_fp != NULL; }
int fsg_shelf_npal(void) { return sh_npal; }
const unsigned char *fsg_shelf_pal(void) { return sh_fp ? sh_pal : NULL; }
const unsigned char *fsg_shelf_scene(void) { return sh_fp ? sh_scene : NULL; }

static int sh_ci_eq(const char *a, const unsigned char *b, int n)
{
  for (int i = 0; i < n; i++) {
    int x = (unsigned char)a[i], y = b[i];
    if (x >= 'a' && x <= 'z') x -= 32;
    if (y >= 'a' && y <= 'z') y -= 32;
    if (x != y) return 0;
    if (!x) return 1;
  }
  return 1;
}

const fsg_shelf_art_t *fsg_shelf_art(const char *stem)
{
  if (!sh_fp || !stem || !stem[0]) return NULL;
  if (sh_cur_valid && !strncmp(stem, sh_cur, sizeof sh_cur))
    return sh_cur_ok ? &sh_art : NULL;

  strncpy(sh_cur, stem, sizeof sh_cur - 1);
  sh_cur[sizeof sh_cur - 1] = 0;
  sh_cur_valid = 1;
  sh_cur_ok = 0;

  for (int i = 0; i < sh_n; i++) {
    const unsigned char *r = sh_dir + i * SH_REC;
    if (!sh_ci_eq(stem, r, 12)) continue;

    memset(&sh_art, 0, sizeof sh_art);
    sh_art.brand = r[12];
    sh_art.iso = le16(r + 130);
    sh_art.kind = r[132];
    memcpy(sh_art.film, r + 22, sizeof sh_art.film);
    memcpy(sh_art.scope, r + 94, sizeof sh_art.scope);
    if (r[13] & 1) {
      int w = le16(r + 14), hh = le16(r + 16);
      if (fsg_file_seek(sh_fp, (int)le32(r + 18)) &&
          fsg_file_read(sh_fp, sh_lab, w * hh) == w * hh) {
        sh_art.w = w;
        sh_art.h = hh;
        sh_art.px = sh_lab;
      }
    }
    sh_cur_ok = 1;
    return &sh_art;
  }
  return NULL;
}
