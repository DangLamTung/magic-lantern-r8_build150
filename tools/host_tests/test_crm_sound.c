/* Host test: sound and picture of a .CRM clip that is split into several files, and the gaps that a
 * slow shutter leaves (modules/raw_video/mlv_lite/crm_rec.c, crx_pace.h).
 *
 *   gcc -O1 -Wall -Wno-unused-function -fsanitize=address,undefined -o /tmp/t tools/host_tests/test_crm_sound.c && /tmp/t
 *
 * Sample n of the recording has the value n. The writer runs behind the camera, as it does with a
 * slow card, so sound reaches a file before its frames. Checked: each file has sound for exactly its
 * frames, starting with the sample that belongs to the first one, without added silence. */
#define _FILE_OFFSET_BITS 64
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define CRM_HOST_TEST
#define CRM_DATA_DIR "modules/raw_video/mlv_lite/crm/"
#ifdef __APPLE__
/* Apple's assembler has no .pushsection .rodata: use Mach-O section syntax */
#define CRM_INCBIN_H
#define CRM_INCBIN(name, size, file) \
    extern const uint8_t name[size]; \
    __asm__(".section __TEXT,__const\n" \
            ".balign 4\n" \
            "_" #name ":\n" \
            ".incbin \"" CRM_DATA_DIR file "\", 0, " #size "\n" \
            ".balign 4\n");
#endif
#define CRM_BARRIER()
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define ABS(a) ((a) > 0 ? (a) : -(a))
#define COERCE(x,lo,hi) MAX(MIN(x, hi), lo)
static int FIO_WriteFile(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f); }
static int FIO_ReadFile(FILE *f, void *p, size_t n) { return fread(p, 1, n, f); }
static int64_t FIO_SeekSkipFile(FILE *f, int64_t pos, int whence) { return fseeko(f, pos, whence) ? -1 : ftello(f); }
static int FIO_ReadFileIBus(FILE *f, uint64_t ibus, size_t n);
#include "../../modules/raw_video/mlv_lite/crm_rec.c"
#include "../../modules/raw_video/mlv_lite/crx_pace.h"

#define BLOCK   24000       /* Canon delivers half a second at a time */
#define FIRST   1002        /* sample that belongs to frame 0 */
#define CRM_EXTRA_IBUS 0x340000000ULL

static uint8_t extra_mem[CRM_CARRY_EXTRA];
static int extra_fail;      /* make FIO_ReadFileIBus fail */
static int extra_mode;      /* 0: no extra area, 1: working, 2: failing reads */

static int FIO_ReadFileIBus(FILE *f, uint64_t ibus, size_t n)
{
    if (extra_fail) return -1;
    if (ibus < CRM_EXTRA_IBUS || ibus + n > CRM_EXTRA_IBUS + CRM_CARRY_EXTRA) return -1;
    return fread(extra_mem + (size_t)(ibus - CRM_EXTRA_IBUS), 1, n, f);
}

static int FIO_WriteFileIBus(FILE *f, uint64_t ibus, size_t n)
{
    if (ibus < CRM_EXTRA_IBUS || ibus + n > CRM_EXTRA_IBUS + CRM_CARRY_EXTRA) return -1;
    return fwrite(extra_mem + (size_t)(ibus - CRM_EXTRA_IBUS), 1, n, f);
}

static FILE *file;
static int64_t written;
static uint32_t block[BLOCK];
static int64_t heard;       /* samples taken from the camera */

static int64_t put(const void *p, int bytes)
{
    int64_t at = written;
    assert(fwrite(p, 1, bytes, file) == (size_t) bytes);
    written += bytes;
    return at;
}

/* like crm_audio_write() */
static void sound(int64_t until, int which)
{
    int bytes;
    void *chunk;
    while (1)
    {
        while ((chunk = crm_rec_sound_chunk(&bytes, which == CRM_SOUND_FILE ? CRM_SOUND_FILE : CRM_SOUND_FULL)))
            crm_rec_sound_written(put(chunk, bytes));
        if (which == CRM_SOUND_FILE && crm_rec_sound_complete()) return;
        if (heard + BLOCK > until)
        {
            if (which != CRM_SOUND_FULL)
                while ((chunk = crm_rec_sound_chunk(&bytes, CRM_SOUND_ALL))) crm_rec_sound_written(put(chunk, bytes));
            return;
        }
        for (int i = 0; i < BLOCK; i++) block[i] = (uint32_t)(heard + i);
        heard += BLOCK;
        crm_rec_sound_put(block, sizeof(block), (int)(-(int64_t) FIRST * 125 / 6));
    }
}

static uint32_t swap16(uint32_t v) { return (v & 0x00FF00FF) << 8 | (v >> 8 & 0x00FF00FF); }

/* the file is finished: sounds[] and frames[] are what went into its header */
static void check_file(int first, int iso)
{
    int count = next_number - first;
    assert(frame_n == count);
    assert((int) movie.iso == iso);
    int64_t want = sound_pos(first), end = sound_pos(first + count), silent = 0;
    for (int i = 0; i < sound_n; i++)
    {
        static uint32_t s[SOUND_SAMPLES];
        assert(sounds[i].samples <= SOUND_SAMPLES);
        fseeko(file, (int64_t) sounds[i].sector << 9, SEEK_SET);
        assert(fread(s, 4, sounds[i].samples, file) == sounds[i].samples);
        for (uint32_t k = 0; k < sounds[i].samples; k++, want++)
        {
            if (swap16(s[k]) == 0 && want + FIRST != 0) silent++;
            else assert(swap16(s[k]) == (uint32_t)(want + FIRST));
        }
    }
    assert(want == end);
    assert(!silent);
    printf("  frames %d..%d, %d sound chunks\n", first, next_number - 1, sound_n);
}

static void next_file(int stopped, int first, int iso, int64_t now)
{
    if (!stopped && !crm_rec_sound_complete()) sound(now + 2 * BLOCK, CRM_SOUND_FILE);
    assert(crm_rec_finish(file, written));
    check_file(first, iso);
    FILE *old = file;
    crm_rec_carry_load(old);
    if (crm_rec_carry_left()) crm_rec_carry_load_extra(old);
    if (extra_mode == 1) assert(!crm_rec_carry_left());
    if (!crm_rec_carry_left())
    {
        fclose(old);
        old = 0;
    }
    file = tmpfile();
    written = crm_rec_open(file);
    assert(written == CRM_REGION);
    int bytes;
    const void *p;
    if ((p = crm_rec_carry(&bytes))) crm_rec_carry_written(put(p, bytes));
    uint64_t ibus = 0;
    if ((bytes = crm_rec_carry_extra(&ibus)))
    {
        int64_t at = written;
        assert((int)(ibus >> 32) == 3);
        assert(FIO_WriteFileIBus(file, ibus, bytes) == bytes);
        written += bytes;
        crm_rec_carry_written(at);
    }
    if (old) crm_rec_carry_load(old);
    while ((p = crm_rec_carry(&bytes)))
    {
        crm_rec_carry_written(put(p, bytes));
        if (old) crm_rec_carry_load(old);
    }
    if (old) fclose(old);
}

/* late: frames that wait in memory. slow_from..slow_to: frames of double length. lost: this one is missing */
static void clip(const char *name, int fps, int frames_total, int per_file, int late, int slow_from, int slow_to, int lost)
{
    printf("%s%s\n", name, extra_mode == 1 ? " (DRAM Ch3 carry)" : extra_mode == 2 ? " (DRAM Ch3 read fails)" : "");
    static uint8_t mem[CRM_REC_MEM] __attribute__((aligned(64)));
    static uint32_t cmp1[24] = { 0x000010FF };
    struct crm_rec_info info = { .width = 6016, .height = 3400, .fps_x1000 = fps, .expo = { 100, 20000, 280 } };
    assert(!crm_rec_init(mem, &info));
    if (extra_mode) crm_rec_set_extra(CRM_EXTRA_IBUS, CRM_CARRY_EXTRA);
    extra_fail = extra_mode == 2;
    assert(crm_rec_set_cmp1(cmp1, 88));
    int period = crm_rec_period_us();

    /* the camera: times and numbers */
    int *number = malloc(frames_total * sizeof(int));
    double *time = malloc(frames_total * sizeof(double));
    struct crx_pace pace;
    double t = 0;
    for (int i = 0; i < frames_total; i++)
    {
        time[i] = t;
        uint32_t us = ((uint32_t) t + (i * 7919) % 900) & CRX_PACE_TIMER;       /* with jitter */
        if (i) crx_pace_frame(&pace, us, 0, period);
        else crx_pace_start(&pace, us);
        number[i] = i + pace.extra;
        assert(ABS(number[i] * (double) period - t) < period * 0.6);       /* picture and sound stay together */
        t += i >= slow_from && i < slow_to ? 2 * period : period;
    }

    file = tmpfile();
    written = crm_rec_open(file);
    heard = 0;
    int first = 0, in_file = 0, encoded = 0, iso = 100, ended = 0;
    static uint8_t frame[36864];
    for (int i = 0; i < frames_total; i++)
    {
        int newest = MIN(i + late, frames_total - 1);
        int64_t now = (int64_t)(time[newest] * 0.048) + FIRST;
        for (; encoded <= newest; encoded++)
        {
            struct crm_expo e = { 100 + encoded * 3, 20000, 280 };   /* Auto ISO: every frame is different */
            crm_rec_prefix(number[encoded], &e);
        }
        if (i == lost) continue;
        /* REC was pressed: as in mlv_lite, all of the sound is written first, then the frames */
        if (newest == frames_total - 1 && i && !ended)
        {
            sound(now + 48000, CRM_SOUND_ALL);
            ended = 1;
        }
        if (in_file == per_file)
        {
            next_file(ended, first, iso, now);
            first = next_number;
            in_file = 0;
        }
        if (!in_file) iso = 100 + i * 3;
        crm_rec_add_frame(number[i], put(frame, sizeof(frame)), 1000);
        in_file++;
        if (!ended && heard + BLOCK <= now) sound(now, CRM_SOUND_FULL);
    }
    assert(crm_rec_finish(file, written));
    check_file(first, iso);
    int repeated, n = crm_rec_frames(&repeated);
    assert(n == number[frames_total - 1] + 1);
    char text[600];
    assert(crm_rec_report(text, sizeof(text)) < (int) sizeof(text) - 1);
    fclose(file);
    free(number);
    free(time);
}

static void test_pace(void)
{
    struct crx_pace p;
    /* 10 hours with a clock that is 0.1% off: nothing added */
    crx_pace_start(&p, 0);
    for (uint32_t i = 1; i < 900000; i++) crx_pace_frame(&p, i * 40040u, 0, 40000);
    assert(p.extra == 0);
    /* lost frames have numbers already */
    crx_pace_start(&p, 0);
    crx_pace_frame(&p, 120000, 2, 40000);
    assert(p.extra == 0);
    crx_pace_frame(&p, 280000, 1, 40000);
    assert(p.extra == 2);
    /* 1.5 periods: every second frame twice */
    crx_pace_start(&p, 0);
    for (uint32_t i = 1; i <= 100; i++) crx_pace_frame(&p, i * 60000, 0, 40000);
    assert(ABS(p.extra - 50) <= 1);
    printf("PASS test_pace\n");
}

static void clip_modes(const char *name, int fps, int frames_total, int per_file, int late, int slow_from, int slow_to, int lost)
{
    for (extra_mode = 0; extra_mode < 3; extra_mode++)
    {
        clip(name, fps, frames_total, per_file, late, slow_from, slow_to, lost);
    }
}

int main(void)
{
    enum { NO = -1 };
    test_pace();
    clip_modes("one file, writer up to date", 25000, 300, 1000, 1, NO, NO, NO);
    clip_modes("three files, 6 s behind (M30-2247)", 25000, 1000, 400, 152, NO, NO, NO);
    clip_modes("29.97p, 6 s behind", 29970, 1000, 333, 180, NO, NO, NO);
    clip_modes("split after REC was pressed, 10 s behind", 25000, 700, 500, 250, NO, NO, NO);
    clip_modes("three splits in the backlog", 25000, 600, 90, 300, NO, NO, NO);
    clip_modes("shutter 1/13 for a while", 25000, 900, 400, 100, 250, 420, NO);
    clip_modes("first frame of file 2 lost", 25000, 900, 400, 150, NO, NO, 400);
    clip_modes("frame lost inside a file", 25000, 500, 1000, 10, NO, NO, 123);
    clip_modes("30 s behind at the end", 25000, 1600, 900, 750, NO, NO, NO);
    clip_modes("30 s behind, two splits", 29970, 1600, 750, 800, NO, NO, NO);
    clip_modes("50p, 10 s behind, two splits", 50000, 1000, 400, 500, NO, NO, NO);
    clip_modes("50p, 20 s behind, two splits", 50000, 1800, 700, 1000, NO, NO, NO);
    clip_modes("50p, 33 s behind, two splits", 50000, 2800, 1000, 1650, NO, NO, NO);
    printf("ALL CRM SOUND TESTS PASSED\n");
    return 0;
}
