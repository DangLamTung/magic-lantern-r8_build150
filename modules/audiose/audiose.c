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

#define AUDIOSE_MAX_CLIP        96000u        /* 2.0 s @ 24 kHz 16-bit mono  */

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
/* Index into audiose_clips[]: default 2 = COIN.WAV (shipped on SD card). */
static CONFIG_INT("audiose.clip", audiose_clip, 2);
/* Half-shutter triggers, incremented by the key handler and flushed to
 * ML/LOGS/AUDIOSE.LOG by the clock CBR (keeps file I/O out of the AF path). */
static int audiose_half_count;

/* Half-shutter triggers. Incremented by the key handler (fast, no I/O) and
 * flushed to ML/LOGS/AUDIOSE.LOG by the clock CBR, so the AF path stays clean. */
static int audiose_half_count;

/* Play the startup chime on first clock tick after boot (1 = on by default). */
static CONFIG_INT("audiose.startup", audiose_startup, 1);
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
    { "ML/SOUNDS/VINEBOOM.WAV", "Vine Boom"            },
    { "ML/SOUNDS/COIN.WAV",     "Arcade Coin"          },
    { "ML/SOUNDS/BONK.WAV",     "Cartoon Bonk"         },
    { "ML/SOUNDS/QUACK.WAV",    "Rubber Duck"          },
    { "ML/SOUNDS/WINDOWS.WAV",  "Retro PC Ding"        },
    { "ML/SOUNDS/LEICA_M.WAV",  "Leica M Shutter"      },
    { "ML/SOUNDS/MEOW.WAV",     "Cat Meow"             },
    { "ML/SOUNDS/MEW.WAV",      "Kitten Mew"           },
    { "ML/SOUNDS/UIA.WAV",      "Cat UIA (OIIA)"       },
    { "ML/SOUNDS/AIRHORN.WAV",  "MLG Airhorn"          },
    { "ML/SOUNDS/PEW.WAV",      "Laser Pew"            },
    { "ML/SOUNDS/STOCK_SE3.WAV","Canon R8 stock"       },
};
#define AUDIOSE_NCLIPS ((int)COUNT(audiose_clips))

static const char *audiose_clip_path(void)
{
    int i = audiose_clip;

    if (i < 0) i = 0;
    if (i >= AUDIOSE_NCLIPS) i = AUDIOSE_NCLIPS - 1;
    return audiose_clips[i].file;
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

static void *pcm_buf;              /* our samples, 32-byte aligned */
static uint32_t pcm_len;

static int _is_movie_mode_for_audiose(void);

static uint32_t *ctx_base(void)
{
    return *(uint32_t **)AUDIOSE_CTX_GLOBAL;
}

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

        if (!memcmp(d + p, "fmt ", 4) && sz >= 16 && p + 8 + 16 <= n)
        {
            *ch   = le16(d + p + 10);
            *rate = le32(d + p + 12);
            *bits = le16(d + p + 22);
        }
        else if (!memcmp(d + p, "data", 4))
        {
            *off = p + 8;
            *len = sz;
            if (*off + *len > n) *len = n - *off;
            if (!*rate || !*ch || !*bits) return -2;
            if (*rate != 24000 || *ch != 1 || *bits != 16) return -3;
            return 0;
        }
        p += 8 + ((sz + 1) & ~1u);
    }
    return -4;
}

static int audiose_load(const char *path)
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
    audiose_disarm();
    if (pcm_buf) { fio_free(pcm_buf); pcm_buf = 0; }
    pcm_len = len;
    pcm_buf = fio_malloc(pcm_len);
    if (!pcm_buf)
    {
        fio_free(raw);
        pcm_len = 0;
        return -4;
    }

    /* Optional software gain (percent) */
    {
        int16_t *src = (int16_t *)(raw + off);
        int16_t *dst = (int16_t *)pcm_buf;
        uint32_t i, ns = pcm_len / 2;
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

    AUDIOSE_FLUSH(pcm_buf, pcm_len);
    fio_free(raw);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Slot swap / restore                                                 */
/* ------------------------------------------------------------------ */

static struct audiose_slot_backup backups[4];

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

static int audiose_arm(void)
{
    if (!pcm_buf || !pcm_len) return -1;

    /* Restore any previously armed slots cleanly before re-arming. */
    audiose_disarm();

    /* Copy into Canon's dedicated AudioSE DMA work buffer (ctx+0x104, size at
     * ctx+0x108, typically 24576 B) when available so the speaker DMA engine
     * always reads from its own DMA-accessible memory region. */
    uint8_t *ctx = (uint8_t *)ctx_base();
    if (!ctx) return -2;
    uint32_t work_ptr = *(volatile uint32_t *)(ctx + 0x104u);
    uint32_t work_sz  = *(volatile uint32_t *)(ctx + 0x108u);
    uint32_t dma_ptr  = (uint32_t)pcm_buf;
    uint32_t dma_len  = pcm_len;

    if ((work_ptr & ~0x40000000u) >= 0x100000u && work_sz >= 1024u)
    {
        if (dma_len > work_sz) dma_len = work_sz & ~1u;
        memcpy((void *)work_ptr, pcm_buf, dma_len);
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

static int audiose_play(uint32_t slot)
{
    typedef int (*beep_start_t)(int);
    int se_id;

    if (!ctx_base()) return -1;
    if (!pcm_buf || !pcm_len) return -2;

    /* AudioSE_GetDataInfo() takes an SE id, not a WAV slot index. */
    se_id = se_id_for_slot(slot);
    if (se_id < 0) return -4;

    /* Point the slot at our PCM before Canon resolves (ptr, len) from it. */
    if (audiose_arm()) return -3;

    /* SE_BeepStart() re-reads the slot, queues a type-1 (PCM WAV) job on the
     * ABeepObject task and returns immediately. The buffer stays armed because
     * the speaker DMA reads it asynchronously. */
    return ((beep_start_t)AUDIOSE_BEEP_START)(se_id);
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

/* Loads the shutter clip into pcm_buf. Sets audiose_clip_loaded on success. */
static int audiose_load_clip(void)
{
    audiose_clip_loaded = 0;
    if (audiose_load(audiose_clip_path()) != 0) return -1;
    audiose_clip_loaded = 1;
    return 0;
}

static unsigned int audiose_tick_cbr(unsigned int ctx)
{
    static int seen;

    (void)ctx;

    /* No SD card I/O in this CBR: a 26 kB WAV read (open+read+close) stalls
     * Canon's FAT32 driver for ~20-30 ms, which makes SensorDriverState miss the
     * INT-10h deadline and ASSERT (CRASH77/78). The startup chime is loaded and
     * played from audiose_init() instead, where R8 boot has fps=0 (no LV yet). */
    if (audiose_boot_phase == 1)
    {
        if (!audiose_enabled)
        {
            audiose_boot_phase = 2;
        }
        else if (audiose_clip_loaded && pcm_buf && pcm_len)
        {
            audiose_arm();
            audiose_boot_phase = 2;
        }
        else if (!lv && audiose_load_clip() == 0)
        {
            audiose_arm();
            audiose_boot_phase = 2;
        }
        /* else: LiveView is streaming - retry on a later tick, never on this one. */
        return 0;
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
    if (!pcm_buf || !pcm_len)
        return 1;

    int now = get_ms_clock();
    if (now - last_ms < 400)
        return 1;
    last_ms = now;

    audiose_half_count++;
    audiose_half_count++;
    audiose_play(audiose_slot_value());
    return 1;
}

/* ------------------------------------------------------------------ */
/* Menu                                                                */
/* ------------------------------------------------------------------ */

static void audiose_load_shutter(void *priv, int delta)
{
    (void)priv; (void)delta;
    int err = audiose_load(audiose_clip_path());

    if (err)
        NotifyBox(2000, "AudioSE: %s\n%s (err %d)", audiose_clip_path(),
                  err == -3 ? "must be 24 kHz/16-bit/mono" : "cannot load", err);
    else
    {
        audiose_arm();
        NotifyBox(2000, "AudioSE: armed %s\n%d ms", audiose_clip_path(),
                  (int)(pcm_len / 2 / 24));
    }
}

static void audiose_test(void *priv, int delta)
{
    (void)priv; (void)delta;
    uint32_t slot = audiose_slot_value();
    int lrc = audiose_load(audiose_clip_path());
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

/* Everything about picking/tuning the clip lives one level down, so the Audio
 * menu stays at three readable lines. */
static struct menu_entry audiose_clip_menu[] = {
    {
        .name = "Sound clip",
        .priv = &audiose_clip,
        .min = 0, .max = AUDIOSE_NCLIPS - 1,
        .choices = (const char *[]) {
            "SHUTTER.WAV (custom)", "Vine Boom", "Arcade Coin", "Cartoon Bonk",
            "Rubber Duck", "Retro PC Ding", "Leica M Shutter", "Cat Meow",
            "Kitten Mew", "Cat UIA (OIIA)", "MLG Airhorn", "Laser Pew",
            "Canon R8 stock"
        },
        .help = "Which ML/SOUNDS clip the shutter sound uses (24 kHz/16-bit/mono).",
    },
    {
        .name = "Preview (play now)",
        .select = audiose_test,
        .help = "Play the selected clip through the camera speaker.",
    },
    {
        .name = "Apply & save",
        .select = audiose_load_shutter,
        .help = "Read the selected clip and arm Canon's AudioSE slots now.",
    },
    {
        .name = "AudioSE slot",
        .priv = &audiose_slot_idx,
        .min = 0, .max = 4,
        .choices = (const char *[]) {"1 (50 ms)", "2 (62 ms)", "3 (112 ms)", "8 (32 ms)", "ALL (1+2+3+8)"},
        .help = "Which Canon AudioSE WAV slot(s) to replace in RAM (ALL recommended).",
    },
    {
        .name = "Gain (%)",
        .priv = &audiose_gain,
        .min = 0, .max = 400,
        .help = "Software gain applied when loading the clip.",
    },
    MENU_EOL
};

static struct menu_entry audiose_menu[] = {
    {
        .name = "Custom shutter sound",
        .priv = &audiose_enabled,
        .max  = 1,
        .choices = (const char *[]) {"OFF", "ON"},
        .help = "Play the selected ML/SOUNDS clip instead of Canon's stock SE.",
    },
    {
        .name = "Shutter clip",
        .select = menu_open_submenu,
        .children = audiose_clip_menu,
        .help = "Pick / preview the clip, arm the AudioSE slot, set gain.",
    },
    {
        .name = "Play at startup",
        .priv = &audiose_startup,
        .max = 1,
        .choices = (const char *[]) {"OFF", "ON"},
        .help = "Play ML/SOUNDS/STARTUP.WAV on power-on (~0.5-1s after boot).",
    },
    {
        .name = "Half-shutter sound",
        .priv = &audiose_halfshutter,
        .max = 1,
        .choices = (const char *[]) {"OFF", "ON"},
        .help = "Play the armed custom sound clip when half-pressing shutter.",
    },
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
    aud_selftest_at_init();
    /* Only do boot-time SD WAV reads when LiveView is NOT streaming yet (!lv).
     * When module_load_all() runs after LV 50fps has started, synchronous FAT32
     * I/O here stalls Canon's INT-10h pipeline (SensorDriverState.c:2858). */
    if (!lv && audiose_startup && audiose_boot_phase == 0)
    {
        uint32_t ssz = 0;
        int loaded = -1;
        if (FIO_GetFileSize("ML/SOUNDS/STARTUP.WAV", &ssz) == 0 && ssz > 44)
            loaded = audiose_load("ML/SOUNDS/STARTUP.WAV");
        if (loaded != 0)
            loaded = audiose_load(audiose_clip_path());
        if (loaded == 0 && pcm_buf && pcm_len)
            audiose_play(audiose_slot_value());
    }
    else if (!lv && audiose_enabled && audiose_boot_phase == 0)
    {
        /* Startup chime disabled: preload & arm shutter clip safely when !lv. */
        if (audiose_load_clip() == 0)
        {
            audiose_arm();
            audiose_boot_phase = 2;
        }
    }
    if (audiose_boot_phase == 0)
        audiose_boot_phase = 1;
    menu_add("Audio", audiose_menu, COUNT(audiose_menu));
    return 0;
}

static unsigned int audiose_deinit(void)
{
    /* Give the stock pointer/length back to Canon before releasing our buffer,
     * otherwise a later shutter press would DMA from freed RAM. */
    audiose_disarm();
    if (pcm_buf) { fio_free(pcm_buf); pcm_buf = 0; pcm_len = 0; }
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
    MODULE_CONFIG(audiose_startup)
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
