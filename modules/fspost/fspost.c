/** Post-Shot Aspect Crop (7 ratios) + Film Grain + Halation for Canon EOS R8 1.5.0
 *
 * ZERO MMU, ZERO CPU1 hooks, ZERO task_create() in MODULE_INIT!
 * Uses the pure-integer streaming se/ engine (jpeg_dec + look + jpeg_enc)
 * ported from Canon 6D XPan to crop finished DCIM/100CANON/IMG_xxxx.JPG files
 * into XP_xxxx.JPG (preserving original JPG & CR3) with optional Film Grain
 * and CineStill-style Halation.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <propvalues.h>
#include <fio-ml.h>
#include <mem.h>
#include <stdio.h>
#include <string.h>

#include "se.h"
#include "jpeg_dec.h"
#include "jpeg_enc.h"
#include "look.h"

/* Aspect presets:
 * 0=3:2 (full), 1=65:24 XPan, 2=2.39:1 Cine, 3=2.00:1 Univ,
 * 4=16:9 Wide,  5=4:3 MF,     6=6:7 Mamiya,  7=1:1 Square */
static CONFIG_INT("fspost.auto",     fp_auto,     1);
/* 0 = never run the conversion while LiveView is streaming at all (safe default:
 * CRASH05 was INT-10h while a 3 MB decode ran during LV 50p). 1 = allow it, only
 * for knowingly experimenting. The job is a plain file-to-file JPEG conversion;
 * it has nothing to do with LiveView except that both want the SD card. */
static CONFIG_INT("fspost.lvrun",    fp_lvrun,    0);
/* Output resolution: 1 = full (24 MP, slow: the software JPEG decode+encode on a
 * Cortex-A9 dominates), 2 = decode at half size (4x less work, 3000x2000 out).
 * Anything else falls back to 1. */
static CONFIG_INT("fspost.scale",    fp_scale,    1); /* 1=Auto crop+grain+hal after every shot */
static CONFIG_INT("fspost.aspect",   fp_aspect,   1);
static CONFIG_INT("fspost.grain",    fp_grain,    1); /* 0=OFF, 1=Fine, 2=Med, 3=Coarse */
static CONFIG_INT("fspost.halation", fp_halation, 1); /* 0=OFF, 1=Subtle, 2=CineStill, 3=Strong */
static CONFIG_INT("fspost.quality",  fp_quality,  93);

static void fp_log_line(const char *msg);

static volatile int fp_busy;
static char fp_last_msg[64] = "Idle";
static char fp_last_seen[32] = "";
static int  fp_seen_init = 0;

static const char *fp_aspect_names[] = {
    "OFF (3:2 Full)",
    "65:24 XPan",
    "2.39:1 Anamorphic",
    "2.00:1 Univisium",
    "16:9 Widescreen",
    "4:3 Medium Fmt",
    "6:7 Mamiya 7",
    "1:1 Square",
};

static const char *fp_grain_names[] = {
    "OFF", "Fine (10)", "Medium (18)", "Coarse (30)"
};
static const int fp_grain_vals[] = { 0, 10, 18, 30 };

static const char *fp_hal_names[] = {
    "OFF", "Subtle (25)", "CineStill (48)", "Strong (75)"
};
static const int fp_hal_vals[] = { 0, 25, 48, 75 };

/* Parse SOF0/SOF2 width & height from the first 64 KB of a JPEG */
static int fp_parse_sof(const uint8_t *hdr, size_t len, int *out_w, int *out_h)
{
    size_t p = 2;
    if (len < 16 || hdr[0] != 0xFF || hdr[1] != 0xD8) return -1;
    while (p + 9 < len)
    {
        if (hdr[p] != 0xFF) return -1;
        while (p < len && hdr[p] == 0xFF) p++;
        if (p >= len) return -1;
        uint8_t m = hdr[p++];
        if (m == 0xD9 || m == 0xDA) break;
        if (p + 2 > len) break;
        uint16_t seg = (uint16_t)((hdr[p] << 8) | hdr[p + 1]);
        if (m == 0xC0 || m == 0xC2)
        {
            if (p + 7 > len) return -1;
            *out_h = (int)((hdr[p + 3] << 8) | hdr[p + 4]);
            *out_w = (int)((hdr[p + 5] << 8) | hdr[p + 6]);
            return 0;
        }
        if (seg < 2) return -1;
        p += seg;
    }
    return -1;
}

/* Compute MCU-16-aligned centered crop box for target aspect */
static void fp_calc_crop(int in_w, int in_h, int aspect,
                         int *x0, int *y0, int *cw, int *ch)
{
    static const int num[8] = { 3, 65, 239, 2, 16, 4, 7, 1 };
    static const int den[8] = { 2, 24, 100, 1,  9, 3, 6, 1 };
    int w = in_w, h = in_h;

    if (aspect > 0 && aspect < 8)
    {
        /* Compare target aspect num/den with in_w/in_h */
        if ((int64_t)in_w * den[aspect] > (int64_t)in_h * num[aspect])
        {
            /* Target is narrower -> pillarbox (crop width) */
            w = (int)(((int64_t)in_h * num[aspect]) / den[aspect]);
        }
        else
        {
            /* Target is wider -> letterbox (crop height) */
            h = (int)(((int64_t)in_w * den[aspect]) / num[aspect]);
        }
    }

    w &= ~15;
    h &= ~15;
    if (w < 64) w = 64;
    if (h < 64) h = 64;
    if (w > in_w) w = in_w & ~15;
    if (h > in_h) h = in_h & ~15;

    *cw = w;
    *ch = h;
    *x0 = ((in_w - w) / 2) & ~1;
    *y0 = ((in_h - h) / 2) & ~1;
}

typedef struct
{
    FILE        *fin;
    FILE        *fout;
    uint32_t     fpos;
    uint8_t     *out_buf;
    size_t       out_cap;
    size_t       out_len;
    int          crop_x0, crop_y0, crop_w, crop_h;
    int          cur_y;
    se_look_run *lrun;
    se_jpeg     *jenc;
    uint32_t     t_look;        /* ms spent inside se_look_rows   */
    uint32_t     t_enc;         /* ms spent inside the JPEG writer */
} fp_ctx_t;

static int fp_rd_cb(void *v, uint32_t off, void *dst, uint32_t n)
{
    fp_ctx_t *c = (fp_ctx_t *)v;
    if (off != c->fpos)
    {
        if (FIO_SeekSkipFile(c->fin, (int64_t)off, SEEK_SET) < 0) return -1;
        c->fpos = off;
    }
    int r = FIO_ReadFile(c->fin, dst, (int)n);
    if (r != (int)n) return -1;
    c->fpos += n;
    return 0;
}

static int fp_flush_out(fp_ctx_t *c)
{
    if (c->out_len == 0) return 0;
    int w = FIO_WriteFile(c->fout, c->out_buf, (int)c->out_len);
    if (w != (int)c->out_len) return -1;
    c->out_len = 0;
    return 0;
}

static int fp_enc_sink(void *v, const uint8_t *data, size_t n)
{
    fp_ctx_t *c = (fp_ctx_t *)v;
    if (c->out_buf)
    {
        if (c->out_len + n > c->out_cap)
        {
            if (fp_flush_out(c) != 0) return -1;
            if (n > c->out_cap)
                return (FIO_WriteFile(c->fout, data, (int)n) == (int)n) ? 0 : -1;
        }
        memcpy(c->out_buf + c->out_len, data, n);
        c->out_len += n;
        return 0;
    }
    return (FIO_WriteFile(c->fout, data, (int)n) == (int)n) ? 0 : -1;
}

static int fp_look_emit(void *v, const uint8_t *row, int w)
{
    fp_ctx_t *c = (fp_ctx_t *)v;
    uint32_t t = get_ms_clock();
    int rc;
    (void)w;
    rc = (se_jpeg_write_rows(c->jenc, row, 1) == SE_OK) ? 0 : -1;
    c->t_enc += get_ms_clock() - t;
    return rc;
}

static int fp_dec_sink(void *v, const uint8_t *rgb, int nrows, int stride_w)
{
    fp_ctx_t *c = (fp_ctx_t *)v;
    int r;
    for (r = 0; r < nrows; r++)
    {
        int y = c->cur_y++;
        if (y < c->crop_y0 || y >= c->crop_y0 + c->crop_h)
            continue;
        const uint8_t *src = rgb + (size_t)r * (size_t)stride_w * 3u + (size_t)c->crop_x0 * 3u;
        if (c->lrun)
        {
            uint32_t tl = get_ms_clock();
            int lr = se_look_rows(c->lrun, src, 1, fp_look_emit, c);
            c->t_look += get_ms_clock() - tl;
            if (lr != SE_OK) return -1;
        }
        else
        {
            if (se_jpeg_write_rows(c->jenc, src, 1) != SE_OK) return -1;
        }
    }
    return 0;
}

static int fp_process_file(const char *in_path, const char *out_path,
                           int *out_w, int *out_h, uint32_t *out_ms)
{
    uint32_t fsz = 0;
    uint8_t *hdr = 0;
    uint8_t *out_buf = 0;
    uint8_t *abuf = 0;
    FILE *fin = 0, *fout = 0;
    int rc = -1;
    uint32_t t0 = get_ms_clock();

    if (FIO_GetFileSize(in_path, &fsz) != 0 || fsz < 1024)
        return -10;

    /* R8 AllocateMemory has ~3.8 MB free: keep total allocation <= 1.2 MB
     * (64 KB header + 1024 KB arena + 64 KB output write buffer = 1.15 MB)
     * so fio_malloc() ALWAYS succeeds even after hours of LiveView! */
    fp_log_line("step1 enter");
    hdr = fio_malloc(65536u);
    if (!hdr) { fp_log_line("step1 FAIL hdr malloc"); return -11; }
    fp_log_line("step2 hdr ok");

    fin = FIO_OpenFile(in_path, O_RDONLY);
    if (!fin) { rc = -12; goto done; }

    uint32_t hwant = fsz < 65536u ? fsz : 65536u;
    int hgot = FIO_ReadFile(fin, hdr, (int)hwant);
    if (hgot < 1024) { rc = -13; goto done; }

    int in_w = 0, in_h = 0;
    if (fp_parse_sof(hdr, (size_t)hgot, &in_w, &in_h) != 0 ||
        in_w < 64 || in_h < 64)
    {
        rc = -14;
        goto done;
    }

    int sc = fp_scale;
    if (sc != 2) sc = 1;                 /* decoder supports 1 or 2 only */
    int dec_w = in_w, dec_h = in_h;
    if (sc > 1) se_jpeg_scaled_size(in_w, in_h, sc, &dec_w, &dec_h);

    int cx0, cy0, cw, ch;
    fp_calc_crop(dec_w, dec_h, fp_aspect, &cx0, &cy0, &cw, &ch);

    /* arena chain: R8's free RAM after hours of LiveView is fragmented, so try
     * progressively smaller arenas instead of failing outright. */
    /* Một ảnh 24 MP (6000x4000) cần: decoder giữ 1 MCU-row mỗi component
     * (~3x48KB) + rgb MCU row (~288KB) + JD_WINDOW 32KB + look (fit 256KB) +
     * strip của encoder (SE_JPEG_MCU_ROWS*cw*3, ~288KB) => ~1 MB. Với 1024KB
     * arena là SÁT TRẦN, thiếu một chút là `SE_E_NOMEM` giữa lúc decode và
     * pipeline chết (đúng hiện tượng XP_*.JPG bị cắt). Thử lớn trước. */
    static const size_t arena_chain[] = {
        2048u*1024u, 1536u*1024u, 1280u*1024u,
        1024u*1024u, 768u*1024u, 640u*1024u, 512u*1024u
    };
    size_t arena_sz = 0;
    abuf = NULL;
    for (unsigned ai = 0; ai < COUNT(arena_chain); ai++)
    {
        abuf = fio_malloc(arena_chain[ai]);
        if (abuf) { arena_sz = arena_chain[ai]; break; }
    }
    if (!abuf) { fp_log_line("step3 FAIL arena malloc"); rc = -15; goto done; }
    { char t[48]; snprintf(t, sizeof(t), "step3 arena=%dKB", (int)(arena_sz/1024)); fp_log_line(t); }

    const size_t out_cap = 65536u;
    out_buf = fio_malloc(out_cap);

    se_arena ar;
    se_arena_init(&ar, abuf, arena_sz);

    fout = FIO_CreateFile(out_path);
    if (!fout) { fp_log_line("step4 FAIL create out"); rc = -16; goto done; }
    { char t[96]; snprintf(t, sizeof(t), "step4 out=%s %dx%d", out_path, cw, ch); fp_log_line(t); }

    fp_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.fin     = fin;
    c.fout    = fout;
    c.fpos    = (uint32_t)hgot;
    c.out_buf = out_buf;
    c.out_cap = out_buf ? out_cap : 0;
    c.crop_x0 = cx0; c.crop_y0 = cy0;
    c.crop_w  = cw;  c.crop_h  = ch;

    c.jenc = (se_jpeg *)se_arena_alloc(&ar, sizeof(se_jpeg), 8);
    uint8_t *strip = (uint8_t *)se_arena_alloc(&ar, (size_t)SE_JPEG_MCU_ROWS * (size_t)cw * 3u, 16);
    if (!c.jenc || !strip) { fp_log_line("step5 FAIL arena layout"); rc = -17; goto done; }
    { char t[64]; snprintf(t, sizeof(t), "step5 arena_used=%dKB", (int)(ar.used/1024)); fp_log_line(t); }

    int q = fp_quality;
    if (q < 75) q = 75;
    if (q > 98) q = 98;

    se_err err = se_jpeg_begin(c.jenc, cw, ch, q, strip, 0, fp_enc_sink, &c);
    if (err != SE_OK) { char t[48]; snprintf(t, sizeof(t), "step6 FAIL jenc=%d", (int)err); fp_log_line(t); rc = -20 + (int)err; goto done; }
    fp_log_line("step6 jenc ok");

    int g_amt = fp_grain_vals[fp_grain & 3];
    int h_amt = fp_hal_vals[fp_halation & 3];
    if (g_amt > 0 || h_amt > 0)
    {
        se_look lk;
        int i;
        memset(&lk, 0, sizeof(lk));
        for (i = 0; i < 256; i++)
            lk.map[0][i] = lk.map[1][i] = lk.map[2][i] = (uint8_t)i;
        lk.sat         = 256;
        lk.strength    = 100;
        lk.grain       = g_amt;
        lk.grain_cell  = 2;
        lk.grain_scale = 1;
        lk.hal_amount  = h_amt;
        lk.hal_thresh  = 215;
        lk.hal_radius  = 10;
        lk.hal_tint[0] = 255;
        lk.hal_tint[1] = 72;
        lk.hal_tint[2] = 18;
        se_look_fit(&lk, cw, 256u * 1024u);
        err = se_look_begin(&c.lrun, &lk, cw, &ar);
        if (err != SE_OK) { rc = -30 + (int)err; goto done; }
    }

    se_jdec_info info;
    { char t[80]; snprintf(t, sizeof(t), "step7 dec begin fsz=%d hdrgot=%d", (int)fsz, (int)hgot); fp_log_line(t); }
    uint32_t t_dec0 = get_ms_clock();
    if (sc > 1)
        err = se_jpeg_decode_stream_scaled(hdr, (size_t)hgot, fsz, fp_rd_cb, &c,
                                           sc, &ar, fp_dec_sink, &c, &info);
    else
        err = se_jpeg_decode_stream(hdr, (size_t)hgot, fsz, fp_rd_cb, &c, &ar, fp_dec_sink, &c, &info);
    uint32_t t_dec = get_ms_clock() - t_dec0;
    { char t[80]; snprintf(t, sizeof(t), "step7 dec done err=%d %dx%d", (int)err, (int)info.width, (int)info.height); fp_log_line(t); }
    uint32_t t_flush = 0;
    if (err == SE_OK && c.lrun)
    {
        uint32_t t0 = get_ms_clock();
        fp_log_line("step8 look flush begin");
        err = se_look_end(c.lrun, fp_look_emit, &c);
        t_flush = get_ms_clock() - t0;
        { char t[64]; snprintf(t, sizeof(t), "step8 look flush err=%d %dms", (int)err, (int)t_flush); fp_log_line(t); }
    }
    uint32_t t_end0 = get_ms_clock();
    if (err == SE_OK) err = se_jpeg_end(c.jenc);
    uint32_t t_end = get_ms_clock() - t_end0;
    { char t[160]; snprintf(t, sizeof(t),
        "timing scale=%d decode=%dms (look=%dms enc=%dms) dec_phases blocks=%d color=%d sink=%d "
        "look_flush=%dms enc_end=%dms total=%dms out=%dx%d",
        sc, (int)t_dec, (int)c.t_look, (int)c.t_enc,
        (int)se_jd_t_blocks, (int)se_jd_t_color, (int)se_jd_t_sink,
        (int)t_flush, (int)t_end, (int)(get_ms_clock() - t0), cw, ch);
      fp_log_line(t); }
    if (err == SE_OK && fp_flush_out(&c) != 0) err = SE_E_IO;
    { char t[64]; snprintf(t, sizeof(t), "step9 done err=%d outlen=%d", (int)err, (int)c.out_len); fp_log_line(t); }

    if (err == SE_OK)
    {
        if (out_w) *out_w = cw;
        if (out_h) *out_h = ch;
        if (out_ms) *out_ms = get_ms_clock() - t0;
        rc = 0;
    }
    else
    {
        rc = -40 + (int)err;
    }

done:
    if (fout)
    {
        if (rc == 0 && c.out_buf && c.out_len)
            (void)fp_flush_out(&c);
        FIO_CloseFile(fout);
        if (rc != 0)
            FIO_RemoveFile(out_path);
    }
    if (fin)     FIO_CloseFile(fin);
    if (out_buf) fio_free(out_buf);
    if (abuf)    fio_free(abuf);
    if (hdr)     fio_free(hdr);
    return rc;
}

static const char *fp_dcim_dir(void)
{
    static const char *cands[] = { "B:/DCIM/100CANON", "A:/DCIM/100CANON" };
    struct fio_file *file = alloc_fio_file();
    int i;
    if (!file) return cands[0];
    for (i = 0; i < 2; i++)
    {
        struct fio_dirent *d = FIO_FindFirstEx(cands[i], file);
        if (!IS_ERROR(d))
        {
            FIO_FindClose(d);
            free(file);
            return cands[i];
        }
    }
    free(file);
    return cands[0];
}

/* Find lexicographically newest IMG_*.JPG inside DCIM/100CANON */
static int fp_find_latest_jpg(const char *dir, char *out_name, size_t cap)
{
    struct fio_file *file = alloc_fio_file();
    char best[32] = "";

    if (!file) return -1;
    struct fio_dirent *dirent = FIO_FindFirstEx(dir, file);
    if (!IS_ERROR(dirent))
    {
        do
        {
            struct file_info fi = convert_fio_file_info(file);
            if (fi.mode & ATTR_DIRECTORY) continue;
            const char *n = fi.name;
            size_t len = strlen(n);
            if (len >= 8 && len < sizeof(best) &&
                (n[0] == 'I' || n[0] == 'i') &&
                (n[1] == 'M' || n[1] == 'm') &&
                (n[2] == 'G' || n[2] == 'g') &&
                (n[len - 4] == '.') &&
                (n[len - 3] == 'J' || n[len - 3] == 'j') &&
                (n[len - 2] == 'P' || n[len - 2] == 'p') &&
                (n[len - 1] == 'G' || n[len - 1] == 'g'))
            {
                if (strcmp(n, best) > 0)
                {
                    strncpy(best, n, sizeof(best) - 1);
                    best[sizeof(best) - 1] = '\0';
                }
            }
        }
        while (FIO_FindNextEx(dirent, file) == 0);
        FIO_FindClose(dirent);
    }
    free(file);

    if (!best[0]) return -2;
    strncpy(out_name, best, cap - 1);
    out_name[cap - 1] = '\0';
    return 0;
}

static char fp_logbuf[1024];

static void fp_log_line(const char *msg)
{
    size_t used = strlen(fp_logbuf);
    size_t need = strlen(msg) + 2;
    FILE *f;

    if (used + need < sizeof(fp_logbuf))
    {
        memcpy(fp_logbuf + used, msg, strlen(msg));
        used += strlen(msg);
        fp_logbuf[used++] = '\n';
        fp_logbuf[used] = '\0';
    }
    f = FIO_CreateFile("ML/LOGS/FSPOST.LOG");
    if (!f) return;
    FIO_WriteFile(f, fp_logbuf, (int)strlen(fp_logbuf));
    FIO_CloseFile(f);
}

static void fp_worker_task(void *wait_flush)
{
    const char *dir = fp_dcim_dir();
    char fname[32], in_path[64], out_path[64], logb[160];
    int ow = 0, oh = 0;
    uint32_t ms = 0;
    int rc;

    /* When triggered automatically right after a shot, wait briefly in this
     * background task (non-blocking to shoot_task!) so Canon finishes closing
     * the JPG on SD. */
    if (wait_flush)
        msleep(900);

    if (fp_find_latest_jpg(dir, fname, sizeof(fname)) != 0)
    {
        snprintf(fp_last_msg, sizeof(fp_last_msg), "No IMG_*.JPG");
        snprintf(logb, sizeof(logb), "dir=%s err=no_jpg\n", dir);
        fp_log_line(logb);
        NotifyBox(3000, "Post-Shot: No IMG_*.JPG in %s", dir);
        fp_busy = 0;
        return;
    }

    snprintf(in_path, sizeof(in_path), "%s/%s", dir, fname);
    snprintf(out_path, sizeof(out_path), "%s/XP_%s", dir, fname + 4);

    NotifyBox(2500, "Processing %s...", fname);
    rc = fp_process_file(in_path, out_path, &ow, &oh, &ms);
    snprintf(logb, sizeof(logb), "in=%s out=%s rc=%d size=%dx%d ms=%d\n",
             in_path, out_path, rc, ow, oh, (int)ms);
    fp_log_line(logb);

    if (rc == 0)
    {
        snprintf(fp_last_msg, sizeof(fp_last_msg), "OK %dx%d (%dms)", ow, oh, (int)ms);
        NotifyBox(3500, "Saved XP_%s\n%dx%d in %d ms", fname + 4, ow, oh, (int)ms);
    }
    else
    {
        snprintf(fp_last_msg, sizeof(fp_last_msg), "ERR rc=%d", rc);
        NotifyBox(3500, "Post-Shot failed (rc=%d)\nSee ML/LOGS/FSPOST.LOG", rc);
    }
    fp_busy = 0;
}

static void fp_sel_run(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    fp_log_line("select fired");
    if (fp_busy)
    {
        NotifyBox(1500, "Post-Shot busy...");
        return;
    }
    /* A 24 MP software JPEG decode+look+encode needs the CPU for itself. With
     * LiveView streaming the background task is starved by Canon's real-time
     * tasks (measured: minutes instead of seconds) and the SD I/O also risks the
     * INT-10h assert, so refuse and say how to proceed. */
    if (lv)
    {
        fp_log_line("select refused: LiveView is streaming - turn LV off first");
        NotifyBox(3500, "Tat LiveView roi chay lai\n\nLV chiem CPU -> cham nhieu lan\nva de INT-10h");
        return;
    }
    fp_busy = 1;                 /* claim before the task exists */
    void *t = (void *)(uintptr_t)task_create("fspost_run", 0x1e, 0x2000, fp_worker_task, (void *)0);
    if (!t)
    {
        /* Fallback: run in the menu callback. The menu is already closing, so
         * the GUI freeze lasts only as long as the conversion. Better than
         * silently doing nothing, which is what happened on the camera. */
        fp_log_line("task_create FAILED - running inline");
        NotifyBox(1200, "Post-Shot: running inline...");
        fp_worker_task(0);
    }
}

static MENU_UPDATE_FUNC(fp_upd_run)
{
    MENU_SET_VALUE("%s", fp_busy ? "Working..." : fp_last_msg);
}

static void fp_selftest(void)
{
    const char *dir = fp_dcim_dir();
    uint32_t sz = 0;
    int ow = 0, oh = 0;
    uint32_t ms = 0;
    char in_p[64], out_p[64], b[128];
    int rc, n;
    FILE *f;

    if (FIO_GetFileSize("ML/SETTINGS/FSPOST_TEST.RUN", &sz) != 0) return;

    snprintf(in_p, sizeof(in_p), "%s/TEST_IN.JPG", dir);
    snprintf(out_p, sizeof(out_p), "%s/XP_OUT.JPG", dir);
    snprintf(b, sizeof(b), "selftest dir=%s", dir);
    fp_log_line(b);
    rc = fp_process_file(in_p, out_p, &ow, &oh, &ms);
    snprintf(b, sizeof(b), "selftest rc=%d out=%dx%d ms=%d", rc, ow, oh, (int)ms);
    fp_log_line(b);
    (void)n; (void)f;
}

/* N5: the DCIM directory was being listed every second for the whole time
 * LiveView streams, which is exactly the kind of synchronous FAT32 I/O that
 * makes Canon miss the INT-10h deadline. The shutter counter property tells us
 * when a picture was actually taken, so the scan now only runs after a shot. */
static volatile int fp_shot_pending;
static volatile uint32_t fp_shot_ms;
static int fp_logged_defer;      /* one log line per shot for the safety gate */

PROP_HANDLER(0x12000001)   /* PROP_MECHA_COUNTER */
{
    static int have, last;
    int shots = (int)buf[0];

    if (!have) { have = 1; last = shots; return; }
    /* Only a real change counts; the property is re-broadcast on setting changes. */
    if (shots != last)
    {
        last = shots;
        fp_shot_ms = get_ms_clock();
        fp_shot_pending = 1;
        fp_logged_defer = 0;     /* a new shot may log its deferral again */
    }
}

static unsigned int fp_shoot_cbr(unsigned int ctx)
{
    static uint32_t last_poll_ms = 0;
    uint32_t now = get_ms_clock();
    const char *dir;
    char latest[32];
    (void)ctx;

    if (!fp_auto || fp_busy) return 0;
    if (fp_aspect == 0 && fp_grain == 0 && fp_halation == 0) return 0;

    /* CRASH05 (2026-12-12 01:12): INT-10h while fspost read a 3 MB JPEG and wrote
     * its result during LiveView at 50 fps (SensorDriverState.c:2858, miss=42).
     * A full photo decode+encode is far too much synchronous SD I/O for that
     * deadline, so the job is only started when Canon is not streaming fast:
     * recording always defers, and LV above 30 fps defers unless explicitly
     * allowed. The pending flag stays set, so the job still runs at the next
     * safe moment instead of being lost. */
    if (RECORDING || (lv && !fp_lvrun))
    {
        /* The 5 s wait for the JPG below must start when the job may run, not at
         * the shutter press, or every deferred shot times out unprocessed. */
        fp_shot_ms = now;
    }
    if (RECORDING)
    {
        if (!fp_logged_defer) { fp_log_line("auto shot deferred: RECORDING"); fp_logged_defer = 1; }
        return 0;
    }
    if (lv && !fp_lvrun)
    {
        if (!fp_logged_defer)
        {
            fp_log_line("auto shot deferred: LiveView is streaming (file job, no LV work)");
            fp_logged_defer = 1;
        }
        return 0;                       /* pending stays set; retried when LV stops */
    }
    /* No shot since the last pass -> nothing to look for, no SD access at all. */
    if (!fp_shot_pending) return 0;
    if (now - last_poll_ms < 400u) return 0;
    last_poll_ms = now;
    /* Do NOT clear the flag yet: the JPG may not be on the card when the shutter
     * counter changes (review N11). It is cleared when a newer file is seen, or
     * after 5 s so a failed write cannot leave the module retrying forever. */
    if ((uint32_t)(now - fp_shot_ms) > 5000u)
    {
        fp_log_line("auto shot: no newer JPG after 5 s - giving up");
        fp_shot_pending = 0;
        return 0;
    }

    dir = fp_dcim_dir();
    if (fp_find_latest_jpg(dir, latest, sizeof(latest)) != 0)
        return 0;

    /* Baseline is taken in MODULE_INIT when !lv (review N10), so a not-yet-seen
     * state here means the card was not readable then: adopt the current newest
     * file as baseline once, so old pictures are not reprocessed. */
    if (!fp_seen_init)
    {
        strncpy(fp_last_seen, latest, sizeof(fp_last_seen) - 1);
        fp_last_seen[sizeof(fp_last_seen) - 1] = '\0';
        fp_seen_init = 1;
        fp_log_line("auto shot: baseline adopted (no init scan)");
        return 0;
    }

    if (strcmp(latest, fp_last_seen) > 0)
    {
        strncpy(fp_last_seen, latest, sizeof(fp_last_seen) - 1);
        fp_last_seen[sizeof(fp_last_seen) - 1] = '\0';
        fp_shot_pending = 0;
        fp_busy = 1;
        fp_log_line("auto_shot triggered (bg)");
        /* Non-blocking background task (prio 0x1e) so shooting & LiveView stay 100% responsive */
        void *t = (void *)(uintptr_t)task_create("fspost_bg", 0x1e, 0x3000, fp_worker_task, (void *)(uintptr_t)1);
        if (!t)
        {
            fp_log_line("auto_shot bg task_create FAILED - running inline");
            fp_worker_task((void *)1);
        }
    }
    return 0;
}

static struct menu_entry fspost_sub_menu[] = {
    {
        .name   = "Auto after shot",
        .priv   = &fp_auto,
        .max    = 1,
        .help   = "Automatically create XP_xxxx.JPG after each new photo.",
    },
    {
        .name   = "Post Aspect (JPG)",
        .priv   = &fp_aspect,
        .max    = 7,
        .choices = fp_aspect_names,
        .help   = "Target aspect ratio for XP_xxxx.JPG (keeps original JPG+CR3).",
    },
    {
        .name   = "Post Film Grain",
        .priv   = &fp_grain,
        .max    = 3,
        .choices = fp_grain_names,
        .help   = "Organic film grain added to XP_xxxx.JPG.",
    },
    {
        .name   = "Post Halation",
        .priv   = &fp_halation,
        .max    = 3,
        .choices = fp_hal_names,
        .help   = "Warm red-orange highlight bloom (CineStill style).",
    },
    {
        .name   = "Process latest JPG",
        .select = fp_sel_run,
        .update = fp_upd_run,
        .help   = "Crop + Grain + Halation on newest IMG_*.JPG -> XP_*.JPG.",
    },
    MENU_EOL,
};

static struct menu_entry fspost_menu[] = {
    {
        .name = "Film Post",
        .select = menu_open_submenu,
        .help = "XP_xxxx.JPG post-processing: aspect, grain, halation.",
        .children = fspost_sub_menu,
    },
};

/* CPU identity probe (safe on any ARMv5+): MIDR tells us the core, which decides
 * whether NEON optimisations are allowed. Logged once at boot so one card cycle
 * answers "is this an A9/A53 (NEON) or something without it". */
static uint32_t fp_cpuid_midr(void)
{
    uint32_t v = 0;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(v));
    return v;
}

static unsigned int fspost_init(void)
{
    {
        uint32_t m = fp_cpuid_midr();
        char b[96];
        snprintf(b, sizeof(b), "cpuid midr=%08X imp=%02X var=%X part=%03X rev=%X",
                 (unsigned)m, (unsigned)((m >> 24) & 0xFFu), (unsigned)((m >> 20) & 0xFu),
                 (unsigned)((m >> 4) & 0xFFFu), (unsigned)(m & 0xFu));
        fp_log_line(b);
    }
    /* ZERO task_create() in MODULE_INIT; never touch SD when LV is already up! */
    if (!lv)
    {
        const char *dir = fp_dcim_dir();
        if (fp_find_latest_jpg(dir, fp_last_seen, sizeof(fp_last_seen)) == 0)
            fp_seen_init = 1;      /* baseline: old shots are not reprocessed (N10) */
        fp_selftest();
    }
    menu_add("Film", fspost_menu, COUNT(fspost_menu));
    return 0;
}

static unsigned int fspost_deinit(void)
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(fspost_init)
    MODULE_DEINIT(fspost_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SHOOT_TASK, fp_shoot_cbr, 0)
MODULE_CBRS_END()

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(0x12000001)   /* PROP_MECHA_COUNTER */
MODULE_PROPHANDLERS_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(fp_auto)
    MODULE_CONFIG(fp_lvrun)
    MODULE_CONFIG(fp_scale)
    MODULE_CONFIG(fp_aspect)
    MODULE_CONFIG(fp_grain)
    MODULE_CONFIG(fp_halation)
    MODULE_CONFIG(fp_quality)
MODULE_CONFIGS_END()
