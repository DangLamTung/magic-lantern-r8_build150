/* Host test for .CRM recording (modules/raw_video/mlv_lite/crm_rec.c).
 *
 *   gcc -O2 -Wall -o /tmp/test_crm tools/host_tests/test_crm.c && /tmp/test_crm OUT_DIR
 *
 * Writes files the way mlv_lite does (groups of frames, lost frames, sound in half-second
 * blocks, a new file in the middle) and reads them back through their own tables.
 * With -DR6_ORIGINAL='"/path/to/magiclantern-eosr/modules/crmraw/crm_writer.h"' and
 * tools/host_tests/crm_r6.c, the header is also compared with the unchanged R6 writer.
 */
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define CRM_HOST_TEST
#define CRM_BARRIER()
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define ABS(a) ((a) > 0 ? (a) : -(a))
#define COERCE(x,lo,hi) MAX(MIN(x, hi), lo)
static int FIO_WriteFile(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f); }
static int64_t FIO_SeekSkipFile(FILE *f, int64_t pos, int whence) { return fseeko(f, pos, whence) ? -1 : ftello(f); }
#include "../../modules/raw_video/mlv_lite/crm_rec.c"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* ---- reader: only what the boxes say ---- */
struct track { char type[5]; uint32_t n, *size, one_size, chunks, runs; uint64_t *at; uint32_t *run; };
struct file { uint8_t *d; uint64_t n; struct track t[8]; int tracks; uint64_t mdat, mdat_end; };
static uint32_t b32(const uint8_t *p) { return crm_rd_be32(p); }
static uint64_t b64(const uint8_t *p) { return (uint64_t) b32(p) << 32 | b32(p + 4); }

static void boxes(struct file *f, uint64_t at, uint64_t end)
{
    while (at < end)
    {
        uint64_t size = b32(f->d + at), h = 8;
        const char *type = (char *) f->d + at + 4;
        if (size == 1) { size = b64(f->d + at + 8); h = 16; }
        if (size < h || size > end - at) { failures++; printf("FAIL box %.4s at %llu\n", type, (long long) at); return; }
        uint8_t *b = f->d + at + h;
        if (!memcmp(type, "trak", 4)) memset(&f->t[f->tracks++], 0, sizeof(f->t[0]));
        struct track *t = f->tracks ? &f->t[f->tracks - 1] : 0;
        if (!memcmp(type, "moov", 4) || !memcmp(type, "trak", 4) || !memcmp(type, "mdia", 4) ||
            !memcmp(type, "minf", 4) || !memcmp(type, "stbl", 4)) boxes(f, at + h, at + size);
        else if (t && !memcmp(type, "hdlr", 4) && !t->type[0]) memcpy(t->type, b + 8, 4);
        else if (t && !memcmp(type, "stsz", 4))
        {
            t->one_size = b32(b + 4); t->n = b32(b + 8);
            t->size = calloc(t->n + 1, 4);
            for (uint32_t i = 0; i < t->n; i++) t->size[i] = t->one_size ? t->one_size : b32(b + 12 + 4 * i);
        }
        else if (t && !memcmp(type, "co64", 4))
        {
            t->chunks = b32(b + 4); t->at = calloc(t->chunks + 1, 8);
            for (uint32_t i = 0; i < t->chunks; i++) t->at[i] = b64(b + 8 + 8 * i);
        }
        else if (t && !memcmp(type, "stsc", 4))
        {
            t->runs = b32(b + 4); t->run = calloc(t->runs + 1, 12);
            for (uint32_t i = 0; i < 3 * t->runs; i++) t->run[i] = b32(b + 8 + 4 * i);
        }
        else if (!memcmp(type, "mdat", 4)) { f->mdat = at + h; f->mdat_end = at + size; }
        at += size;
    }
}

static struct file load(const char *path)
{
    struct file f;
    memset(&f, 0, sizeof(f));
    FILE *in = fopen(path, "rb");
    if (!in) { perror(path); exit(1); }
    fseeko(in, 0, SEEK_END); f.n = ftello(in); rewind(in);
    f.d = malloc(f.n);
    if (fread(f.d, 1, f.n, in) != f.n) exit(1);
    fclose(in);
    boxes(&f, 0, f.n);
    return f;
}

static struct track *find(struct file *f, const char *type)
{
    for (int i = 0; i < f->tracks; i++) if (!memcmp(f->t[i].type, type, 4)) return &f->t[i];
    return 0;
}

/* ---- writer, like mlv_lite ---- */
static uint32_t frame_bytes(int number) { return 112 + 8 * ((number * 7919u) % 20000 + 1000); }
static uint8_t frame_byte(int number, int i) { return (uint8_t)(number * 31 + i * 7 + (i >> 8)); }
/* the sound counts samples since the first frame: left = low half, right = high half */
static uint32_t sample_at(int64_t pos) { return (uint32_t) pos + 0x01020304; }

static const struct crm_rec_info info = {
    1920, 1080, 25003, 800, 20000, 280, 40, 0x1030, "EF40mm f/2.8 STM", 2026, 12, 24, 0, 40, 59 };

static int64_t write_all(FILE *f, int64_t pos, const void *p, int n)
{
    CHECK(pos % 512 == 0 && n % 512 == 0);
    CHECK(FIO_WriteFile(f, p, n) == n);
    return pos + n;
}

static int64_t write_sound(FILE *f, int64_t pos, int end)
{
    int bytes; void *c;
    while ((c = crm_rec_sound_chunk(&bytes, end)))
    {
        int64_t at = pos;
        pos = write_all(f, pos, c, bytes);
        crm_rec_sound_written(at);
    }
    return pos;
}

static void check_file(const char *path, int first, int frames, const uint8_t *lost, int sound, int sound_may_be_silent)
{
    struct file f = load(path);
    CHECK(f.mdat == CRM_REGION && f.mdat_end == f.n);
    struct track *v = find(&f, "vide"), *s = find(&f, "soun"), *m = find(&f, "meta"), *tc = find(&f, "tmcd");
    CHECK(v && m && tc && !s == !sound);
    if (!v || !m || !tc) return;
    CHECK((int) v->n == frames && (int) v->chunks == frames && (int) m->chunks == frames && (int) tc->chunks == frames);
    for (int i = 0, shown = first; i < frames; i++)
    {
        if (!lost[first + i]) shown = first + i;
        CHECK(v->size[i] == frame_bytes(shown));
        CHECK(b32(f.d + tc->at[i]) == (uint32_t) shown);
        CHECK(m->at[i] == tc->at[i] + 8 && v->at[i] == tc->at[i] + CRM_CRX_AT);
        for (uint32_t k = 0; k < v->size[i]; k += 97)
            if (f.d[v->at[i] + k] != frame_byte(shown, k)) { CHECK(!"frame data"); break; }
    }
    if (s)
    {
        int64_t at = (int64_t) first * 1920, wrong = 0, silent = 0, total = 0;
        for (uint32_t c = 0, r = 0; c < s->chunks; c++)
        {
            while (r + 1 < s->runs && s->run[3 * r + 3] <= c + 1) r++;
            for (uint32_t k = 0; k < s->run[3 * r + 1]; k++, at++, total++)
            {
                const uint8_t *p = f.d + s->at[c] + 4 * k;
                uint32_t le = p[1] | p[0] << 8 | p[3] << 16 | (uint32_t) p[2] << 24;
                if (!le) silent++;
                else if (le != sample_at(at)) wrong++;
            }
        }
        CHECK(total == s->n);
        CHECK(!wrong);
        CHECK(sound_may_be_silent || !silent);
        CHECK(total <= frames * 1920 && (sound_may_be_silent || total > frames * 1920 - 48000));
        printf("  sound: %lld samples, %lld silent, %lld wrong; picture %d\n", (long long) total,
               (long long) silent, (long long) wrong, frames * 1920);
    }
    for (int i = 0; i < f.tracks; i++) { free(f.t[i].size); free(f.t[i].at); free(f.t[i].run); }
    free(f.d);
}

/* sound_us: first sample relative to the first frame. split: new file at this frame.
 * behind: frames by which writing is late, seen from the sound */
static void clip(const char *dir, const char *name, int frames, int sound, int sound_us, int split, int behind)
{
    char path[2][300];
    snprintf(path[0], 300, "%s/%s.CRM", dir, name);
    snprintf(path[1], 300, "%s/%s_2.CRM", dir, name);
    printf("%s: %d frames\n", name, frames);
    void *mem = aligned_alloc(64, CRM_REC_MEM);
    memset(mem, 0xEE, CRM_REC_MEM);
    CHECK(!crm_rec_init(mem, &info));
    uint8_t cmp1[64] = { 0xFF, 0x10, 0, 60 };
    crm_be32(cmp1 + 8, 1920); crm_be32(cmp1 + 12, 1080);
    CHECK(crm_rec_set_cmp1((void *) cmp1, 64) && !crm_rec_set_cmp1((void *) cmp1, 52));

    FILE *f = fopen(path[0], "wb+");
    int64_t pos = crm_rec_open(f), snd_pos = (int64_t) sound_us * 48 / 1000;
    uint8_t *lost = calloc(frames, 1), *buf = calloc(1, 64 << 20);
    static uint32_t pcm[24000];
    for (int i = 1; i < frames - 1; i++) lost[i] = i != split && i != split - 1 && rnd() % 20 == 0;

    for (int i = 0; i < frames; )
    {
        while (sound && crm_rec_sound_ready() && snd_pos + 24000 <= (int64_t)(i + behind) * 1920)
        {
            for (int k = 0; k < 24000; k++) pcm[k] = sample_at(snd_pos + k);
            snd_pos += 24000;
            crm_rec_sound_put(pcm, sizeof(pcm), sound_us);
            pos = write_sound(f, pos, 0);
        }
        /* a group of frames, with empty blocks for the lost ones */
        int n = 1 + rnd() % 12, size = 0;
        n = MIN(n, frames - i);
        if (split && i < split && i + n > split) n = split - i;
        if (split && i == split)
        {
            CHECK(crm_rec_finish(f, pos) == split);
            fclose(f);
            f = fopen(path[1], "wb+");
            pos = crm_rec_open(f);
        }
        for (int k = i; k < i + n; k++)
        {
            if (lost[k]) { memcpy(buf + size, "NULL", 4); size += 512; continue; }
            memcpy(buf + size, crm_rec_prefix(k), CRM_FRAME_CRX);
            for (uint32_t j = 0; j < frame_bytes(k); j++) buf[size + CRM_FRAME_CRX + j] = frame_byte(k, j);
            size += (CRM_FRAME_CRX + frame_bytes(k) + 4 + 511) & ~511;
        }
        int64_t at = pos;
        pos = write_all(f, pos, buf, size);
        for (int k = i; k < i + n; k++)
        {
            if (lost[k]) { at += 512; continue; }
            crm_rec_add_frame(k, at, frame_bytes(k));
            at += (CRM_FRAME_CRX + frame_bytes(k) + 4 + 511) & ~511;
        }
        i += n;
    }
    if (sound) pos = write_sound(f, pos, 1);
    CHECK(crm_rec_finish(f, pos) == frames - split);
    CHECK(!crm_rec_error());
    fclose(f);
    char text[600];
    crm_rec_report(text, sizeof(text));
    printf("  %s", text);

    check_file(path[0], 0, split ? split : frames, lost, sound, sound_us > 0 || behind || split);
    if (split) check_file(path[1], split, frames - split, lost, sound, 1);
    free(lost); free(buf); free(mem);
}

#ifdef R6_ORIGINAL
int r6_header(uint8_t *out, uint32_t n, const uint32_t *sizes, const uint32_t *snd, const void *cfg,
              uint32_t scale, uint32_t delta, uint32_t fps, uint32_t qt, uint32_t iso, const char *d,
              const void *shot, uint64_t file_bytes);

static void compare_r6(int n, int sound)
{
    uint32_t *sizes = calloc(n, 4), *samples = calloc(n, 4);
    struct crm_frame *fr = calloc(n, sizeof(*fr));
    struct crm_sound *sn = calloc(n, sizeof(*sn));
    uint64_t at = CRM_REGION;
    uint32_t sn_n = 0;
    for (int i = 0; i < n; i++)
    {
        sizes[i] = 1000 + rnd() % 3000000;
        samples[i] = i % 5 == 4 ? 0 : 1900 + rnd() % 3;
        fr[i] = (struct crm_frame) { sizes[i], at / 512 };
        at += (CRM_CRX_AT + sizes[i] + 511) & ~511u;
        if (sound && samples[i])
        {
            sn[sn_n++] = (struct crm_sound) { samples[i], at / 512 };
            at += (samples[i] * 4 + 511) & ~511u;
        }
    }
    uint8_t cfg[64];
    for (int i = 0; i < 64; i++) cfg[i] = i;
    struct crm_shot sh = { .exp_num = 1, .exp_den = 50, .tv8 = 45, .av8 = 24, .fnumber10 = 28, .focal = 40, .lens_type = 0x1030, .lens = "EF40mm f/2.8 STM" };
    struct crm_movie mv = { 1920, 1080, cfg, { 25000, 1000, 25 }, 3849252059u, 800, "2026:12:24 00:40:59", 0, &sh };
    uint8_t *a = calloc(1, CRM_REGION), *b = calloc(1, CRM_REGION);
    CHECK(r6_header(a, n, sizes, sound ? samples : 0, cfg, 25000, 1000, 25, mv.qt_time, 800, mv.date19, &sh, at));
    struct crm_tables t = { fr, sn, n, sn_n };
    CHECK(crm_header(b, CRM_REGION, &t, &mv, at));
    crm_mdat(b + CRM_REGION - 16, at);
    CHECK(!memcmp(a, b, CRM_REGION));
    printf("same as the R6 writer: %d frames, sound %d: %s\n", n, sound, memcmp(a, b, CRM_REGION) ? "NO" : "yes");
    free(a); free(b); free(sizes); free(samples); free(fr); free(sn);
}
#endif

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "/tmp";
    clip(dir, "SILENT", 250, 0, 0, 0, 0);
    clip(dir, "SOUND", 250, 1, -30000, 0, 0);       /* sound starts before the picture */
    clip(dir, "LATE", 250, 1, 70000, 0, 0);         /* ... after it */
    clip(dir, "SPLIT", 400, 1, -30000, 230, 0);     /* 4 GB limit, sound not yet written */
    clip(dir, "SPLIT2", 400, 1, -30000, 230, 60);   /* ... sound ahead of the picture */

    struct crm_rec_info x = info;
    void *mem = malloc(CRM_REC_MEM);
    const struct { int fps; const char *why; } rates[] = {
        { 23976, 0 }, { 23979, 0 }, { 24000, 0 }, { 25000, 0 }, { 29970, 0 }, { 50000, "x" }, { 0, "x" } };
    for (int i = 0; i < 7; i++)
    {
        x.fps_x1000 = rates[i].fps;
        CHECK(!crm_rec_init(mem, &x) == !rates[i].why);
        if (!rates[i].why) printf("%d -> %d/%d\n", x.fps_x1000, movie.rate.scale, movie.rate.delta);
    }
    CHECK(crm_rec_init(0, &info));
    CHECK(log2_x8(50) == 45 && log2_x8(2.8f) == 12 && log2_x8(1) == 0);
    CHECK(days_since_1904(1904, 1, 1) == 0 && days_since_1904(2026, 12, 24) == 44918);
    CHECK(days_since_1904(2028, 3, 1) == days_since_1904(2028, 2, 28) + 2);

    /* largest tables */
    crm_rec_init(mem, &info);
    FILE *f = fopen("/dev/null", "wb");
    crm_rec_open(f);
    int n = 0;
    while (!crm_rec_full()) { crm_rec_add_frame(n, CRM_REGION + n * 40960ll, 4000); n++; }
    for (int i = 0; i < MAX_GROUP - 1; i++, n++) crm_rec_add_frame(n, CRM_REGION + n * 40960ll, 4000);
    printf("frames per file: %d\n", frame_n);
    CHECK(crm_rec_finish(f, CRM_REGION + n * 40960ll) == n);
    fclose(f);
    free(mem);
#ifdef R6_ORIGINAL
    compare_r6(1, 0); compare_r6(500, 0); compare_r6(500, 1);
#endif
    printf(failures ? "%d FAILURES\n" : "all passed\n", failures);
    return failures != 0;
}
