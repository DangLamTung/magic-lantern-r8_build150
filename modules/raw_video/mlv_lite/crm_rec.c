/** .CRM recording for mlv_lite, see crm_rec.h and docs/RAW_CRAW_CRX.md. */

#include "crm_rec.h"
#include <string.h>
#include "crm/crm_writer.h"

#ifndef CRM_HOST_TEST
/* data synchronization barrier; modules are built for ARMv5, which has no dsb instruction */
#define CRM_BARRIER() __asm__ __volatile__ ("mcr p15, 0, %0, c7, c10, 4" :: "r" (0) : "memory")
extern WEAK_FUNC(ret_0) int FIO_ReadFileIBus(FILE *stream, uint64_t ibus, size_t count);
#endif

_Static_assert(CRM_FRAME_CRX == CRM_CRX_AT && CRM_CMP1_SIZE == CRM_CFG_BYTES, "crm_template.h");

#define SECTOR          512
#define MAX_FRAMES      100000                  /* per file: 66 minutes at 25p */
#define MAX_SOUNDS      12000
#define MAX_GROUP       2100                    /* frames added by one write: mlv_lite's slots */
#define SOUND_CHUNK     (188 * SECTOR)          /* half a second */
#define SOUND_SAMPLES   (SOUND_CHUNK / 4)

struct expo_change { int number; struct crm_expo e; };

/* layout of the memory from mlv_lite */
#define PREFIX_SIZE     36864
#define FRAMES_SIZE     (MAX_FRAMES * (int) sizeof(struct crm_frame))
#define SOUNDS_SIZE     (MAX_SOUNDS * (int) sizeof(struct crm_sound))
#define HEAD_SIZE       (6500 * SECTOR)
#define ZERO_SIZE       (1024 * SECTOR)         /* start of head: zero while there is carried sound after it */
#define CARRY_SIZE      (HEAD_SIZE - ZERO_SIZE) /* 14.6 s */
#define MAX_EXPO        2048                    /* more than frames can wait in memory: Auto ISO may change with each */
_Static_assert(PREFIX_SIZE >= CRM_FRAME_CRX, "prefix");
_Static_assert(HEAD_SIZE >= (int) sizeof(crm_head) + (int) CRM_PER_FRAME * MAX_FRAMES + 20 * MAX_SOUNDS
                            + (int) CRM_HEADER_EXTRA, "header");
#define EXPO_SIZE       (MAX_EXPO * (int) sizeof(struct expo_change))
_Static_assert(PREFIX_SIZE + SOUND_CHUNK + FRAMES_SIZE + SOUNDS_SIZE + HEAD_SIZE + EXPO_SIZE <= CRM_REC_MEM, "memory");

static uint8_t *prefix;
static uint8_t *sound_buf;
static struct crm_frame *frames;
static struct crm_sound *sounds;
static uint8_t *head;           /* zero while recording: also used as silence */

static struct crm_movie movie;
static struct crm_shot shot;

/* exposure of the frames: compress_task adds, the recording task looks up the first frame of a file */
static struct expo_change *expo_log;
static volatile int expo_n;
static uint8_t cmp1_copy[CRM_CMP1_MAX];
static char date[20];
static char lens[33];
static uint32_t period_us;
static uint32_t day_seconds;

static int frame_n, sound_n;    /* in this file */
static int next_number;         /* expected next frame; -1 before the first frame of the clip */

/* sound; positions are samples since frame 0 of the clip */
static struct
{
    int started;
    int64_t pos;                /* of the first sample in sound_buf */
    int fill;                   /* samples in sound_buf */
    int silence;                /* to be written before sound_buf */
    int64_t skip;               /* to be left out of what comes in next */
    int chunk;                  /* samples of the chunk that is being written */
    int chunk_silence;
    const uint32_t *in;
    int in_left;
} snd;

/* Sound is written as it comes, frames after they waited in memory. So at the end of a file it has
 * sound that belongs to the next one. first, end: chunks in sounds[] still to be read; skip: samples
 * of the first one that stay, samples: its length before it was cut. Loaded: chunks done to
 * loaded - 1, sectors from the start of their area; bytes: all of them. split: loaded after the
 * first area; extra_bytes: bytes in DRAM Ch3. */
static struct { int first, end, skip, samples, done, loaded, bytes, split, extra_bytes; } carry;

/* DRAM Ch3 area for carried sound; the CPU can't read it */
static uint64_t extra_ibus;
static int extra_size;

static struct
{
    int files, frames, repeated, sounds, silence_ms, carried_ms, header_bytes;
    const char *error;
} stat;

/* ---- clip ---------------------------------------------------------------- */

/* 8 * log2(x), rounded; x >= 1 */
static int log2_x8(float x)
{
    int n = 0;
    while (x >= 2.0f) { x /= 2.0f; n += 8; }
    while (x >= 1.0442738f) { x /= 1.0905077f; n++; }       /* 2^(1/16), 2^(1/8) */
    return n;
}

static uint32_t days_since_1904(int year, int month, int day)
{
    static const uint8_t days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    uint32_t n = (year - 1904) * 365 + (year - 1901) / 4;   /* no 29 Feb 2100 yet */
    for (int m = 1; m < month; m++) n += days[m - 1];
    if (month > 2 && year % 4 == 0) n++;
    return n + day - 1;
}

static void set_expo(struct crm_shot *to, const struct crm_expo *e)
{
    if (e->shutter_us > 0 && e->shutter_us < 1000000)
    {
        to->exp_num = 1;
        to->exp_den = (1000000 + e->shutter_us / 2) / e->shutter_us;
        to->tv8 = log2_x8(1000000.0f / e->shutter_us);
    }
    if (e->aperture_x100 >= 70 && e->aperture_x100 <= 9900)
    {
        to->fnumber10 = (e->aperture_x100 + 5) / 10;
        /* f/1 is Av 0, and 0 means unknown here */
        to->av8 = e->aperture_x100 > 100 ? 2 * log2_x8(e->aperture_x100 / 100.0f) : 0;
    }
}

static uint32_t valid_iso(int iso)
{
    return iso >= 50 && iso <= 409600 ? iso : 0;
}

/* into the metadata that every frame carries */
static void frame_metadata(uint32_t iso, const struct crm_shot *s)      /* s: 0 = not changed */
{
    uint8_t *ctmd = prefix + 8;
    if (iso)
    {
        crm_le32(ctmd + CRM_CTMD_EXPO_AT + 8, CRM_ISO_FLAG | iso);
        crm_le16(ctmd + CRM_CTMD_BASEISO_AT, crm_base_iso(iso));
    }
    if (s) crm_ctmd_shot(ctmd, CRM_CTMD_BYTES, s);
}

const char *crm_rec_init(void *mem, const struct crm_rec_info *info)
{
    memset(&stat, 0, sizeof(stat));
    memset(&snd, 0, sizeof(snd));
    memset(&movie, 0, sizeof(movie));
    memset(&shot, 0, sizeof(shot));
    memset(&carry, 0, sizeof(carry));
    extra_ibus = 0;
    extra_size = 0;
    expo_n = 0;
    frame_n = sound_n = 0;
    next_number = -1;

    if (!mem) return "no memory for the CRM header";
    if (info->fps_x1000 <= 0) return "unknown frame rate";

    /* the exact rate Canon uses, nearest to the one that was measured (25.003 for 25p) */
    static const int periods[] = { 41708, 41667, 40000, 33367, 20000, 16683 };
    int measured = 1000000000 / info->fps_x1000;
    int best = 0;
    for (int i = 1; i < (int) (sizeof(periods) / sizeof(periods[0])); i++)
        if (ABS(measured - periods[i]) < ABS(measured - periods[best])) best = i;
    period_us = periods[best];
    if (ABS(measured - periods[best]) > 100 || !crm_rate_for_period(period_us, &movie.rate))
        return "CRM needs 24, 25, 30, 50 or 60p";

    uint8_t *p = mem;
    prefix = p;         p += PREFIX_SIZE;
    sound_buf = p;      p += SOUND_CHUNK;
    frames = (void *) p; p += FRAMES_SIZE;
    sounds = (void *) p; p += SOUNDS_SIZE;
    head = p;           p += HEAD_SIZE;
    expo_log = (void *) p;

    movie.width = info->width;
    movie.height = info->height;
    movie.cfg = cmp1_copy;
    movie.cfg_bytes = CRM_CMP1_SIZE;
    movie.iso = valid_iso(info->expo.iso);
    movie.shot = &shot;
    set_expo(&shot, &info->expo);
    if (info->focal_len > 0 && info->focal_len < 10000) shot.focal = info->focal_len;
    if (info->lens_id > 0 && info->lens_id < 0xFFFF) shot.lens_type = info->lens_id;
    lens[0] = 0;
    if (info->lens_name) snprintf(lens, sizeof(lens), "%s", info->lens_name);
    shot.lens = lens[0] ? lens : 0;

    day_seconds = 0;
    int date_ok = info->year >= 2020 && info->year < 2100 && info->month >= 1 && info->month <= 12 &&
                  info->day >= 1 && info->day <= 31 && info->hour >= 0 && info->hour < 24 &&
                  info->min >= 0 && info->min < 60 && info->sec >= 0 && info->sec < 60;

    /* the metadata that every frame carries; only its time changes */
    memset(prefix, 0, PREFIX_SIZE);
    uint8_t *ctmd = prefix + 8;
    memcpy(ctmd, crm_ctmd, CRM_CTMD_BYTES);
    frame_metadata(movie.iso, &shot);
    if (date_ok)
    {
        snprintf(date, sizeof(date), "%04d:%02d:%02d %02d:%02d:%02d",
                 info->year, info->month, info->day, info->hour, info->min, info->sec);
        movie.date19 = date;
        day_seconds = info->hour * 3600 + info->min * 60 + info->sec;
        /* local time: the time zone is not known */
        movie.qt_time = days_since_1904(info->year, info->month, info->day) * 86400 + day_seconds;
        uint8_t *t = ctmd + CRM_CTMD_TIME_AT;
        crm_le16(t + 2, info->year);
        t[4] = info->month;
        t[5] = info->day;
    }
    return 0;
}

int crm_rec_set_cmp1(const volatile uint32_t *cmp1, int size)
{
    if (size < CRM_CMP1_SIZE || size > CRM_CMP1_MAX || (size & 3)) return 0;
    uint32_t words[CRM_CMP1_MAX / 4];
    for (int i = 0; i < size / 4; i++) words[i] = cmp1[i];
    memcpy(cmp1_copy, words, (size_t)size);
    movie.cfg_bytes = (uint32_t)size;
    return cmp1_copy[0] == 0xFF && cmp1_copy[1] == 0x10;
}

int crm_rec_period_us(void)
{
    return period_us;
}

const void *crm_rec_prefix(int number, const struct crm_expo *e)
{
    const struct crm_expo *old = expo_n ? &expo_log[(expo_n - 1) % MAX_EXPO].e : 0;
    if (!old || memcmp(old, e, sizeof(*e)))
    {
        struct crm_shot s;
        memset(&s, 0, sizeof(s));       /* 0: what is in there stays */
        set_expo(&s, e);
        /* the prefix is uncached: with Auto ISO only the two ISO values are written */
        int same = old && old->shutter_us == e->shutter_us && old->aperture_x100 == e->aperture_x100;
        frame_metadata(valid_iso(e->iso), same ? 0 : &s);
        expo_log[expo_n % MAX_EXPO].number = number;
        expo_log[expo_n % MAX_EXPO].e = *e;
        CRM_BARRIER();
        expo_n++;
    }
    crm_be32(prefix, number);
    if (movie.date19)
    {
        uint64_t us = (uint64_t) number * period_us;
        uint32_t s = (uint32_t) crm_udiv64(us, 1000000);
        uint32_t cs = (uint32_t)(us - s * 1000000ull) / 10000;
        s += day_seconds;
        if (s > 86399) { s = 86399; cs = 99; }          /* the date does not change in a clip */
        uint8_t *t = prefix + 8 + CRM_CTMD_TIME_AT;
        t[6] = s / 3600;
        t[7] = s / 60 % 60;
        t[8] = s % 60;
        t[9] = cs;
    }
    CRM_BARRIER();
    return prefix;
}

/* ---- file ---------------------------------------------------------------- */

static void sound_align(void);

int crm_rec_open(FILE *f)
{
    uint32_t zeros = carry.bytes ? ZERO_SIZE : HEAD_SIZE;
    frame_n = sound_n = 0;
    stat.files++;
    memset(head, 0, zeros);
    for (uint32_t done = 0; done < CRM_REGION; )
    {
        int n = (int) MIN(CRM_REGION - done, zeros);
        if (FIO_WriteFile(f, head, n) != n) return 0;
        done += n;
    }
    if (snd.started) sound_align();
    return CRM_REGION;
}

/* ISO, shutter and aperture for the header of this file, when its first frame is written: later
 * the entry may be gone. */
static void file_exposure(int number)
{
    int n = expo_n;
    CRM_BARRIER();
    for (int i = n - 1; i >= 0 && i > n - MAX_EXPO; i--)
    {
        if (expo_log[i % MAX_EXPO].number > number) continue;
        struct crm_expo e = expo_log[i % MAX_EXPO].e;
        if (valid_iso(e.iso)) movie.iso = e.iso;
        set_expo(&shot, &e);
        return;
    }
}

void crm_rec_add_frame(int number, int64_t offset, int crx_bytes)
{
    struct crm_frame f = { crx_bytes, (uint32_t)(offset >> 9) };
    if (!frame_n) file_exposure(number);
    int gap = next_number >= 0 ? number - next_number : 0;
    /* a file that starts with a gap: its first frame comes earlier, the sound stays */
    struct crm_frame fill = frame_n ? frames[frame_n - 1] : f;
    for (int i = 0; i < gap && frame_n < MAX_FRAMES - 1; i++)
    {
        frames[frame_n++] = fill;
        stat.repeated++;
        stat.frames++;
    }
    if (frame_n < MAX_FRAMES)
    {
        frames[frame_n++] = f;
        stat.frames++;
    }
    next_number = number + 1;
}

int crm_rec_full(void)
{
    return frame_n > MAX_FRAMES - MAX_GROUP || sound_n > MAX_SOUNDS - 100;
}

static int64_t sound_pos(int number)
{
    return crm_udiv64((uint64_t) number * movie.rate.delta * CRM_SND_RATE, movie.rate.scale);
}

int crm_rec_finish(FILE *f, int64_t file_bytes)
{
    memset(&carry, 0, sizeof(carry));
    if (!frame_n) return 0;

    /* no sound after the last frame */
    int64_t samples = 0, limit = sound_pos(next_number) - sound_pos(next_number - frame_n);
    for (int i = 0; i < sound_n; i++)
    {
        int64_t left = limit - samples;
        if (left < sounds[i].samples)
        {
            carry.first = i;
            carry.end = sound_n;
            carry.skip = (int) left;
            carry.samples = sounds[i].samples;
        }
        if (left <= 0) { sound_n = i; break; }
        if (sounds[i].samples > left)
        {
            sounds[i].samples = (uint32_t) left;
            sound_n = i + 1;
        }
        samples += sounds[i].samples;
    }
    stat.sounds += sound_n;

    struct crm_tables t = { frames, sounds, frame_n, sound_n };
    uint32_t n = crm_header(head, HEAD_SIZE - SECTOR, &t, &movie, file_bytes);
    if (!n)
    {
        stat.error = "header values";
        return 0;
    }
    stat.header_bytes = n;
    n = (n + SECTOR - 1) & ~(SECTOR - 1);
    uint8_t *last = head + n;
    memset(last, 0, SECTOR);
    crm_mdat(last + SECTOR - 16, file_bytes);

    if (FIO_SeekSkipFile(f, CRM_REGION - SECTOR, SEEK_SET) < 0 || FIO_WriteFile(f, last, SECTOR) != SECTOR ||
        FIO_SeekSkipFile(f, 0, SEEK_SET) < 0 || FIO_WriteFile(f, head, n) != (int) n)
    {
        stat.error = "header not written";
        return 0;
    }
    return frame_n;
}

/* ---- sound --------------------------------------------------------------- */

int crm_rec_carry_left(void)
{
    return carry.first < carry.end;
}

int crm_rec_carry_load(FILE *f)
{
    uint8_t *to = head + ZERO_SIZE;
    int used = 0;
    while (carry.first < carry.end)
    {
        const struct crm_sound *from = &sounds[carry.first];
        int skip = carry.skip * 4;
        int whole = skip & ~(SECTOR - 1);
        int bytes = (carry.samples ? carry.samples : (int) from->samples) * 4 - whole;
        int size = (bytes + SECTOR - 1) & ~(SECTOR - 1);
        if (used + size > CARRY_SIZE) break;            /* next time */
        if (FIO_SeekSkipFile(f, ((int64_t) from->sector << 9) + whole, SEEK_SET) < 0 ||
            FIO_ReadFile(f, to + used, size) != size)
        {
            carry.end = carry.first;                    /* the rest will be silence */
            break;
        }

        skip -= whole;
        bytes -= skip;
        if (skip) memmove(to + used, to + used + skip, bytes);
        memset(to + used + bytes, 0, size - bytes);
        sounds[carry.loaded].samples = bytes / 4;       /* loaded <= first */
        sounds[carry.loaded].sector = used >> 9;
        carry.loaded++;
        carry.first++;
        carry.skip = carry.samples = 0;
        used += (bytes + SECTOR - 1) & ~(SECTOR - 1);
    }
    carry.bytes = used;
    carry.split = carry.loaded;
    CRM_BARRIER();
    return used;
}

void crm_rec_set_extra(uint64_t ibus, int size)
{
    extra_ibus = size > 0 ? ibus : 0;
    extra_size = size > 0 ? size : 0;
}

int crm_rec_carry_load_extra(FILE *f)
{
    int used = 0;
    carry.extra_bytes = 0;
    if (!extra_size || !f || carry.skip || carry.samples) return 0;
    while (carry.first < carry.end)
    {
        const struct crm_sound *from = &sounds[carry.first];
        int samples = (int) from->samples;
        int size = (samples * 4 + SECTOR - 1) & ~(SECTOR - 1);
        if (used + size > extra_size) break;            /* next time */
        if (FIO_SeekSkipFile(f, (int64_t) from->sector << 9, SEEK_SET) < 0 ||
            FIO_ReadFileIBus(f, extra_ibus + used, size) != size)
        {
            break;                                      /* the rest stays in the old file */
        }

        sounds[carry.loaded].samples = samples;
        sounds[carry.loaded].sector = (uint32_t)(used >> 9);
        carry.loaded++;
        carry.first++;
        carry.skip = carry.samples = 0;
        used += size;
    }
    carry.extra_bytes = used;
    CRM_BARRIER();
    return used;
}

const void *crm_rec_carry(int *bytes)
{
    *bytes = carry.bytes;
    return carry.bytes ? head + ZERO_SIZE : 0;
}

int crm_rec_carry_extra(uint64_t *ibus)
{
    if (ibus) *ibus = extra_ibus;
    return carry.extra_bytes;
}

void crm_rec_carry_written(int64_t offset)
{
    int64_t samples = 0;
    int end = carry.bytes ? carry.split : carry.loaded;
    for (; carry.done < end; carry.done++)
    {
        sounds[carry.done].sector += (uint32_t)(offset >> 9);
        samples += sounds[carry.done].samples;
    }
    sound_n = carry.done;
    snd.silence = samples < snd.silence ? snd.silence - (int) samples : 0;
    stat.carried_ms += (int)(samples / 48);
    if (carry.bytes)
    {
        memset(head + ZERO_SIZE, 0, carry.bytes);
        carry.bytes = 0;
    }
    else
    {
        carry.extra_bytes = 0;
    }
}

/* The first sample in this file must belong to its first frame. */
static void sound_align(void)
{
    int64_t start = sound_pos(frame_n ? next_number - frame_n : next_number);
    int64_t ahead = snd.pos - start;

    snd.silence = ahead > 0 ? (int) ahead : 0;
    snd.skip = 0;
    if (ahead < 0)
    {
        int drop = -ahead < snd.fill ? (int) -ahead : snd.fill;
        snd.fill -= drop;
        memmove(sound_buf, sound_buf + drop * 4, snd.fill * 4);
        snd.pos += drop;
        snd.skip = -ahead - drop;
    }
}

int crm_rec_sound_ready(void)
{
    return next_number >= 0;
}

void crm_rec_sound_put(const void *pcm, int bytes, int us)
{
    snd.in = pcm;
    snd.in_left = bytes / 4;
    if (!snd.started)
    {
        /* 48 samples per ms; the limit is more than the length of Canon's ring buffer */
        snd.started = 1;
        snd.pos = COERCE(us, -20000000, 20000000) / 125 * 6;
        sound_align();
    }
}

/* samples in sound_buf and after it that belong to the frames in this file */
static int64_t sound_wanted(void)
{
    return sound_pos(next_number) - snd.pos;
}

int crm_rec_sound_complete(void)
{
    return !snd.silence && sound_wanted() <= 0;
}

void *crm_rec_sound_chunk(int *bytes, int which)
{
    if (sound_n >= MAX_SOUNDS) return 0;
    snd.chunk_silence = snd.silence > 0;
    if (snd.chunk_silence)
    {
        snd.chunk = MIN(snd.silence, SOUND_SAMPLES);
        *bytes = (snd.chunk * 4 + SECTOR - 1) & ~(SECTOR - 1);
        return head;
    }

    int skip = snd.skip < snd.in_left ? (int) snd.skip : snd.in_left;   /* fill is 0 here */
    if (snd.in) snd.in += skip;
    snd.in_left -= skip;
    snd.skip -= skip;
    snd.pos += skip;

    int n = MIN(snd.in_left, SOUND_SAMPLES - snd.fill);
    uint32_t *out = (uint32_t *) sound_buf + snd.fill;
    for (int i = 0; i < n; i++)
    {
        uint32_t v = snd.in[i];
        out[i] = (v & 0x00FF00FF) << 8 | (v >> 8 & 0x00FF00FF);
    }
    if (snd.in) snd.in += n;
    snd.in_left -= n;
    snd.fill += n;

    snd.chunk = snd.fill;
    if (which == CRM_SOUND_FILE && sound_wanted() <= snd.fill) snd.chunk = MAX((int) sound_wanted(), 0);
    else if (which != CRM_SOUND_ALL && snd.fill < SOUND_SAMPLES) return 0;
    if (!snd.chunk) return 0;
    *bytes = (snd.chunk * 4 + SECTOR - 1) & ~(SECTOR - 1);
    if (snd.chunk == snd.fill) memset(sound_buf + snd.chunk * 4, 0, *bytes - snd.chunk * 4);
    CRM_BARRIER();
    return sound_buf;
}

void crm_rec_sound_written(int64_t offset)
{
    sounds[sound_n].samples = snd.chunk;
    sounds[sound_n].sector = (uint32_t)(offset >> 9);
    sound_n++;
    if (snd.chunk_silence)
    {
        snd.silence -= snd.chunk;
        stat.silence_ms += snd.chunk / 48;
        return;
    }
    snd.pos += snd.chunk;
    snd.fill -= snd.chunk;
    if (snd.fill) memmove(sound_buf, sound_buf + snd.chunk * 4, snd.fill * 4);
}

/* ---- results ------------------------------------------------------------- */

int crm_rec_frames(int *lost)
{
    if (lost) *lost = stat.repeated;
    return stat.frames;
}

const char *crm_rec_error(void)
{
    return stat.error;
}

int crm_rec_report(char *buf, int size)
{
    if (!buf || size <= 1) return 0;
    int len = snprintf(buf, (size_t)size - 1,
        "CRM %d file(s), %d frames, %d of them repeated; %d/%d fps; header %d bytes; error: %s\n"
        "sound: %d chunks, silence added %d ms, moved to the next file %d ms; ISO %d, 1/%d, f/%d.%d, %d mm, lens %s, %s\n",
        stat.files, stat.frames, stat.repeated, (int) movie.rate.scale, (int) movie.rate.delta,
        stat.header_bytes, stat.error ? stat.error : "none",
        stat.sounds, stat.silence_ms, stat.carried_ms, (int) movie.iso, (int) shot.exp_den,
        (int) shot.fnumber10 / 10, (int) shot.fnumber10 % 10, (int) shot.focal,
        shot.lens ? shot.lens : "unknown", movie.date19 ? date : "no date");
    return (len > 0) ? MIN(len, size - 2) : 0;
}
