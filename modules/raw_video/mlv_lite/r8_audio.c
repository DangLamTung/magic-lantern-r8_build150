/** MLV sound on the EOS R8 1.5.0, see r8_audio.h and docs/R8_MLV_AUDIO.md.
 *
 * Nothing here patches ROM or writes Canon's variables. The order of the calls is the one
 * of Canon's factory recording test (0xE0167F38 / 0xE0168054), which records PCM too:
 *
 *   SoundDev_SetAudioInit(1, hdmi, sync, format)   take the movie sound device
 *   SoundDev_SetRecParam(param)                    format and callbacks
 *   SoundDev_SetMovieStart(2)                      start the DMA
 *   SoundDev_SetInStart()                          deliver from the next frame on
 *   SoundDev_SetMovieStop(3)                       the rest comes in the stop callback
 *   SoundDev_SetAudioEnd(4)                        give the device back
 *
 * Canon asserts when these come in the wrong state, so r8_audio_check() looks first.
 */

#include "r8_audio.h"

#ifndef R8_AUDIO_HOST_TEST      /* a test on a computer has its own */

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>
#include <timer.h>

/* data memory barrier; modules are built for ARMv5, which has no dmb instruction */
#define AUD_BARRIER() __asm__ __volatile__ ("mcr p15, 0, %0, c7, c10, 5" :: "r" (0) : "memory")
#include "r8_audio_ring.h"

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define SND_AudioInit   ((int (*)(int id, int hdmi, int sync, int format)) 0xE080D1F7)
#define SND_RecParam    ((int (*)(void *param))                            0xE080D953)
#define SND_MovieStart  ((int (*)(int id))                                 0xE080D317)
#define SND_MovieStop   ((int (*)(int id))                                 0xE080D357)
#define SND_AudioEnd    ((int (*)(int id))                                 0xE080D397)
#define SND_InStart     ((int (*)(void))                                   0xE080D433)
/* write position in the PCM ring, from the DMA registers */
#define APROC_WriteOffset ((uint32_t (*)(void))                            0xE02C48EF)

#endif

/* ACTRL: Canon's audio device state machine */
#define ACTRL_CTX       RD32(0xFC70)
#define ACTRL_OFS_OBJ   4           /* state object, see canon_state() */
#define ACTRL_IDLE      1
#define ACTRL_REC_ON    4           /* also in standby, for the level meter */
#define ACTRL_OFS_SYNC  0x64
#define ACTRL_OFS_BITS  0xF8        /* who uses the device */
#define ACTRL_OFS_MODE  0xFC
#define ACTRL_BITS_REC  0x101001    /* movie, voice memo, USB camera */

/* AStrm: the stream itself, 0 = stopped */
#define ASTRM_CTX       RD32(0xFC80)
#define ASTRM_OFS_OBJ   8           /* +4 is its task */

/* AprocCtrl: buffers of the audio DMA */
#define APROC_ENDIAN    RD32(0xFBC8 + 0x1C)
#define APROC_BUFFERS   RD32(0xFBC8 + 0x38)
#define APROC_OFS_ADDR  0x0C
#define APROC_OFS_SIZE  0x34

#define IS_RAM(a)       ((a) >= 0x1000 && (a) < 0xC0000000 && !((a) & 3))

/* parameter of SoundDev_SetRecParam */
struct rec_stream
{
    uint32_t enable;
    uint32_t rate, bits, channels;
    uint32_t endian;
    uint32_t reserved_14;
    uint32_t kind;                  /* 0 AAC, 1 PCM, 4 not used */
    uint32_t codec_offset;
    void    *ctx;
    int    (*start_cbr)(void *ctx, int err);
    int    (*data_cbr)(void *ctx, const uint32_t *info);
    int    (*stop_cbr)(void *ctx, const uint32_t *info);
    void   (*full_cbr)(void *ctx, int err);
};

struct rec_param
{
    uint32_t reserved_00, bitrate;
    uint32_t sync;
    uint32_t cbr;
    uint32_t hdmi, mute;
    uint32_t rtp_cbr, rtp_ctx, uac_cbr, uac_ctx;
    struct rec_stream stream[2];
};
_Static_assert(sizeof(void *) != 4 || sizeof(struct rec_param) == 0x90, "SoundDev_SetRecParam");

/* data and stop callback: words in info */
#define INFO_TOTAL      1
#define INFO_ADDR1      (0xD4 / 4)
#define INFO_SIZE1      (0xD8 / 4)
#define INFO_ADDR2      (0xDC / 4)
#define INFO_SIZE2      (0xE0 / 4)

enum { AUD_OFF, AUD_RUNNING, AUD_STOPPED };

static struct aud_ring ring;
static struct rec_param param;
static uint8_t *buf;            /* cached: the samples are collected and checked here */
static uint8_t *card_buf;       /* MLV: copy for the card */
static volatile int state;
static int log_ready;

static volatile int started, start_err, stopped;

static uint64_t start_us;           /* of the MLV */
static int64_t  first_us;           /* first sample, relative to start_us */
static int      timed, time_ok;
static struct { uint32_t state, bits, mode, sync, endian; } seen;
static int start_ms, stop_ms, no_start_cbr;

static uint32_t now_us(void) { return (uint32_t) get_us_clock(); }
static const uint8_t *ring_map(uint32_t addr) { return UNCACHEABLE(addr); }

/* Canon state objects: context -> object, +0x1C = state. The object is at another place in each context. */
static int canon_state(uint32_t ctx, int ofs_obj)
{
    if (!IS_RAM(ctx)) return -1;
    uint32_t obj = RD32(ctx + ofs_obj);
    return IS_RAM(obj) ? (int) RD32(obj + 0x1C) : -1;
}

/* These run in Canon's audio task: note and return.
 *
 * Canon's own callbacks also report a chunk as read (0xE080E156). That only serves its
 * "buffer full" callback (full_cbr, not set here): the DMA goes round in any case. We
 * check the age of the data instead, see aud_intact(). */
static void note(const uint32_t *info, int last)
{
    if (state != AUD_OFF && info)
        aud_push(&ring, info[INFO_ADDR1], info[INFO_SIZE1], info[INFO_ADDR2], info[INFO_SIZE2],
                 info[INFO_TOTAL], now_us(), last);
}

static int start_cbr(void *ctx, int err)
{
    (void)ctx;
    start_err = err;
    AUD_BARRIER();
    started = 1;
    return 0;
}

static int data_cbr(void *ctx, const uint32_t *info)
{
    note(info, 0);
    return 0;
}

static int stop_cbr(void *ctx, const uint32_t *info)
{
    note(info, 1);
    AUD_BARRIER();
    stopped = 1;
    return 0;
}

const char *r8_audio_check(void)
{
    uint32_t ctx = ACTRL_CTX;
    int s = canon_state(ctx, ACTRL_OFS_OBJ);

    if (s < 0) return "Canon audio not running";
    if (s == ACTRL_IDLE) return "turn on Canon Sound recording";
    if (s != ACTRL_REC_ON) return "Canon audio busy";
    if (RD32(ctx + ACTRL_OFS_BITS) & ACTRL_BITS_REC) return "sound device in use";

    uint32_t mode = RD32(ctx + ACTRL_OFS_MODE);
    if (mode >= 6 && mode <= 8) return "streaming mode";

    if (canon_state(ASTRM_CTX, ASTRM_OFS_OBJ) != 0) return "Canon audio stream busy";

    uint32_t m = APROC_BUFFERS;
    if (!IS_RAM(m)) return "no audio buffer";
    uint32_t addr = RD32(m + APROC_OFS_ADDR);
    uint32_t size = RD32(m + APROC_OFS_SIZE);
    if (!IS_RAM(addr) || size < 4 * AUD_MARGIN || size > 0x1000000 || (size & 3))
        return "unknown audio buffer";
    return 0;
}

static void wait_flag(volatile int *flag, int ms)
{
    for (int i = 0; i < ms && !*flag; i += 10)
        msleep(10);
}

static void free_buf(void)
{
    if (buf) free(buf);
    if (card_buf) free(card_buf);
    buf = card_buf = 0;
}

const char *r8_audio_start(uint64_t mlv_start, int for_card)
{
    if (state != AUD_OFF) return "still running";
    log_ready = 0;

    const char *why = r8_audio_check();
    if (why) return why;

    buf = malloc(AUD_BLOCK);
    card_buf = for_card ? fio_malloc(AUD_BLOCK) : 0;
    if (!buf || (for_card && !card_buf))
    {
        free_buf();
        return "no memory";
    }

    uint32_t ctx = ACTRL_CTX;
    seen.state = canon_state(ctx, ACTRL_OFS_OBJ);
    seen.bits = RD32(ctx + ACTRL_OFS_BITS);
    seen.mode = RD32(ctx + ACTRL_OFS_MODE);
    seen.sync = RD32(ctx + ACTRL_OFS_SYNC);
    seen.endian = APROC_ENDIAN;
    uint32_t sync = seen.sync < 8 ? seen.sync : 0;

    uint32_t m = APROC_BUFFERS;
    aud_init(&ring, RD32(m + APROC_OFS_ADDR), RD32(m + APROC_OFS_SIZE));
    start_us = mlv_start;
    first_us = 0;
    timed = time_ok = 0;
    started = start_err = stopped = no_start_cbr = 0;
    stop_ms = 0;

    memset(&param, 0, sizeof(param));
    param.sync = sync;
    param.stream[0].enable = 1;
    param.stream[0].rate = AUD_RATE;
    param.stream[0].bits = AUD_BITS;
    param.stream[0].channels = AUD_CHANNELS;
    param.stream[0].kind = 1;
    param.stream[0].start_cbr = start_cbr;
    param.stream[0].data_cbr = data_cbr;
    param.stream[0].stop_cbr = stop_cbr;
    param.stream[1].kind = 4;

    int t0 = get_ms_clock();
    if (SND_AudioInit(1, 0, sync, 1))
    {
        free_buf();
        return "SetAudioInit failed";
    }
    if (SND_RecParam(&param))
    {
        SND_AudioEnd(4);
        free_buf();
        return "SetRecParam failed";
    }

    state = AUD_RUNNING;
    if (SND_MovieStart(2))
    {
        r8_audio_stop();
        r8_audio_end();
        return "SND_MovieStart failed";
    }
    wait_flag(&started, 500);
    no_start_cbr = !started;
    if (!started || start_err)
    {
        r8_audio_stop();
        r8_audio_end();
        return started ? "Canon could not start" : "audio start timeout";
    }
    SND_InStart();
    start_ms = get_ms_clock() - t0;
    log_ready = 1;
    return 0;
}

void *r8_audio_block(int *size)
{
    static uint32_t number;
    if (state == AUD_OFF) return 0;

    /* Gate on ring.head != ring.tail (published AFTER first_us/first_bytes + AUD_BARRIER). */
    if (!timed && ring.head != ring.tail)
    {
        AUD_BARRIER();
        uint32_t offset = APROC_WriteOffset();
        uint32_t now = now_us();
        uint32_t t;
        /* after the stop the DMA does not move any more */
        time_ok = aud_first_sample(&ring, state == AUD_RUNNING ? offset : UINT32_MAX, now, &t);
        first_us = MAX((int32_t)(t - (uint32_t) start_us), 1);
        timed = 1;
        number = 0;
    }

    uint64_t start = 0;
    if (!aud_block(&ring, buf, state == AUD_STOPPED, &start, ring_map, now_us)) return 0;

    *size = AUD_BLOCK;
    uint64_t timestamp = first_us + start * 1000 / AUD_BYTES_PER_MS;
    memcpy(buf, "AUDF", 4);
    memcpy(buf + 8, &timestamp, 8);
    memcpy(buf + 16, &number, 4);
    number++;
    return card_buf ? memcpy(card_buf, buf, AUD_BLOCK) : buf;
}

void r8_audio_stop(void)
{
    if (state != AUD_RUNNING) return;

    int t0 = get_ms_clock();
    SND_MovieStop(3);
    wait_flag(&stopped, 1000);
    stop_ms = get_ms_clock() - t0;
    state = AUD_STOPPED;
}

void r8_audio_end(void)
{
    if (state == AUD_OFF) return;
    r8_audio_stop();
    state = AUD_OFF;
    SND_AudioEnd(4);
    free_buf();
}

int r8_audio_report(char *out, int size, uint64_t first_frame)
{
    if (!log_ready || !out || size <= 1) return 0;
    log_ready = 0;

    uint32_t rate = aud_rate_x100(&ring);
    int ms = ring.taken / AUD_BYTES_PER_MS;
    int first_off = ring.chunks ? (int)(ring.first_addr - ring.base) : 0;
    int len = snprintf(out, (size_t)size - 1,
        "AUDIO 48000 Hz 16-bit stereo, %d.%03d s in %d blocks; measured %d.%02d Hz\n"
        "first sample at %d us (%s), first video frame at %d us\n"
        "silence added %d bytes: late %d, queue full %d; bad chunks %d, jumps %d; not written %d bytes\n"
        "peak L %d R %d; byte order looks %s (step LE %d BE %d)\n"
        "chunks %d, ring %x + %x, first at +%x; start %d ms%s, stop %d ms%s\n"
        "Canon: state %d bits %x mode %d sync %d endian %d, now state %d bits %x\n",
        ms / 1000, ms % 1000, ring.blocks, rate / 100, rate % 100,
        (int) first_us, time_ok ? "DMA position" : "callback time, less exact", (int) first_frame,
        (int) ring.silence, ring.late, ring.queue_full, ring.bad, ring.jumps,
        (int)(ring.bytes - ring.taken),
        ring.peak[0], ring.peak[1],
        ring.rough_le < ring.rough_be / 2 ? "little-endian (ok)" :
        ring.rough_be < ring.rough_le / 2 ? "BIG-ENDIAN" : "unclear",
        (int)(ring.rough_le * AUD_FRAME / MAX(ring.taken, 1)),
        (int)(ring.rough_be * AUD_FRAME / MAX(ring.taken, 1)),
        ring.chunks, ring.base, ring.size, first_off,
        start_ms, no_start_cbr ? " (no start callback)" : "",
        stop_ms, stopped ? "" : " (no stop callback)",
        seen.state, seen.bits, seen.mode, seen.sync, seen.endian,
        canon_state(ACTRL_CTX, ACTRL_OFS_OBJ), IS_RAM(ACTRL_CTX) ? RD32(ACTRL_CTX + ACTRL_OFS_BITS) : 0);
    return (len > 0) ? MIN(len, size - 2) : 0;
}
