/** AudioSE — custom shutter / startup sounds for Canon EOS R8 (1.5.0)
 *
 * Canon keeps every sound effect in a RAM work buffer: AudioSE_Initialize()
 * copies the PCM payload of each embedded WAV into it once and stores
 * (pointer, length) per slot in a runtime context at *(void**)0x000182F0.
 * Playback is  AudioSE_GetDataInfo(id, &info)  followed by  0xE02C6250(&info).
 *
 * This module therefore never touches the firmware image:
 *   - it loads a 24 kHz / 16-bit / mono PCM .WAV from ML/SOUNDS/,
 *   - keeps the samples in its own 32-byte aligned buffer,
 *   - swaps one slot's (pointer, length) for ours,
 *   - lets Canon play it, then restores the stock pointer/length.
 *
 * Verified addresses and struct offsets: analysis/R8_AUDIO_SE_MAP.md
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <string.h>
#include <stdio.h>
#include <beep.h>
#include <property.h>
#include <propvalues.h>
#include <fio-ml.h>

/* R8_150.sym exports the ROM routine, not ML's sync_caches() wrapper.
 * Signature from src/mmu_utils.h:15: dcache_clean(uint32_t addr, uint32_t size) */
extern void dcache_clean(uint32_t addr, uint32_t size);
#define AUDIOSE_FLUSH(p, n) dcache_clean((uint32_t)(p), (uint32_t)(n))

/* ------------------------------------------------------------------ */
/* Verified R8 1.5.0 addresses                                          */
/* ------------------------------------------------------------------ */

#define AUDIOSE_CTX_GLOBAL      0x000182F0u   /* *(void**) -> context    */
/* Both ROM entries are Thumb functions: the low bit MUST be set, otherwise the
 * call switches the CPU to ARM state and the camera dies (Err70 / undefined
 * instruction). */
/* SE_BeepStart(se_id): the REAL, thread-safe entry point. It calls
 * AudioSE_GetDataInfo() itself and posts the request to the ABeepObject task
 * (*(void**)0x0000FC6C), which plays type-1 (PCM WAV) clips through
 * AudioSE_PlayPCM() @ 0xE02C63BC -> speaker DAC block at 0xD8800000.
 * 0xE02C6250 (used before) is the type-0 BUZZER path: wrong for WAV clips. */
#define AUDIOSE_BEEP_START      (0xE02C739Au | 1u)  /* int f(int se_id)        */

#define AUDIOSE_SLOT_STRIDE     20u           /* per-slot record 0..12   */

/* Slot 3 holds the longest stock clip (112.5 ms, decaying) — the one that
 * sounds like the mechanical shutter. Slots 1/2/8 are the other WAVs.
 * NOTE: `se_id` (argument of AudioSE_GetDataInfo) is NOT the WAV slot index.
 * Verified from the R8 1.5.0 ROM table at 0xE1F76AC0:
 *     se_id 2 -> wav slot 1 (50.0 ms)
 *     se_id 3 -> wav slot 2 (62.5 ms)
 *     se_id 4 -> wav slot 3 (112.5 ms)
 *     se_id 15 -> wav slot 8 (31.8 ms)
 */
#define AUDIOSE_DEFAULT_SLOT    3
/* 0-based index into audiose_slot_map[]; ML indexes .choices[] with this value,
 * so it MUST stay inside 0..3 or the menu would read past the array. */
#define AUDIOSE_DEFAULT_SLOT_IDX 2

/** Map a WAV slot index to the SE id used by AudioSE_GetDataInfo(). */
static int se_id_for_slot(uint32_t slot)
{
    switch (slot)
    {
        case 1: return 2;
        case 2: return 3;
        case 3: return 4;
        case 8: return 15;
        default: return -1;
    }
}

/* Longest clip we accept. It used to be 2.0 s, which silently cut anything longer:
 * the viral "mambo" sound is ~17 s, so the shutter played only its first 1.85 s and
 * sounded wrong. Clips that do not fit Canon's 24 KB AudioSE work buffer are played
 * from our own buffer (see audiose_arm_from_locked), so the ceiling is RAM, not that
 * buffer. 10 s @ 24 kHz 16-bit mono = 480 000 B. */
#define AUDIOSE_MAX_CLIP        480000u       /* 10 s @ 24 kHz 16-bit mono  */

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */

static CONFIG_INT("audiose.enabled", audiose_enabled, 1);
/* Only these 4 stock slots hold a WAV (verified in ROM table at 0xE1F76E68).
 * Index 4 = "ALL (1+2+3+8)" arms all 4 slots simultaneously so whichever slot
 * Canon's Electronic Shutter / SE engine triggers plays our custom WAV! */
static const uint32_t audiose_slot_map[] = { 1, 2, 3, 8 };
#define AUDIOSE_SLOT_ALL_IDX 4
static CONFIG_INT("audiose.slot", audiose_slot_idx, AUDIOSE_SLOT_ALL_IDX);

static uint32_t audiose_slot_value(void)
{
    int i = audiose_slot_idx;

    if (i < 0 || i >= (int)COUNT(audiose_slot_map))
    {
        return (uint32_t)AUDIOSE_DEFAULT_SLOT;   /* Test Play uses slot 3 when ALL is chosen */
    }
    return audiose_slot_map[i];
}
static CONFIG_INT("audiose.gain", audiose_gain, 100);   /* percent */
/* Per-category clip choice. Indices refer to the scanned ML/SOUNDS list (or the
 * built-in fallback table when the scan has not run); -1 means "category default":
 *   startup : ML/SOUNDS/STARTUP.WAV
 *   half    : whatever the shutter clip is
 * audiose.clip is the shutter clip (kept under its old name for cfg compat). */
static CONFIG_INT("audiose.clip", audiose_clip, 2);
static CONFIG_INT("audiose.startup_clip", audiose_startup_clip, -1);
static CONFIG_INT("audiose.half_clip",    audiose_half_clip, -1);
/* Half-shutter triggers. Incremented by the key handler (fast, no I/O) and
 * flushed to ML/LOGS/AUDIOSE.LOG by the clock CBR, so the AF path stays clean. */
static int audiose_half_count;

/* Play the startup chime on first clock tick after boot (1 = on by default). */
static CONFIG_INT("audiose.startup", audiose_startup, 1);
/* 1 = read STARTUP.WAV at module init even while LiveView streams. Default 0
 * because synchronous FAT32 I/O during LV 50fps has been the documented cause of
 * SensorDriverState.c:2858 (INT-10h) crashes; with 0 the chime is skipped
 * entirely when the body boots straight into LiveView (the R8 always does). */
static CONFIG_INT("audiose.startup_lv", audiose_startup_lv, 0);
/* Play the armed custom clip on half-shutter press (BGMT_PRESS_HALFSHUTTER). */
static CONFIG_INT("audiose.halfshutter", audiose_halfshutter, 0);
/* Verification hook: play once from MODULE_INIT when ML/SOUNDS/TEST.PLAY is on
 * the card. Lets QEMU check the whole path without a shutter press. */
static CONFIG_INT("audiose.selftest", audiose_selftest, 0);

/* Selectable clips, all of them 24 kHz / 16-bit / mono. */
static const struct
{
    const char *file;
    const char *label;
} audiose_clips[] = {
    { "ML/SOUNDS/SHUTTER.WAV",  "SHUTTER.WAV (custom)" },
    { "ML/SOUNDS/BONK.WAV",     "Cartoon Bonk"         },
    { "ML/SOUNDS/WINDOWS.WAV",  "Retro PC Ding"        },
    { "ML/SOUNDS/LEICA_M.WAV",  "Leica M Shutter"      },
    { "ML/SOUNDS/MEOW.WAV",     "Cat Meow"             },
    { "ML/SOUNDS/MEW.WAV",      "Kitten Mew"           },
    { "ML/SOUNDS/UIA.WAV",      "Cat UIA (OIIA)"       },
    { "ML/SOUNDS/AIRHORN.WAV",  "MLG Airhorn"          },
    { "ML/SOUNDS/PEW.WAV",      "Laser Pew"            },
    { "ML/SOUNDS/STOCK_SE3.WAV","Canon R8 stock"       },
    { "ML/SOUNDS/MAMBO.WAV",    "Mambo"               },
};
#define AUDIOSE_NCLIPS ((int)COUNT(audiose_clips))

/* ---- dynamic clip list -------------------------------------------------
 * The built-in table above is only a fallback: at boot (or on the user's
 * explicit "Rescan") ML/SOUNDS/ is listed and every .WAV becomes selectable,
 * so dropping a new file on the card needs no rebuild and no cfg editing.
 * The scan itself is SD I/O, so it only runs while !lv, or on an explicit press.
 */
#define AUDIOSE_MAX_SCAN 24
static const char *snd_fallback[AUDIOSE_NCLIPS];   /* labels của bảng builtin */
static char        snd_path[AUDIOSE_MAX_SCAN][48];
static char        snd_label[AUDIOSE_MAX_SCAN][28];
static const char *snd_choices[AUDIOSE_MAX_SCAN];
/* Same list with a leading "Default" entry: value -1 must be reachable in the menu,
 * so entry->min = -1 maps to index 0 (pickbox_string uses choices[i - min]). */
static const char *snd_choices_def[AUDIOSE_MAX_SCAN + 1];
static const char *snd_fallback_def[AUDIOSE_NCLIPS + 1];
static int         snd_count;
static int         snd_scanned;   /* folder was listed once (it may be empty) */

static int audiose_ends_wav(const char *n)
{
    size_t l = n ? strlen(n) : 0;
    if (l < 4) return 0;
    return (n[l-4] == '.' &&
            (n[l-3] == 'W' || n[l-3] == 'w') &&
            (n[l-2] == 'A' || n[l-2] == 'a') &&
            (n[l-1] == 'V' || n[l-1] == 'v'));
}

/* Case-insensitive compare, so the pick list order does not depend on the FAT
 * directory order. Without this the index stored in audiose.cfg pointed at a
 * different file as soon as a sound was added to ML/SOUNDS (MAMBO.WAV made the
 * shutter play the wrong clip and the startup chime play UIA.WAV). */
static int audiose_ci_cmp(const char *a, const char *b)
{
    while (*a && *b)
    {
        int ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static void audiose_scan_clips(void)
{
    struct fio_file *file;
    int count = 0;
    int i;

    /* The built-in labels are always valid choices, so the picker can never be
     * drawn with choices == NULL (menu.c:843/2307/2544 dereference it blindly,
     * which is what froze the camera when the module loaded with LiveView up and
     * the scan had therefore never run). */
    for (i = 0; i < AUDIOSE_NCLIPS; i++) snd_fallback[i] = audiose_clips[i].label;

    file = alloc_fio_file();
    if (!file) return;
    snd_count = 0;
    snd_scanned = 1;

    struct fio_dirent *dirent = FIO_FindFirstEx("ML/SOUNDS/", file);
    if (!IS_ERROR(dirent))
    {
        do
        {
            struct file_info fi = convert_fio_file_info(file);
            size_t len;
            if (fi.name[0] == 0 || fi.name[0] == '.') continue;
            if (fi.mode & ATTR_DIRECTORY) continue;
            if (!audiose_ends_wav(fi.name)) continue;
            if (count >= AUDIOSE_MAX_SCAN) break;

            snprintf(snd_path[count], sizeof(snd_path[count]), "ML/SOUNDS/%s", fi.name);
            len = strlen(fi.name);
            if (len > 4) len -= 4;                       /* strip .WAV */
            if (len >= sizeof(snd_label[count])) len = sizeof(snd_label[count]) - 1;
            memcpy(snd_label[count], fi.name, len);
            snd_label[count][len] = '\0';
            snd_choices[count] = snd_label[count];
            count++;
        }
        while (FIO_FindNextEx(dirent, file) == 0);
        FIO_FindClose(dirent);
    }
    free(file);

    /* Deterministic, name-sorted indices: the cfg stores an index, so the order
     * must not depend on how the files happen to sit in the directory. */
    for (int i = 1; i < count; i++)
    {
        char tpath[48], tlabel[40];
        int j = i - 1;
        snprintf(tpath, sizeof tpath, "%s", snd_path[i]);
        snprintf(tlabel, sizeof tlabel, "%s", snd_label[i]);
        while (j >= 0 && audiose_ci_cmp(snd_label[j], tlabel) > 0)
        {
            snprintf(snd_path[j + 1], sizeof snd_path[j + 1], "%s", snd_path[j]);
            snprintf(snd_label[j + 1], sizeof snd_label[j + 1], "%s", snd_label[j]);
            j--;
        }
        snprintf(snd_path[j + 1], sizeof snd_path[j + 1], "%s", tpath);
        snprintf(snd_label[j + 1], sizeof snd_label[j + 1], "%s", tlabel);
    }
    for (int i = 0; i < count; i++) snd_choices[i] = snd_label[i];

    snd_count = count;
    snd_choices_def[0] = "Default";
    for (i = 0; i < count; i++) snd_choices_def[i + 1] = snd_choices[i];
}

/* Fill the fallback table without touching the SD card (safe at MODULE_INIT). */

static void audiose_init_fallback_choices(void)
{
    int i;
    for (i = 0; i < AUDIOSE_NCLIPS; i++) snd_fallback[i] = audiose_clips[i].label;
    snd_fallback_def[0] = "Default";
    for (i = 0; i < AUDIOSE_NCLIPS; i++) snd_fallback_def[i + 1] = audiose_clips[i].label;
}

static const char *audiose_clip_path(void)
{
    int i = audiose_clip;

    if (snd_count > 0)
    {
        if (i < 0) i = 0;
        if (i >= snd_count) i = snd_count - 1;
        return snd_path[i];
    }
    if (i < 0) i = 0;
    if (i >= AUDIOSE_NCLIPS) i = AUDIOSE_NCLIPS - 1;
    return audiose_clips[i].file;
}

/* Resolve one category's index to a path; `fallback` is used when idx < 0. */
static const char *audiose_path_for(int idx, const char *fallback)
{
    int i = idx;

    if (i < 0) return fallback;
    if (snd_count > 0)
    {
        if (i >= snd_count) i = snd_count - 1;
        return snd_path[i];
    }
    if (i >= AUDIOSE_NCLIPS) i = AUDIOSE_NCLIPS - 1;
    return audiose_clips[i].file;
}

static const char *audiose_shutter_path(void)  { return audiose_clip_path(); }
static const char *audiose_startup_path(void)
{
    return audiose_path_for(audiose_startup_clip, "ML/SOUNDS/STARTUP.WAV");
}
static const char *audiose_half_path(void)
{
    if (audiose_half_clip < 0) return audiose_clip_path();
    return audiose_path_for(audiose_half_clip, audiose_clip_path());
}

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

struct audiose_slot_backup
{
    uint32_t ptr;
    uint32_t len;
    uint32_t valid;
};

static void *pcm_buf;              /* shutter clip (and chime transiently) */
static uint32_t pcm_len;
static void *chime_buf;            /* startup chime (kept apart from the shutter clip) */
static uint32_t chime_len;
static void *half_buf;             /* half-shutter clip when it differs */
static uint32_t half_len;
static int   half_loaded;          /* 1 = half_buf holds the half clip */
static char  audiose_half_loaded_path[48];
static char  audiose_clip_loaded_path[48];
static char  audiose_chime_loaded_path[48];
/* Loading any clip restores Canon's slots, and playing the half/startup clip leaves
 * that clip in them. Either way this drops to 0 and the next tick puts the shutter
 * clip back. */
static int   audiose_armed_ok;
static int   audiose_last_play_ms;

/* AU7: arm()/disarm()/play() touch Canon's per-slot records and our buffer
 * pointers from three contexts (menu action, clock CBR, half-shutter key CBR).
 * A half press followed by a shot could interleave a disarm with a play and
 * throw away the stock backup for good, so every one of those paths takes this
 * lock. Created lazily: creating a semaphore in MODULE_INIT is not needed and
 * this way the lock only exists once the module actually does something. */
static struct semaphore *audiose_lock;

/* Created once in MODULE_INIT (creating it lazily from a PropMgr/CBR context was
 * not atomic). When the semaphore is unavailable the code runs without a lock
 * and says so once in the log instead of silently pretending to be protected. */
static void audiose_log_pending_txt(const char *txt);

static void audiose_lock_init(void)
{
    if (!audiose_lock)
        audiose_lock = create_named_semaphore("audiose_lock", SEM_CREATE_UNLOCKED);
    if (!audiose_lock) audiose_log_pending_txt("lock: semaphore create failed - running unlocked\n");
}

/* Bounded wait: a lock held by a higher-priority context must never turn a
 * shutter press or a property callback into a system-wide hang (PropMgr and the
 * GUI task call in here). 50 ms is longer than any legitimate critical section
 * here (arm/disarm are a few word writes plus one memcpy). */
static int audiose_lock_take(void)
{
    if (!audiose_lock) return 1;
    return take_semaphore(audiose_lock, 50) == 0;
}

static void audiose_lock_give(void)
{
    if (audiose_lock) give_semaphore(audiose_lock);
}

static int _is_movie_mode_for_audiose(void);

static uint32_t *ctx_base(void)
{
    return *(uint32_t **)AUDIOSE_CTX_GLOBAL;
}

static void audiose_disarm_locked(void);
static void audiose_disarm(void);

static struct audiose_slot_backup *ctx_slot(uint32_t slot)
{
    uint32_t *ctx = ctx_base();

    if (!ctx || slot > 12) return 0;
    return (struct audiose_slot_backup *)((uint8_t *)ctx + slot * AUDIOSE_SLOT_STRIDE);
}

static int audiose_play(uint32_t slot);

/* Speaker/DAC controller block (verified from 0xE02F18E0..0xE02F1990, where the
 * ROM does read-modify-write on [0xE02F1B98] = 0xD8800000):
 *   +0x1C bit3 = playback enable
 *   +0x30      = PCM pointer
 *   +0x34      = PCM length in bytes
 * AudioSE_PlayPCM() @ 0xE02C63BC programmes exactly these three registers.
 *
 * SE_BeepStart() is the safe production path (it queues the job on Canon's
 * ABeepObject task). The direct kick below writes the same registers from our
 * own thread, which is what lets the QEMU model verify the data path, and also
 * serves as a fallback if the ABeepObject task is unavailable. */
#define AUDIOSE_SPK_BASE        0xD8800000u
#define AUDIOSE_SPK_CTL         0x1Cu
#define AUDIOSE_SPK_PTR         0x30u
#define AUDIOSE_SPK_LEN         0x34u

static int audiose_play_direct(void)
{
    volatile uint32_t *spk = (volatile uint32_t *)AUDIOSE_SPK_BASE;
    uint32_t ctl;

    if (!pcm_buf || !pcm_len) return -2;

    ctl = spk[AUDIOSE_SPK_CTL >> 2];
    spk[AUDIOSE_SPK_PTR >> 2] = (uint32_t)pcm_buf;
    spk[AUDIOSE_SPK_LEN >> 2] = pcm_len;
    spk[AUDIOSE_SPK_CTL >> 2] = ctl | 8u;

    /* Let the engine sample the descriptor, then drop the enable bit so the DMA
     * is not left armed while the buffer may be reloaded or freed. */
    msleep(20);
    spk[AUDIOSE_SPK_CTL >> 2] = ctl & ~8u;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Automatic trigger: a still photo was taken                          */
/* ------------------------------------------------------------------ */

/* DIGIC X: PROP_SHUTTER_COUNTER is replaced by PROP_MECHA_COUNTER, whose
 * buf[0] is the total mechanical count and buf[1] the mirror count. A change
 * in either means a new actuation, which is our "shutter was fired" signal.
 * Playback is skipped in Movie mode: the speaker belongs to the recorder
 * there and the R5 mod's implementation waits for the audio path to be idle. */
static volatile int last_mecha, last_mirror;
static volatile int have_counts;

/* 0x12000001 = PROP_MECHA_COUNTER (property.h:629, DIGIC X) */
PROP_HANDLER(0x12000001)
{
    int shots  = (int)buf[0];
    int mirror = (len > 4) ? (int)buf[1] : 0;

    if (!have_counts)
    {
        have_counts = 1;
        last_mecha = shots;
        last_mirror = mirror;
        return;
    }

    if (shots == last_mecha && mirror == last_mirror) return;

    last_mecha = shots;
    last_mirror = mirror;

    if (!audiose_enabled || !pcm_buf || !pcm_len) return;
    if (_is_movie_mode_for_audiose()) return;

    audiose_play(audiose_slot_value());
}

/* ------------------------------------------------------------------ */
/* WAV loading (24 kHz / 16-bit / mono only)                           */
/* ------------------------------------------------------------------ */

static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint32_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }

/** Find the PCM payload of a RIFF/WAVE file. Returns 0 on success. */
static int wav_payload(const uint8_t *d, uint32_t n, uint32_t *off, uint32_t *len,
                       uint32_t *rate, uint32_t *ch, uint32_t *bits)
{
    uint32_t p;

    if (n < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return -1;

    for (p = 12; p + 8 <= n; )
    {
        uint32_t sz = le32(d + p + 4);
        uint32_t left = n - (p + 8);

        if (!memcmp(d + p, "fmt ", 4) && sz >= 16 && p + 8 + 16 <= n)
        {
            *ch   = le16(d + p + 10);
            *rate = le32(d + p + 12);
            *bits = le16(d + p + 22);
        }
        else if (!memcmp(d + p, "data", 4))
        {
            *off = p + 8;
            /* streamed WAVs carry 0xFFFFFFFF here: clamp without adding */
            *len = ((sz > left) ? left : sz) & ~1u;
            if (!*rate || !*ch || !*bits) return -2;
            if (*rate != 24000 || *ch != 1 || *bits != 16) return -3;
            return *len ? 0 : -5;
        }
        if (sz >= left) break;          /* damaged size: would wrap p around */
        p += 8 + ((sz + 1) & ~1u);
    }
    return -4;
}

static int audiose_load_to(const char *path, void **pbuf, uint32_t *plen);
static int audiose_load(const char *path)
{
    return audiose_load_to(path, &pcm_buf, &pcm_len);
}

/* Load `path` into the buffer *pbuf (replacing whatever it held). Canon's AudioSE
 * slots are disarmed first so no DMA can be reading the old buffer while it is
 * freed. */
static int audiose_load_to(const char *path, void **pbuf, uint32_t *plen)
{
    uint32_t size = 0;
    FILE *f;

    /* FIO_GetFileSize(path, &size) returns 0 on success and stores the size in
     * *size; passing NULL (the old code) made every load fail. */
    if (FIO_GetFileSize(path, &size) != 0)
    {
        return -1;
    }
    if (size < 44 || size > AUDIOSE_MAX_CLIP + 4096)
    {
        return -2;
    }

    f = FIO_OpenFile(path, O_RDONLY);
    if (!f)
    {
        return -1;
    }

    uint8_t *raw = fio_malloc(size);
    if (!raw)
    {
        FIO_CloseFile(f);
        return -3;
    }
    if (FIO_ReadFile(f, raw, size) != (int)size)
    {
        FIO_CloseFile(f);
        fio_free(raw);
        return -5;
    }
    FIO_CloseFile(f);

    uint32_t off = 0, len = 0, rate = 0, ch = 0, bits = 0;
    int err = wav_payload(raw, size, &off, &len, &rate, &ch, &bits);

    if (err)
    {
        fio_free(raw);
        return err;
    }

    /* The Canon slot may still point at the old buffer: restore it BEFORE the
     * memory is released, otherwise a shutter press would DMA from freed RAM. */
    /* Swap the buffer and fill it INSIDE the lock: half-shutter / shutter can be
     * playing from the old pointer, and a reader that sees the new *plen before
     * the samples are written would play a half-filled buffer. */
    if (!audiose_lock_take())
    {
        fio_free(raw);
        return -6;                       /* busy: never run the swap unprotected */
    }
    audiose_disarm_locked();
    audiose_armed_ok = 0;
    if (*pbuf) { fio_free(*pbuf); *pbuf = 0; *plen = 0; }
    *pbuf = fio_malloc(len);
    if (!*pbuf)
    {
        audiose_lock_give();
        fio_free(raw);
        return -4;
    }
    *plen = len;

    /* Optional software gain (percent) */
    {
        int16_t *src = (int16_t *)(raw + off);
        int16_t *dst = (int16_t *)*pbuf;
        uint32_t i, ns = *plen / 2;
        int32_t g = audiose_gain;

        if (g < 0) g = 0;
        if (g > 400) g = 400;
        for (i = 0; i < ns; i++)
        {
            int32_t v = ((int32_t)src[i] * g) / 100;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            dst[i] = (int16_t)v;
        }
    }

    AUDIOSE_FLUSH(*pbuf, *plen);
    audiose_lock_give();          /* release before returning: every path balances */
    fio_free(raw);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Slot swap / restore                                                 */
/* ------------------------------------------------------------------ */

static struct audiose_slot_backup backups[4];

/* The stock PCM lives in the same work buffer short clips are copied into, so
 * restoring (ptr, len) alone would leave Canon pointing at our samples. */
static uint8_t *work_stock;        /* copy of the stock buffer               */
static uint32_t work_stock_ptr, work_stock_len;
static int      work_dirty;        /* our clip is in Canon's buffer now      */

static int audiose_arm_one(int idx, uint32_t dma_ptr, uint32_t dma_len)
{
    uint32_t slot = audiose_slot_map[idx];
    struct audiose_slot_backup *s = ctx_slot(slot);
    if (!s || !s->ptr || !s->len) return -2;

    if (!backups[idx].valid)
    {
        backups[idx].ptr = s->ptr;
        backups[idx].len = s->len;
        backups[idx].valid = 1;
    }

    s->ptr = dma_ptr;
    s->len = dma_len;
    AUDIOSE_FLUSH(s, AUDIOSE_SLOT_STRIDE);
    return 0;
}

static int audiose_arm_from_locked(void *buf, uint32_t len);

static int audiose_arm_from(void *buf, uint32_t len)
{
    int rc;
    if (!audiose_lock_take()) return audiose_arm_from_locked(buf, len);
    rc = audiose_arm_from_locked(buf, len);
    audiose_lock_give();
    return rc;
}

static int audiose_arm(void)
{
    return audiose_arm_from(pcm_buf, pcm_len);
}

/* Arm Canon's AudioSE slots with the PCM in `buf` (copied into Canon's own DMA
 * work buffer when one is published, so the source buffer may be swapped/freed
 * afterwards - that is what lets each sound category keep its own PCM). */
static int audiose_arm_from_locked(void *buf, uint32_t len)
{
    if (!buf || !len) return -1;

    /* Restore any previously armed slots cleanly before re-arming.
     * MUST be the *_locked variant: this function already runs under the lock,
     * and DryOS semaphores are not recursive - calling the locking wrapper here
     * deadlocks every arm/play path (boot, PropMgr, keypress). */
    audiose_disarm_locked();

    /* Copy into Canon's dedicated AudioSE DMA work buffer (ctx+0x104, size at
     * ctx+0x108, typically 24576 B) when available so the speaker DMA engine
     * always reads from its own DMA-accessible memory region. */
    uint8_t *ctx = (uint8_t *)ctx_base();
    if (!ctx) return -2;
    uint32_t work_ptr = *(volatile uint32_t *)(ctx + 0x104u);
    uint32_t work_sz  = *(volatile uint32_t *)(ctx + 0x108u);
    uint32_t dma_ptr  = (uint32_t)buf;
    uint32_t dma_len  = len;

    /* Copy into Canon's AudioSE work buffer only when the clip actually fits.
     * Truncating a longer clip there used to cut every sound to ~0.51 s (the work
     * buffer is typically 24 576 B) and also overwrote Canon's own stock PCM.
     * When it does not fit we point the slot at our buffer instead - the same
     * path that is already used when no work buffer is published - and keep that
     * buffer alive until the next disarm. */
    if ((work_ptr & ~0x40000000u) >= 0x100000u && work_sz >= 1024u && dma_len <= work_sz)
    {
        if (!work_stock && (work_stock = malloc(work_sz)))
        {
            memcpy(work_stock, (void *)work_ptr, work_sz);
            work_stock_ptr = work_ptr;
            work_stock_len = work_sz;
        }
        memcpy((void *)work_ptr, buf, dma_len);
        work_dirty = 1;
        AUDIOSE_FLUSH((void *)work_ptr, dma_len);
        dma_ptr = work_ptr;
    }

    if (audiose_slot_idx == AUDIOSE_SLOT_ALL_IDX)
    {
        int armed = 0;
        for (int i = 0; i < (int)COUNT(audiose_slot_map); i++)
        {
            if (audiose_arm_one(i, dma_ptr, dma_len) == 0) armed++;
        }
        return armed > 0 ? 0 : -2;
    }

    int idx = audiose_slot_idx;
    if (idx < 0 || idx >= (int)COUNT(audiose_slot_map)) idx = AUDIOSE_DEFAULT_SLOT_IDX;
    return audiose_arm_one(idx, dma_ptr, dma_len);
}

static void audiose_disarm(void)
{
    if (!audiose_lock_take()) { audiose_disarm_locked(); return; }
    audiose_disarm_locked();
    audiose_lock_give();
}

static void audiose_disarm_locked(void)
{
    if (work_dirty && work_stock)
    {
        memcpy((void *)work_stock_ptr, work_stock, work_stock_len);
        AUDIOSE_FLUSH((void *)work_stock_ptr, work_stock_len);
    }
    work_dirty = 0;
    for (int i = 0; i < (int)COUNT(audiose_slot_map); i++)
    {
        if (backups[i].valid)
        {
            struct audiose_slot_backup *s = ctx_slot(audiose_slot_map[i]);
            if (s)
            {
                s->ptr = backups[i].ptr;
                s->len = backups[i].len;
                AUDIOSE_FLUSH(s, AUDIOSE_SLOT_STRIDE);
            }
            backups[i].valid = 0;
        }
    }
}

/* ML predicate (propvalues.h:124), exported by R8_150.sym */
static int _is_movie_mode_for_audiose(void) { return is_movie_mode() ? 1 : 0; }

/* ------------------------------------------------------------------ */
/* Playback                                                            */
/* ------------------------------------------------------------------ */

static int audiose_play_from(uint32_t slot, void *buf, uint32_t len);

static int audiose_play(uint32_t slot)
{
    return audiose_play_from(slot, pcm_buf, pcm_len);
}

/* Same as audiose_play() but for an arbitrary PCM buffer (per-category sound). */
static int audiose_play_from(uint32_t slot, void *buf, uint32_t len)
{
    typedef int (*beep_start_t)(int);
    int se_id, rc;

    if (!ctx_base()) return -1;
    if (!buf || !len) return -2;

    /* AudioSE_GetDataInfo() takes an SE id, not a WAV slot index. */
    se_id = se_id_for_slot(slot);
    if (se_id < 0) return -4;

    if (!audiose_lock_take()) { rc = -5; goto out; }

    /* Point the slot at this PCM before Canon resolves (ptr, len) from it. */
    if (audiose_arm_from_locked(buf, len)) { rc = -3; goto out_unlock; }

    /* SE_BeepStart() re-reads the slot, queues a type-1 (PCM WAV) job on the
     * ABeepObject task and returns immediately. The buffer stays armed because
     * the speaker DMA reads it asynchronously. */
    rc = ((beep_start_t)AUDIOSE_BEEP_START)(se_id);
    audiose_last_play_ms = get_ms_clock();
    audiose_armed_ok = (buf == pcm_buf);
out_unlock:
    audiose_lock_give();
out:
    return rc;
}

/* ------------------------------------------------------------------ */
/* Self test (QEMU verification)                                       */
/* ------------------------------------------------------------------ */

/* Startup chime + shutter arming + selftest driven by CBR_SECONDS_CLOCK
 * (ZERO task_create() in MODULE_INIT!).
 *   boot_phase 0 (tick 1, ~0.5-1s after boot): play STARTUP.WAV if enabled
 *   boot_phase 1 (tick 2, ~1s later): arm shutter clip into Canon AudioSE RAM
 *   boot_phase 2: idle (except selftest if configured) */
static int audiose_boot_phase;
/* 1 when pcm_buf holds the shutter clip (not the one-shot startup chime). */
static int audiose_clip_loaded;

/* Startup chime state. The chime is READ in MODULE_INIT (the only SD-safe
 * window) but PLAYED from the first CBR tick, because at MODULE_INIT the module
 * cfg has not been parsed yet (audiose_startup was always its default there -
 * documented failure mode in analysis/R8_MENU_CLEANUP_PLAN.md 7.1) and because
 * Canon's ABeepObject may not be ready that early. Every decision is logged to
 * ML/AUDIOSE.LOG so a silent boot can be diagnosed instead of guessed. */
static int audiose_have_startup;    /* STARTUP.WAV exists and was loaded      */
static int audiose_startup_tries;   /* play attempts so far                   */

/* One line of startup diagnostics, kept in RAM. Writing it to the card from a
 * CBR while LiveView streams is exactly the FAT32 stall that makes Canon miss
 * the INT-10h deadline (SensorDriverState.c:2858), so the SD write only happens
 * on a tick where LiveView is off. */
static char audiose_log_ring[3][192];
static int  audiose_log_slot;
static int  audiose_log_pending;

static void audiose_log_flush(void)
{
    FILE *f;
    int i, n = 0;
    char out[3 * 192];

    if (!audiose_log_pending || lv) return;
    /* Rewrite the file with the last three lines instead of only the newest one:
     * the boot decision sequence (init -> first tick -> arm) is what makes a
     * silent boot diagnosable, and FIO_CreateFile truncates. */
    for (i = 0; i < 3; i++)
    {
        const char *s = audiose_log_ring[(audiose_log_slot + i) % 3];
        size_t l = strlen(s);
        if (!l || n + (int)l + 1 > (int)sizeof(out)) continue;
        memcpy(out + n, s, l); n += (int)l;
    }
    if (n <= 0) { audiose_log_pending = 0; return; }
    f = FIO_CreateFile("ML/AUDIOSE.LOG");
    if (f)
    {
        FIO_WriteFile(f, out, n);
        FIO_CloseFile(f);
        audiose_log_pending = 0;
    }
}

static void audiose_log_line(const char *txt)
{
    snprintf(audiose_log_ring[audiose_log_slot], sizeof(audiose_log_ring[0]), "%s", txt);
    audiose_log_slot = (audiose_log_slot + 1) % 3;
    audiose_log_pending = 1;
    audiose_log_flush();
}

static void audiose_log_pending_txt(const char *txt)
{
    audiose_log_line(txt);
}

static void audiose_log_startup(const char *tag, int a, int b, int c)
{
    char line[192];
    snprintf(line, sizeof(line),
        "startup: %s lv=%d file=%d cfg=%d phase=%d a=%d b=%d c=%d\n",
        tag, (int)lv, audiose_have_startup, (int)audiose_startup,
        audiose_boot_phase, a, b, c);
    audiose_log_line(line);
}

/* Loads the shutter clip into pcm_buf. Sets audiose_clip_loaded on success. */
static int audiose_load_clip(void)
{
    const char *path = audiose_clip_path();
    int rc = audiose_load(path);

    if (rc != 0)
    {
        if (!pcm_buf) audiose_clip_loaded = 0;
        return rc;
    }
    audiose_clip_loaded = 1;
    snprintf(audiose_clip_loaded_path, sizeof(audiose_clip_loaded_path), "%s", path);
    return 0;
}

static int audiose_clip_is_current(void)
{
    return audiose_clip_loaded && pcm_buf && pcm_len &&
           strcmp(audiose_clip_path(), audiose_clip_loaded_path) == 0;
}

static int audiose_load_chime(void)
{
    const char *path = audiose_startup_path();
    int rc = audiose_load_to(path, &chime_buf, &chime_len);

    if (rc == 0)
        snprintf(audiose_chime_loaded_path, sizeof(audiose_chime_loaded_path), "%s", path);
    return rc;
}

static unsigned int audiose_tick_cbr(unsigned int ctx)
{
    static int seen;

    (void)ctx;

    /* No SD card I/O in this CBR: a 26 kB WAV read (open+read+close) stalls
     * Canon's FAT32 driver for ~20-30 ms, which makes SensorDriverState miss the
     * INT-10h deadline and ASSERT (CRASH77/78). The startup chime is loaded and
     * played from audiose_init() instead, where R8 boot has fps=0 (no LV yet). */
    audiose_log_flush();

    /* AU6: if the configured half clip changed, drop the cached PCM so the next
     * press/preview loads the new file (SD read only happens when !lv). */
    if (audiose_halfshutter && !lv)
    {
        const char *hp = audiose_half_path();
        static char bad[48];            /* do not retry a missing file every second */
        if ((!half_loaded || strcmp(hp, audiose_half_loaded_path) != 0) && strcmp(hp, bad) != 0)
        {
            if (audiose_load_to(hp, &half_buf, &half_len) == 0)
            {
                half_loaded = 1;
                snprintf(audiose_half_loaded_path, sizeof(audiose_half_loaded_path), "%s", hp);
            }
            else snprintf(bad, sizeof(bad), "%s", hp);
        }
    }

    /* Lazy one-shot scan: if the module was loaded while LiveView was already
     * streaming, init could not read the SD. Do it on the first tick where LV is
     * off, so the Clip picker shows the real file list without a reboot. */
    if (!snd_scanned && !lv) audiose_scan_clips();

    /* Arm the shutter clip as soon as it can be loaded, independently of the
     * chime: the chime may have to wait for LiveView to stop (its WAV cannot be
     * read while LV streams), and that must not delay the shutter sound. */
    if (audiose_enabled)
    {
        static char bad[48];            /* do not retry a missing file every second */
        const char *cp = audiose_clip_path();

        if (!lv && !audiose_clip_is_current() && strcmp(cp, bad) != 0 &&
            audiose_load_clip() != 0)
            snprintf(bad, sizeof(bad), "%s", cp);

        /* Arming copies into the buffer a short clip may still be playing from
         * (24 KB = 0.51 s), so wait until the last sound is over. */
        if (!audiose_armed_ok && audiose_clip_loaded && pcm_buf && pcm_len &&
            get_ms_clock() - audiose_last_play_ms > 700)
            audiose_armed_ok = (audiose_arm() == 0);
    }
    else if (audiose_armed_ok)
    {
        audiose_disarm();               /* switched OFF: stock sounds back */
        audiose_armed_ok = 0;
    }

    /* Startup chime: one shot, on the first tick where the WAV can be read.
     * MODULE_INIT often runs with LiveView already streaming, so the file is
     * loaded late here (only when !lv) and played in the same tick; if LV never
     * stops within ~60 s the chime is skipped with a logged reason. */
    if (audiose_boot_phase == 0)
    {
        if (!audiose_startup)
        {
            audiose_log_startup("cfg_off", 0, 0, 0);
            audiose_boot_phase = 2;
        }
        else if (!audiose_have_startup)
        {
            if (!lv)
            {
                uint32_t ssz = 0;
                const char *sp = audiose_startup_path();
                if (FIO_GetFileSize(sp, &ssz) == 0 && ssz > 44 &&
                    audiose_load_chime() == 0)
                {
                    audiose_have_startup = 1;
                    audiose_log_startup("loaded_late", (int)ssz, 0, 0);
                }
                else
                {
                    audiose_log_startup("no_file", 0, (int)ssz, 0);
                    audiose_boot_phase = 2;
                }
            }
            else
            {
                if (audiose_startup_tries == 0) audiose_log_startup("wait_lv", 0, 0, 0);
                if (++audiose_startup_tries > 60)     /* ~60 s at 1 Hz */
                {
                    audiose_log_startup("giveup_lv", audiose_startup_tries, 0, 0);
                    audiose_boot_phase = 2;
                }
            }
        }
        if (audiose_boot_phase == 0 && audiose_have_startup && chime_buf && chime_len)
        {
            int prc = audiose_play_from(audiose_slot_value(), chime_buf, chime_len);
            if (prc == 0)
            {
                audiose_have_startup = 0;      /* one-shot; a later tick re-arms */
                audiose_boot_phase = 2;
                audiose_log_startup("played", prc, 0, 0);
            }
            else if (++audiose_startup_tries >= 5)
            {
                audiose_have_startup = 0;
                audiose_boot_phase = 2;
                audiose_log_startup("play_fail", prc, audiose_startup_tries, 0);
            }
        }
    }

    if (audiose_half_count)
        audiose_half_count = 0;

    if (!audiose_selftest || lv) return 0;
    if (++seen < (int)audiose_selftest) return 0;

    if (!audiose_clip_loaded)
    {
        if (audiose_load_clip() != 0) return 0;
    }
    audiose_play(audiose_slot_value());
    return 0;
}

/* Half-shutter custom sound: triggers non-blocking SE_BeepStart() when
 * BGMT_PRESS_HALFSHUTTER (0x9F on R8 1.5.0) is pressed outside ML Menu.
 * Always returns 1 (pass key through to Canon AF/metering). */
static unsigned int audiose_keypress_raw_cbr(unsigned int ctx)
{
    static int last_ms;
    struct event *ev = (struct event *)ctx;

    if (!audiose_halfshutter || !ev || gui_menu_shown())
        return 1;
    if (ev->param != 0x9F) /* BGMT_PRESS_HALFSHUTTER */
        return 1;
    if (!(pcm_buf && pcm_len) && !(half_loaded && half_buf && half_len))
        return 1;

    int now = get_ms_clock();
    if (now - last_ms < 400)
        return 1;
    last_ms = now;

    audiose_half_count++;
    if (half_loaded && half_buf && half_len)
        audiose_play_from(audiose_slot_value(), half_buf, half_len);
    else
        audiose_play(audiose_slot_value());
    return 1;
}

/* ------------------------------------------------------------------ */
/* Menu                                                                */
/* ------------------------------------------------------------------ */

static void audiose_load_shutter(void *priv, int delta)
{
    (void)priv; (void)delta;
    int err;

    if (lv && !audiose_clip_is_current())
    {
        NotifyBox(2500, "Dang LiveView: tat LV roi Load & arm\n(tranh INT-10h)");
        return;
    }
    err = audiose_clip_is_current() ? 0 : audiose_load_clip();

    if (err)
        NotifyBox(2000, "AudioSE: %s\n%s (err %d)", audiose_clip_path(),
                  err == -3 ? "must be 24 kHz/16-bit/mono" : "cannot load", err);
    else
    {
        audiose_armed_ok = (audiose_arm() == 0);
        NotifyBox(2000, "AudioSE: armed %s\n%d ms", audiose_clip_path(),
                  (int)(pcm_len / 2 / 24));
    }
}

static void audiose_test(void *priv, int delta)
{
    (void)priv; (void)delta;
    uint32_t slot = audiose_slot_value();
    int lrc = audiose_load_clip();
    int prc = (lrc == 0) ? audiose_play(slot) : -99;

    /* Dump full real-hardware diagnostics to ML/AUDIOSE.LOG */
    {
        uint32_t raw_ctx = *(volatile uint32_t *)AUDIOSE_CTX_GLOBAL;
        uint32_t raw_ab = *(volatile uint32_t *)0x0000FC6Cu;
        struct audiose_slot_backup *s = ctx_slot(slot);
        volatile uint32_t *ab = (volatile uint32_t *)(raw_ab & ~0x40000000u);
        uint32_t ab_err = 0, ab_ptr = 0, ab_len = 0, ab_dac = 0, ab_st = 0;

        msleep(250); /* let ABeepObject task process the queued SE_BeepStart job */
        if (ab)
        {
            ab_err = ab[0x2C / 4];
            ab_ptr = ab[0x30 / 4];
            ab_len = ab[0x34 / 4];
            ab_dac = ab[0x40 / 4];
            ab_st  = ab[0xB8 / 4];
        }
        char b[320];
        int n = snprintf(b, sizeof(b),
            "path=%s\nload_rc=%d pcm_buf=%x pcm_len=%d\n"
            "slot=%d se_id=%d ctx=%x abobj=%x\n"
            "slot_ptr=%x slot_len=%d play_rc=%d\n"
            "ab_err=%x ab_ptr=%x ab_len=%d ab_dac=%x ab_st=%x\n",
            audiose_clip_path(), lrc, (unsigned)(uint32_t)pcm_buf, (int)pcm_len,
            (int)slot, se_id_for_slot(slot), (unsigned)raw_ctx, (unsigned)raw_ab,
            s ? (unsigned)s->ptr : 0u, s ? (int)s->len : -1, prc,
            (unsigned)ab_err, (unsigned)ab_ptr, (int)ab_len, (unsigned)ab_dac, (unsigned)ab_st);
        FILE *f = FIO_CreateFile("ML/AUDIOSE.LOG");
        if (f) { FIO_WriteFile(f, b, n); FIO_CloseFile(f); }
    }

    if (lrc)
        NotifyBox(2000, "AudioSE: load failed (%d)\n%s", lrc, audiose_clip_path());
    else if (prc)
        NotifyBox(2000, "AudioSE: play failed (%d)", prc);
    else
        NotifyBox(1500, "AudioSE: played %d ms", (int)(pcm_len / 2 / 24));
}

/* ------------------------------------------------------------------ */
/* Menu                                                                */
/* ------------------------------------------------------------------ */

static void audiose_rescan(void *priv, int delta)
{
    (void)priv; (void)delta;
    int was = snd_count;
    /* A directory walk is synchronous FAT32 I/O. While LiveView streams that can
     * make Canon miss the INT-10h deadline (SensorDriverState.c:2858), so refuse
     * and let the automatic !lv scan pick it up instead. */
    if (lv)
    {
        NotifyBox(2500, "Dang LiveView: hay tat LV roi Rescan\n(hoac reboot - tu quet khi !lv)");
        return;
    }
    audiose_scan_clips();
    if (audiose_clip >= snd_count) audiose_clip = 0;
    NotifyBox(2000, "ML/SOUNDS: %d clip%s (truoc %d)",
              snd_count, snd_count == 1 ? "" : "s", was);
}

static int fsg_str_has_ci(const char *hay, const char *needle)
{
    size_t i, j, hl, nl;
    if (!hay || !needle) return 0;
    hl = strlen(hay); nl = strlen(needle);
    if (nl == 0 || hl < nl) return 0;
    for (i = 0; i + nl <= hl; i++)
    {
        for (j = 0; j < nl; j++)
        {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (j == nl) return 1;
    }
    return 0;
}

/* Pick-list entries: label list + max come from the ML/SOUNDS scan; a negative
 * configured value means "category default" and is mapped into the list here. */
static MENU_UPDATE_FUNC(audiose_pick_update)
{
    int *val = (int *)entry->priv;
    /* -1 means "category default" (startup chime / same clip as shutter). It has to
     * be a real, selectable value: the old code rewrote it to 0 on every redraw,
     * which both pinned the picker at 0 (so the value could only move forward) and
     * silently replaced the startup chime with whatever sound sat at index 0. */
    int has_default = (entry->priv != &audiose_clip);

    entry->min = has_default ? -1 : 0;
    if (snd_count > 0)
    {
        entry->choices = has_default ? snd_choices_def : snd_choices;
        entry->max = snd_count - 1;
    }
    else
    {
        /* Never NULL: menu.c indexes choices[value] without a NULL check. */
        entry->choices = has_default ? snd_fallback_def : snd_fallback;
        entry->max = AUDIOSE_NCLIPS - 1;
    }

    if (val)
    {
        if (*val > entry->max) *val = entry->max;
        if (*val < entry->min) *val = entry->min;
    }
}

static void audiose_play_retry(const char *path, void **pbuf, uint32_t *plen, int *loaded)
{
    int rc = audiose_load_to(path, pbuf, plen);
    if (loaded) *loaded = (rc == 0);
    if (rc)
        NotifyBox(2000, "AudioSE: %s\n(khong doc duoc, rc=%d)", path, rc);
    else
        NotifyBox(1500, "AudioSE: %d ms\n%.24s", (int)(*plen / 2 / 24), path);
}

static void audiose_preview_startup(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!(chime_buf && chime_len) ||
        strcmp(audiose_startup_path(), audiose_chime_loaded_path) != 0)
    {
        if (lv) { NotifyBox(2500, "Dang LiveView: tat LV roi Preview\n(tranh INT-10h)"); return; }
        if (audiose_load_chime() != 0)
        { NotifyBox(2000, "AudioSE: khong doc duoc startup clip"); return; }
    }
    audiose_play_from(audiose_slot_value(), chime_buf, chime_len);
    NotifyBox(1200, "AudioSE: startup %d ms", (int)(chime_len / 2 / 24));
}

static void audiose_preview_shutter(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!audiose_clip_is_current())
    {
        if (lv) { NotifyBox(2500, "Dang LiveView: tat LV roi Preview\n(tranh INT-10h)"); return; }
        if (audiose_load_clip() != 0) { NotifyBox(2000, "AudioSE: khong doc duoc clip"); return; }
    }
    audiose_play(audiose_slot_value());
    NotifyBox(1200, "AudioSE: shutter %d ms", (int)(pcm_len / 2 / 24));
}

static void audiose_preview_half(void *priv, int delta)
{
    (void)priv; (void)delta;
    const char *hp = audiose_half_path();
    if (!(half_loaded && half_buf && half_len) ||
        strcmp(hp, audiose_half_loaded_path) != 0)
    {
        if (lv) { NotifyBox(2500, "Dang LiveView: tat LV roi Preview\n(tranh INT-10h)"); return; }
        if (audiose_load_to(hp, &half_buf, &half_len) == 0)
        {
            half_loaded = 1;
            snprintf(audiose_half_loaded_path, sizeof(audiose_half_loaded_path), "%s", hp);
        }
    }
    if (half_loaded && half_buf && half_len)
    {
        audiose_play_from(audiose_slot_value(), half_buf, half_len);
        NotifyBox(1500, "AudioSE: half %.24s", hp);
    }
    else
    {
        NotifyBox(2000, "AudioSE: %s\n(khong doc duoc)", hp);
    }
}

static struct menu_entry audiose_startup_menu[] =
{
    { .name = "Enabled", .priv = &audiose_startup, .max = 1,
      .choices = (const char *[]) {"OFF", "ON"},
      .help = "Phat clip khi bat may (doc tu SD luc boot, phat o tick dau)." },
    { .name = "Clip", .priv = &audiose_startup_clip, .update = audiose_pick_update,
      .help = "Chon file .WAV trong ML/SOUNDS cho startup." },
    { .name = "Preview", .select = audiose_preview_startup,
      .help = "Nghe thu clip startup." },
    MENU_EOL
};

static struct menu_entry audiose_shutter_menu[] =
{
    { .name = "Enabled", .priv = &audiose_enabled, .max = 1,
      .choices = (const char *[]) {"OFF", "ON"},
      .help = "Thay tieng man trap cua Canon bang clip ML/SOUNDS." },
    { .name = "Clip", .priv = &audiose_clip, .update = audiose_pick_update,
      .help = "Chon file .WAV trong ML/SOUNDS cho man trap." },
    { .name = "Preview", .select = audiose_preview_shutter,
      .help = "Nghe thu clip man trap." },
    { .name = "Load & arm now", .select = audiose_load_shutter,
      .help = "Nap clip va thay slot AudioSE ngay (khong can reboot)." },
    MENU_EOL
};

static struct menu_entry audiose_half_menu[] =
{
    { .name = "Enabled", .priv = &audiose_halfshutter, .max = 1,
      .choices = (const char *[]) {"OFF", "ON"},
      .help = "Phat clip khi nhan nua shutter (AF)." },
    { .name = "Clip", .priv = &audiose_half_clip, .update = audiose_pick_update,
      .help = "Chon file .WAV cho nua shutter; mac dinh = clip man trap." },
    { .name = "Preview", .select = audiose_preview_half,
      .help = "Nghe thu clip nua shutter." },
    MENU_EOL
};

/* Top-level array: NO MENU_EOL here (menu_add_internal walks COUNT(..) entries
 * and would ASSERT on a NULL name - the same bug that crashed fshook). */
static struct menu_entry audiose_menu[] = {
    { .name = "Startup sound", .select = menu_open_submenu,
      .children = audiose_startup_menu,
      .help = "Bat/tat va chon clip phat khi khoi dong may." },
    { .name = "Shutter sound", .select = menu_open_submenu,
      .children = audiose_shutter_menu,
      .help = "Bat/tat va chon clip cho man trap." },
    { .name = "Half-shutter sound", .select = menu_open_submenu,
      .children = audiose_half_menu,
      .help = "Bat/tat va chon clip cho nua shutter (AF)." },
    { .name = "Gain (%)", .priv = &audiose_gain, .min = 0, .max = 400,
      .help = "Tang/giam am luong khi nap clip." },
    { .name = "Rescan ML/SOUNDS", .select = audiose_rescan,
      .help = "Quet lai thu muc ML/SOUNDS sau khi copy them file .WAV." },
};

/* Verification hook: when ML/SOUNDS/TEST.PLAY exists on the card, the clip is
 * loaded and handed to Canon's audio engine right from MODULE_INIT (config
 * values are still at their defaults at that point, so a file is used as the
 * gate). QEMU's R8_AUDIO_SNIFF then captures the exact PCM the engine is given,
 * which is how this module was validated end to end. */
static void aud_selftest_at_init(void)
{
    uint32_t sz = 0;

    if (FIO_GetFileSize("ML/SOUNDS/TEST.PLAY", &sz) != 0)
    {
        return;                       /* production: never auto-play */
    }

    /* CONFIG values are still at their defaults here, so fall back through the
     * shipped presets instead of trusting audiose.clip. */
    if (audiose_load(audiose_clip_path()) != 0 &&
        audiose_load("ML/SOUNDS/VINEBOOM.WAV") != 0 &&
        audiose_load("ML/SOUNDS/STOCK_SE3.WAV") != 0)
    {
        return;
    }

    /* ML/SOUNDS/DIRECT.ON selects the direct DAC kick, which the QEMU model can
     * observe end to end; without it the real SE_BeepStart() engine is used. */
    if (FIO_GetFileSize("ML/SOUNDS/DIRECT.ON", &sz) == 0)
    {
        audiose_play_direct();
    }
    else
    {
        audiose_play(audiose_slot_value());
    }
}

static unsigned int audiose_init(void)
{
    /* ZERO task_create() in MODULE_INIT (prevents SensorDriverState INT-10h race).
     * Timeline now:
     *   init      : load + play STARTUP.WAV - safe SD I/O window (R8 boot has fps=0,
     *               LiveView not streaming yet, so no INT-10h deadline to miss).
     *   tick 1..  : arm the shutter clip (SD I/O only while !lv).
     */
    /* Lock first: everything below may play/arm audio. */
    audiose_lock_init();

    /* Fallback labels first (no SD I/O), then the real scan only when it is safe. */
    audiose_init_fallback_choices();
    if (!lv || audiose_startup_lv) audiose_scan_clips();

    aud_selftest_at_init();
    /* Only do boot-time SD WAV reads when LiveView is NOT streaming yet (!lv).
     * When module_load_all() runs after LV 50fps has started, synchronous FAT32
     * I/O here stalls Canon's INT-10h pipeline (SensorDriverState.c:2858).
     * The chime is only READ here; it is played from the first tick so the cfg
     * (audiose_startup) has been parsed by then. */
    audiose_boot_phase = 0;
    audiose_have_startup = 0;
    audiose_startup_tries = 0;
    if (!lv || audiose_startup_lv)
    {
        uint32_t ssz = 0;
        const char *sp = audiose_startup_path();
        if (FIO_GetFileSize(sp, &ssz) == 0 && ssz > 44)
        {
            int lrc = audiose_load_chime();
            if (lrc == 0)
            {
                audiose_have_startup = 1;
                audiose_log_startup("loaded", lrc, (int)ssz, 0);
            }
            else
            {
                audiose_log_startup("load_fail", lrc, (int)ssz, 0);
            }
        }
        else
        {
            audiose_log_startup("no_file", 0, (int)ssz, 0);
        }

        /* Half-shutter clip: preload its own PCM when it is a different file,
         * so the AF path never touches the SD card. */
        if (audiose_halfshutter)
        {
            const char *hp = audiose_half_path();
            if (strcmp(hp, audiose_clip_path()) != 0 &&
                audiose_load_to(hp, &half_buf, &half_len) == 0)
            {
                half_loaded = 1;
                snprintf(audiose_half_loaded_path, sizeof(audiose_half_loaded_path), "%s", hp);
            }
        }

        /* Always preload & arm the shutter clip while the SD is safe: it must not
         * depend on whether a chime exists, otherwise a shutter press plays the
         * chime (they no longer share a buffer, but the slots must be armed). */
        if (audiose_enabled)
        {
            if (audiose_load_clip() == 0) audiose_armed_ok = (audiose_arm() == 0);
        }
    }
    else
    {
        /* LiveView already streaming at module load: SD reads are unsafe, so the
         * chime is skipped (the clip is armed later from a tick when !lv). */
        audiose_log_startup("deferred_lv", 0, 0, 0);
    }
    menu_add("Audio", audiose_menu, COUNT(audiose_menu));
    return 0;
}

static unsigned int audiose_deinit(void)
{
    /* Give the stock pointer/length back to Canon before releasing our buffer,
     * otherwise a later shutter press would DMA from freed RAM. */
    audiose_disarm();
    if (pcm_buf)  { fio_free(pcm_buf);  pcm_buf = 0;  pcm_len = 0; }
    if (half_buf)  { fio_free(half_buf);  half_buf = 0;  half_len = 0;  half_loaded = 0; }
    if (chime_buf) { fio_free(chime_buf); chime_buf = 0; chime_len = 0; }
    if (work_stock) { free(work_stock); work_stock = 0; }
    return 0;
}

/* Modules are entered through this block, NOT through INIT_FUNC(): using the
 * core-only INIT_FUNC() macro left the module silent (no menu, no handler). */
MODULE_INFO_START()
    MODULE_INIT(audiose_init)
    MODULE_DEINIT(audiose_deinit)
MODULE_INFO_END()

/* Without these two blocks the loader does not register our CONFIG_INTs nor our
 * property handlers with the ML core, so nothing would ever fire. */
MODULE_CONFIGS_START()
    MODULE_CONFIG(audiose_enabled)
    MODULE_CONFIG(audiose_slot_idx)
    MODULE_CONFIG(audiose_gain)
    MODULE_CONFIG(audiose_clip)
    MODULE_CONFIG(audiose_startup_clip)
    MODULE_CONFIG(audiose_half_clip)
    MODULE_CONFIG(audiose_startup)
    MODULE_CONFIG(audiose_startup_lv)
    MODULE_CONFIG(audiose_halfshutter)
    MODULE_CONFIG(audiose_selftest)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, audiose_tick_cbr, 0)
    MODULE_CBR(CBR_KEYPRESS_RAW, audiose_keypress_raw_cbr, 0)
MODULE_CBRS_END()

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(0x12000001)   /* PROP_MECHA_COUNTER */
MODULE_PROPHANDLERS_END()
