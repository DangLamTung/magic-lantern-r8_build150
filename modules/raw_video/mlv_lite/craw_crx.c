/** Canon CRX encoder stage, see craw_crx.h.
 *
 * The way to call the encoder follows the EOS R port by riz (rizmarino/magiclantern-eosr,
 * src/crxtest_r.c); the R8 addresses and the 22-word descriptor come from the R8 ROM.
 *
 * ROM entry points, EOS R8 1.5.0 (from disassembly of the main ROM):
 *
 *   ALGSMGR_StartEncode   0xE0A2D0EC  needs MEM(0x12938) != 0 and n <= 3; copies n * 0x58
 *                                     bytes of descriptor, posts event 2 to the algsmgr task.
 *                                     Bit 0 of the result = error.
 *   GetMainHeader         0xE0A2D656  handle+0x08 -> *addr, +0x0C -> *size
 *   GetRingList           0xE0A2D59C  handle+0x18 -> *n, +0x1C -> *addrs (u64), +0x20 -> *sizes (u32)
 *   FreeEncBuffer         0xE0A2D6A2  posts event 4; the algsmgr task calls cb(ctx,0,0) and then
 *                                     unlinks the result node
 *   algsmgrEncInit        0xE088280C  skips its init when mgr+0x1A8+4*id != 0
 *
 * Descriptor (22 words): 0 type, 1 width, 2 height, 5 bit depth OF THE SOURCE DATA,
 * 6/7 source IBus address, 8 source pitch in pixels, the rest 0. Type 0 is the
 * plain lossless profile (encoder id 0). Types 0 and 13 take any depth >= 8 (0xE088F556);
 * only the movie types 0x12 and 0x13 insist on 14 bits (0xE088F596). Type 16 (movie CRM)
 * also has 10 bitrate in Mbps and 11 frame rate * 100. The encoder computes its read
 * pitch as line * depth / 8, so word 5 must be the depth the sensor data is really
 * packed with.
 */

#include "craw_crx.h"
#include "core_lock.h"
#include "movie_crm.h"
#include "../../r8_common/r8_strbuf.h"

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>
#include <patch.h>

/* -DCONFIG_DIGIC_X is passed to the core build only, never to modules;
 * ibus.h needs it (no header after it is affected). */
#ifndef CONFIG_DIGIC_X
#define CONFIG_DIGIC_X
#endif
#include "ibus.h"

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define ALG_MGR_GLOBAL      0x00012938u
#define ALG_FN_START        0xE0A2D0ECu
#define ALG_FN_HDR          0xE0A2D656u
#define ALG_FN_RING         0xE0A2D59Cu
#define ALG_FN_FREE         0xE0A2D6A2u
#define ALG_INIT_FLAG_OFS   0x1A8u          /* + 4 * encoder id */

/* Canon keeps the CMP1 main header of each encoder id (u32 address, u32 size) and builds
 * a new one only while the size is 0 (0xE0881514). Only a change of the encoder mode
 * clears it (0xE088279E), not the init flag. So without this, a clip gets the header of
 * the last clip, with its size in pixels, and Canon's lossless photos would get ours. */
#define ALG_HEADER_SIZE_OFS 0x2C4u          /* + 8 * encoder id */

/* Word 0 of the descriptor and the encoder id that Canon derives from it (0xE088263A).
 * Both are below 0x10, so algsmgr stays in its still mode (0xE088279E) and uses the
 * same StartDEncode. The R6 records its .CRM movies with codec 13 as well. */
#define CODEC_LOSSLESS      0
#define ENCODER_LOSSLESS    0
#define CODEC_LOSSY         13
#define ENCODER_LOSSY       22
#define CODEC_MOVIE_CRM     16              /* runs in movie mode, see movie_crm.c */
#define ENCODER_MOVIE_CRM   27

/* Descriptor word 16, bits 15:8: compression strength s of the lossy encoder. algsmgr hands it over with
 * every frame (0xE08822C6, 0xE0890708), and the encoder makes its base QP from it (0xE089C392):
 * max(18, s * 4 / 3 - 24). Dark blocks get base + 4, bright ones base + 7. */
#define DESC_STRENGTH       16

#define CRX_DESC_WORDS      22
#define CRX_MAX_CHUNK       (64u * 1024u * 1024u)
#define CRX_MAX_RING        128             /* sanity limit, with unused entries */

/* The encoders share a 128 KB workspace (*0x2BEC4). Every init takes a piece of it and
 * never checks the end (0xE088F1E6); only a change of the encoder mode empties it
 * (0xE088D498). One clip takes 2880 bytes lossless and 12416 lossy, so without giving
 * it back the 10th lossy clip after power-on would write past the end. */
#define ENC_DRIVER          0x0002BEC4u
#define DRV_BASE            0x08u
#define DRV_BYTES           0x0Cu
#define DRV_MODE            0x10u
#define DRV_CURSOR          0x14u
#define ENC_WORKSPACE       0x20000u
#define ENC_MODE_STILL      0x1001u
#define ENC_WORK_RESERVE    0x9000u         /* our init and one of Canon's, two tiles each */

/* a movie frame that did not come back in time: last chance when the clip ends */
#define CRX_LATE_WAIT_MS    1000

/* FreeEncBuffer is confirmed within 3 ms on the camera */
#define CRX_FREE_TIMEOUT_MS 200

/* Results that may wait for their release while the next frames are encoded. Canon queues both,
 * and has 7 buffers for these encoders. */
#define CRX_FREE_OPEN_MAX   3

typedef uint32_t (*alg_start_t)(const void *desc, uint32_t n,
                                void (*cb)(void *, uint32_t *), void *ctx);
typedef uint32_t (*alg_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n,
                               uint64_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h,
                               void (*cb)(void *, uint32_t, uint32_t), void *ctx);

static struct semaphore *crx_sem;           /* encode finished */
static struct semaphore *crx_free_sem;      /* buffer freed */
static volatile uint32_t crx_handle;        /* finished job, not picked up yet */
static volatile int      crx_waiting;       /* an encode is waiting for its callback */
static volatile uint32_t crx_done_us;
static uint32_t crx_held;                   /* result that is being copied, for craw_crx_release() */
static uint64_t crx_job;                    /* source address of the job that was started, 0 = none */
static uint32_t crx_job_us;

/* A callback that arrives after its encode timed out still owns a buffer.
 * It is kept here and freed later, or algsmgr would leak it. */
#define CRX_ORPHAN_MAX 4
static volatile uint32_t crx_orphan[CRX_ORPHAN_MAX];

static int      crx_started;
static int      crx_issued;                 /* our first job was queued: the init flag is ours */
static volatile int crx_late;               /* a frame was given to algsmgr and never came back */
static uint32_t crx_free_asked;
static volatile uint32_t crx_free_done;     /* counted in the callback */
static uint32_t crx_flag_addr;
static uint32_t crx_flag_old;
static uint32_t crx_header_addr;            /* size of the main header that Canon keeps */
static uint32_t crx_header_old;
static uint32_t crx_work_old, crx_work_new; /* workspace cursor before and after our init */
static int      crx_w, crx_h, crx_bpp, crx_line_px, crx_codec, crx_strength;
static int      crx_mbps, crx_fps_x100;     /* movie CRM only */

static const char *crx_error = "none";
static char crx_error_text[48];             /* for reasons with numbers */

static struct core_lock crx_lock;           /* the callbacks run on the other core */

static struct
{
    int ok, us_max;                         /* times without the first, slow one */
    uint32_t us_sum;
    int ahead;                              /* jobs started while the last frame was copied */
    int free_timeouts, orphans, orphans_lost, refused;
    int free_us_max;
    uint32_t out_first, out_end;            /* where the large pieces of the results were, all on Ch1 */
    int out_other;                          /* ... or on another channel */
    int work_clip, work_left;               /* encoder workspace: taken by the clip, left after it */
} crx_stat;

const char *craw_crx_error(void)
{
    return crx_error;
}

/* The first slow encodes of a clip, for the log */
#define CRX_SLOW_MAX   24
#define CRX_SLOW_US    21000
static struct { int frame, us; } crx_slow[CRX_SLOW_MAX];
static int crx_slow_n;
static uint32_t crx_free_us[8];
static volatile int crx_small_done, crx_small_failed;   /* see craw_crx_small_results() */
static void crx_ring_turn(uint32_t handle);
static void crx_ring_released(void);

/* Jobs of a clip whose frames are started as soon as the encoder is free, see craw_crx_queue() */
static struct { uint64_t src; uint32_t start_us, done_us, handle; } crx_queue[CRAW_CRX_QUEUE];
static volatile uint32_t crx_queue_in, crx_queue_done, crx_queue_out;
static void (*crx_queue_next)(int job, int start);  /* 0 = no queue */

/* ---- callbacks, run in the algsmgr task: no waiting, no allocation ------- */

static void crx_queue_finish(uint32_t handle)
{
    int job = crx_queue_done % CRAW_CRX_QUEUE;
    crx_queue[job].handle = handle;
    crx_queue[job].done_us = get_us_clock();
    core_barrier();
    crx_queue_done++;
    give_semaphore(crx_sem);
}

static void crx_encode_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    uint32_t h = handles ? handles[0] : 0;

    crx_ring_turn(h);
    if (crx_queue_next)
    {
        int job = crx_queue_done % CRAW_CRX_QUEUE;
        crx_queue_next(job, 0);
        crx_queue_finish(h);
        crx_queue_next(job, 1);
        return;
    }

    uint32_t fl = core_lock(&crx_lock);

    if (crx_waiting)
    {
        crx_handle = h;
        crx_done_us = get_us_clock();
        crx_waiting = 0;
        core_unlock(&crx_lock, fl);
        give_semaphore(crx_sem);
        return;
    }

    crx_late = 0;
    for (int i = 0; h && i < CRX_ORPHAN_MAX; i++)
    {
        if (!crx_orphan[i])
        {
            crx_orphan[i] = h;
            core_unlock(&crx_lock, fl);
            return;
        }
    }
    core_unlock(&crx_lock, fl);
    if (h) crx_stat.orphans_lost++;
}

static void crx_free_cb(void *ctx, uint32_t a, uint32_t b)
{
    (void)ctx; (void)a; (void)b;
    int us = (uint32_t) get_us_clock() - crx_free_us[crx_free_done % COUNT(crx_free_us)];
    crx_stat.free_us_max = MAX(crx_stat.free_us_max, us);
    crx_free_done++;
    crx_ring_released();
    give_semaphore(crx_free_sem);
}

/* ---- release ------------------------------------------------------------- */

static void crx_free(uint32_t handle)
{
    crx_free_us[crx_free_asked % COUNT(crx_free_us)] = get_us_clock();
    crx_free_asked++;
    ((alg_free_t)(ALG_FN_FREE | 1u))(handle, crx_free_cb, 0);
}

/* Waits until at most this many releases are open. */
static int crx_wait_free(uint32_t open)
{
    while (crx_free_asked - crx_free_done > open)
    {
        uint32_t done = crx_free_done;
        if (take_semaphore(crx_free_sem, CRX_FREE_TIMEOUT_MS) != 0 && crx_free_done == done)
        {
            crx_stat.free_timeouts++;
            return 0;
        }
    }
    return 1;
}

static void crx_free_orphans(void)
{
    for (int i = 0; i < CRX_ORPHAN_MAX; i++)
    {
        uint32_t fl = core_lock(&crx_lock);
        uint32_t h = crx_orphan[i];
        if (h) crx_orphan[i] = 0;
        core_unlock(&crx_lock, fl);
        if (!h) continue;
        crx_stat.orphans++;
        crx_free(h);
    }
}

void craw_crx_release(void)
{
    uint32_t h = crx_held;
    crx_held = 0;
    if (h) crx_free(h);
}

/* The end of the job that was started: its result is in crx_held, 0 if it did not come. */
static void crx_job_wait(int timeout_ms)
{
    crx_job = 0;
    take_semaphore(crx_sem, timeout_ms);
    uint32_t fl = core_lock(&crx_lock);
    crx_late = crx_waiting;
    crx_waiting = 0;
    crx_held = crx_handle;
    crx_handle = 0;
    core_unlock(&crx_lock, fl);
}

/* A job that was started ahead, and whose frame is not wanted any more */
static void crx_job_drop(void)
{
    if (!crx_job) return;
    craw_crx_release();
    crx_job_wait(CRX_LATE_WAIT_MS);
    craw_crx_release();
}

/* ---- encoder workspace --------------------------------------------------- */

/* The end of the used part, or 0 if the workspace does not look as expected. */
static uint32_t crx_work_cursor(uint32_t *end)
{
    uint32_t drv = RD32(ENC_DRIVER);
    if (!drv || (drv & 3)) return 0;
    uint32_t base = RD32(drv + DRV_BASE), cursor = RD32(drv + DRV_CURSOR);
    if (RD32(drv + DRV_BYTES) != ENC_WORKSPACE || RD32(drv + DRV_MODE) != ENC_MODE_STILL ||
        cursor < base || cursor > base + ENC_WORKSPACE) return 0;
    if (end) *end = base + ENC_WORKSPACE;
    return cursor;
}

/* Gives our piece back, if nothing was set up after it. The encoder must be idle. */
static void crx_work_restore(void)
{
    if (crx_work_old && crx_work_new > crx_work_old && crx_work_cursor(0) == crx_work_new)
        RD32(RD32(ENC_DRIVER) + DRV_CURSOR) = crx_work_old;
    crx_work_old = crx_work_new = 0;
}

/* ---- start / stop -------------------------------------------------------- */

static void crx_drain(struct semaphore *sem)
{
    for (int i = 0; i < 16 && take_semaphore_now(sem) == 0; i++) { }
}

static int crx_start(int w, int h, int bpp, int line_px, int codec, int encoder)
{
    if (crx_started) craw_crx_stop();
    memset(&crx_stat, 0, sizeof(crx_stat));

    if (w <= 0 || h <= 0 || line_px < w || (w & 1) || (h & 1) ||
        bpp < 10 || bpp > 14 || (codec != CODEC_LOSSLESS && bpp > 12))
    {
        crx_error = "bad geometry";
        return -1;
    }

    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    if (!mgr)
    {
        crx_error = "algsmgr not running";
        return -1;
    }

    /* the flag must look like a boolean, else we have the wrong address */
    uint32_t flag_addr = mgr + ALG_INIT_FLAG_OFS + 4 * encoder;
    uint32_t flag = RD32(flag_addr);
    uint32_t header_addr = mgr + ALG_HEADER_SIZE_OFS + 8 * encoder;
    uint32_t header_size = RD32(header_addr);
    if (flag > 1 || header_size > CRAW_CRX_MAX_CMP1)
    {
        crx_error = "unexpected init flag";
        return -1;
    }

    uint32_t work_end = 0;
    crx_work_new = 0;
    crx_work_old = crx_work_cursor(&work_end);
    if (codec != CODEC_MOVIE_CRM && crx_work_old && work_end - crx_work_old < ENC_WORK_RESERVE)
    {
        crx_error = "encoder memory used up, restart the camera";
        return -1;
    }

    if (!crx_sem)      crx_sem      = create_named_semaphore("crx_enc",  SEM_CREATE_LOCKED);
    if (!crx_free_sem) crx_free_sem = create_named_semaphore("crx_free", SEM_CREATE_LOCKED);
    if (!crx_sem || !crx_free_sem)
    {
        crx_error = "no semaphore";
        return -1;
    }
    crx_drain(crx_sem);
    crx_drain(crx_free_sem);

    if (codec == CODEC_MOVIE_CRM)
    {
        const char *why = movie_crm_on();
        if (why)
        {
            crx_error = why;
            return -1;
        }
    }

    crx_w = w;
    crx_h = h;
    crx_bpp = bpp;
    crx_line_px = line_px;
    crx_codec = codec;
    crx_handle = crx_held = 0;
    crx_job = 0;
    crx_queue_next = 0;
    crx_queue_in = crx_queue_done = crx_queue_out = 0;
    crx_free_asked = crx_free_done = 0;
    crx_slow_n = 0;
    crx_issued = 0;
    crx_late = 0;
    crx_small_done = crx_small_failed = 0;
    crx_error = "none";

    crx_flag_addr = flag_addr;
    crx_flag_old  = flag;
    crx_header_addr = header_addr;
    crx_header_old  = header_size;
    RD32(flag_addr) = 0;
    RD32(header_addr) = 0;
    crx_started = 1;
    return 0;
}

int craw_crx_start(int w, int h, int bpp, int line_px, int lossy, int quality)
{
    /* base QP 18, 24, 30, 36 */
    static const uint8_t strengths[CRAW_CRX_QUALITY_MAX + 1] = { 0, 36, 41, 45 };

    crx_strength = lossy && quality > 0 && quality <= CRAW_CRX_QUALITY_MAX ? strengths[quality] : 0;
    return crx_start(w, h, bpp, line_px, lossy ? CODEC_LOSSY : CODEC_LOSSLESS, lossy ? ENCODER_LOSSY : ENCODER_LOSSLESS);
}

int craw_crx_start_movie(int w, int h, int bpp, int line_px, int mbps, int fps_x100)
{
    crx_strength = 0;       /* the bitrate decides */
    crx_mbps = mbps;
    crx_fps_x100 = fps_x100;
    return crx_start(w, h, bpp, line_px, CODEC_MOVIE_CRM, ENCODER_MOVIE_CRM);
}

extern WEAK_FUNC(ret_0) int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

/* While the encoder has one result buffer only, Canon keeps room for 1.9 times an uncompressed frame in it
 * ("movs r2, #190" at the first two places here). At 6016x4000 three frames then fill it, and every third encode starts
 * with a new buffer set-up, 4 ms at 50p. Each job asks for 100 % as well (third place).
 * The part of this for one piece is also the most that piece may have: a larger one stops the encoder until the camera is
 * restarted (25 % was too little for a bright picture at ISO 25600, M01-1637). The finest pieces of the heaviest picture at
 * Medium so far, 7.2 MB per frame, had 460 KB each. 40 % gives them 688 KB, 60 % gives 1032 KB for the better qualities. */
static uint32_t reserve_percent;
static struct patch reserve_patch[] = {
    { .addr = (uint8_t *) 0xE0882C00u, .old_value = 0xAB0322BEu, .new_value = 0xAB032200u, .size = 4,
      .is_instruction = 1, .keep_rom_memtype = 1, .description = "mlv_lite: encoder room, first part" },
    { .addr = (uint8_t *) 0xE0883680u, .old_value = 0x990A22BEu, .new_value = 0x990A2200u, .size = 4,
      .is_instruction = 1, .keep_rom_memtype = 1, .description = "mlv_lite: encoder room, next part" },
    { .addr = (uint8_t *) 0xE0A2D3F8u, .old_value = 0xE7D52064u, .new_value = 0xE7D52000u, .size = 4,
      .is_instruction = 1, .keep_rom_memtype = 1, .description = "mlv_lite: encoder room, new job" },
};
static int reserve_patched;

/* percent of an uncompressed frame, 0 = Canon's own */
int craw_crx_small_reserve(int percent)
{
    if (!percent == !reserve_patched) return 0;
    if (!percent)
    {
        for (int i = 0; i < COUNT(reserve_patch); i++) unpatch_memory((uint32_t) reserve_patch[i].addr);
        reserve_patched = 0;
        return 0;
    }
    for (int i = 0; i < COUNT(reserve_patch); i++)
    {
        if (*(volatile uint32_t *) reserve_patch[i].addr != reserve_patch[i].old_value) return -1;
        reserve_patch[i].new_value = (reserve_patch[i].new_value & ~0xFFu) | (uint32_t) percent;
    }
    if (mmu_reserve_pages_for_patches(reserve_patch, COUNT(reserve_patch)) ||
        apply_patches(reserve_patch, COUNT(reserve_patch))) return -1;
    reserve_percent = percent;
    reserve_patched = 1;
    return 0;
}

/* Canon's lists of who comes first on each DRAM channel, 206 bus masters each for Ch1, Ch2 and Ch3. Two sets, and Canon
 * loads one of them again each time its mode changes (0xE05B72D0). In the set of movie mode three live view streams
 * (0xA2, 0xE0, 0xC4) come before the sensor's RAW data (0x62) on Ch2, which then overflows (SensorDriverCommon.c:862)
 * when a frame goes there. So the sensor is moved before them, as on Ch1. The other set has it in the right place already.
 *
 * Canon takes the address of the set from one word of code, which gets the address of a copy in RAM, once. The list in the
 * ROM page must not be changed for each clip: only core 0 writes there, core 1 may still see some of the old lines, and a
 * master that is in the list twice stops the camera (MemifPriority.c:63). */
#define PRIO_USERS      0xCEu
#define PRIO_LISTS      0xE0DE5B8Cu     /* Ch1, Ch2, Ch3 */
#define PRIO_WORD       0xE05B7458u     /* holds PRIO_LISTS, the only place in the ROM */
#define PRIO_FIRST      16              /* entries 16 to 51 of Ch2 may change */
#define PRIO_COUNT      36
#define PRIO_SENSOR     0x62u
#define PRIO_LIVEVIEW   0xA2u           /* the first of the three */
#define PRIO_SET        0x4A18u         /* set in use, 1 and 2 are the one above */
#define PRIO_SEM        0x4A20u
#define PRIO_LOAD       0xE0923522u     /* (channel, list) */
#define PRIO_TAKE       0xE086C40Cu
#define PRIO_GIVE       0xE086C496u

static uint16_t prio_lists[3 * PRIO_USERS] __attribute__((aligned(32)));
static uint16_t prio_first[PRIO_COUNT];
static struct patch prio_patch = {
    .addr = (uint8_t *) PRIO_WORD, .old_value = PRIO_LISTS, .size = 4,
    .description = "mlv_lite: DRAM priority lists in RAM",
};
static int prio_ready, prio_on;

/* the copy, and the changed part of Ch2 with the sensor before live view */
static int prio_prepare(void)
{
    if (prio_ready) return 1;
    if (*(volatile uint32_t *) PRIO_WORD != PRIO_LISTS) return 0;
    memcpy(prio_lists, (const void *) PRIO_LISTS, sizeof(prio_lists));
    const uint16_t * canon = prio_lists + PRIO_USERS + PRIO_FIRST;
    int o = 0, sensor = 0;
    for (int i = 0; i < PRIO_COUNT; i++)
    {
        if (canon[i] == PRIO_SENSOR) { sensor++; continue; }
        if (canon[i] == PRIO_LIVEVIEW && o < PRIO_COUNT) prio_first[o++] = PRIO_SENSOR;
        if (o < PRIO_COUNT) prio_first[o++] = canon[i];
    }
    if (o != PRIO_COUNT || sensor != 1 || canon[PRIO_COUNT - 1] != PRIO_SENSOR) return 0;
    prio_patch.new_value = (uint32_t) prio_lists;
    if (mmu_reserve_pages_for_patches(&prio_patch, 1) || apply_patches(&prio_patch, 1)) return 0;
    prio_ready = 1;
    return 1;
}

/* returns 1 if the sensor is first now */
int craw_crx_sensor_first(int on)
{
    if (on == prio_on) return on;
    if (!prio_prepare()) return 0;

    /* Canon loads the lists under the same semaphore */
    uint32_t sem = RD32(PRIO_SEM);
    ((void (*)(uint32_t, uint32_t)) (PRIO_TAKE | 1u))(sem, 0);
    uint16_t * ch2 = prio_lists + PRIO_USERS;
    memcpy(ch2 + PRIO_FIRST, on ? prio_first : (const uint16_t *) PRIO_LISTS + PRIO_USERS + PRIO_FIRST, sizeof(prio_first));
    uint32_t set = RD32(PRIO_SET);
    if (set == 1 || set == 2) ((void (*)(uint32_t, const uint16_t *)) (PRIO_LOAD | 1u))(2, ch2);
    ((void (*)(uint32_t)) (PRIO_GIVE | 1u))(sem);
    prio_on = on;
    return on;
}

/* ---- the results in half of the memory ----------------------------------
 *
 * Canon gets 2 * 42.6 MB on DRAM Ch1 for the results when the first job arrives, and gives them back when the
 * last result is released. That buffer is a node in a list of algsmgr with 41 parts (0xE0880656), one for each
 * piece of a frame: address, write position and size. Right after the node is added (0xE05E272A) and before the
 * job gets its parts, algsmgr calls back with the room that is left (0xE088090A). There the parts are laid out
 * again, in the first half only: each gets what the encoder wants to see free (0xE08809EC) and a share of the
 * rest like its share of a frame. Canon gives all parts of a kind the same size, so the smallest ones are full
 * after nine frames while 80 % of the memory was never used. */
#define MGR_RESULT_LIST     0x118u          /* next at + 4 */
#define MGR_ROOM_CB         0xE0u
#define NODE_STATE          0x08u           /* 1 = empty */
#define NODE_BASE           0x10u           /* u64 */
#define NODE_BASE2          0x18u
#define NODE_PIECE          0x20u           /* bytes of each half */
#define NODE_TOTAL          0x24u
#define NODE_FREE           0x28u
#define NODE_PARTS          0x34u           /* without the last one */
#define NODE_TABLE          0x38u
#define NODE_TABLE2         0x40u           /* what was released, same layout */
#define PART_WORDS          6u              /* u64 address, u64 position, u32 size, u32 */
#define NODE_PARTS_LOSSY    40u

static uint32_t crx_small_mgr;
static void (*crx_room_cb)(uint32_t, uint32_t, uint32_t, uint32_t);
static uint32_t crx_small_base, crx_small_end, crx_small_piece;
static uint64_t crx_small_spare;

/* Room that the encoder wants to see free in each part, and the size of the parts. */
static uint32_t crx_part_want[NODE_PARTS_LOSSY + 1], crx_part_size[NODE_PARTS_LOSSY + 1];

static uint32_t crx_part_sizes(uint32_t piece)
{
    /* Pieces of a bright frame of 6.8 MB at ISO 25600, in 16 KB, the largest of the four planes each. Canon takes the
     * end of part 19, 39 and 40 from the size of part 18, 38 and 0 (0xE0880B28): these must be the same. */
    static const uint8_t weight[NODE_PARTS_LOSSY + 1] = {
        6, 5, 5, 6, 9, 9, 8, 27, 27, 27,    6, 5, 5, 6, 9, 9, 8, 27, 27, 27,
        6, 5, 5, 6, 9, 9, 8, 27, 27, 27,    6, 5, 5, 6, 9, 9, 8, 27, 27, 27,    6 };
    uint32_t quarter = (uint32_t) crx_w * crx_h * crx_bpp / 32 / 100 * reserve_percent;
    uint32_t weights = 0, wanted = 0, total = 0;
    for (uint32_t i = 0; i <= NODE_PARTS_LOSSY; i++)
    {
        uint32_t level = i % 10;
        uint32_t want = i == NODE_PARTS_LOSSY || level < 4 ? quarter / 55 * 10 / 4 :
                        level < 7 ? quarter / 55 * 13 / 3 : quarter / 55 * 32 / 3;
        crx_part_want[i] = (want + 0x1FFF) & ~0xFFFu;
        wanted += crx_part_want[i];
        weights += weight[i];
    }
    /* room for two frames of the largest size, if that fits */
    uint32_t times = piece < 2 * wanted + weights * 4096 ? 1 : 2;
    if (piece < times * wanted + weights * 4096) return 0;
    uint32_t share = (piece - times * wanted) / 4096 / weights;
    for (uint32_t i = 0; i <= NODE_PARTS_LOSSY; i++)
    {
        crx_part_size[i] = times * crx_part_want[i] + share * weight[i] * 4096;
        total += crx_part_size[i];
    }
    return total;
}

static void crx_small_layout(uint32_t node)
{
    uint32_t table = RD32(node + NODE_TABLE), table2 = RD32(node + NODE_TABLE2);
    uint32_t base = RD32(node + NODE_BASE), channel = RD32(node + NODE_BASE + 4), piece = RD32(node + NODE_PIECE);

    if (RD32(node + NODE_STATE) != 1 || !table || !table2) return;
    if (crx_small_base == base && RD32(table + NODE_PARTS_LOSSY * PART_WORDS * 4) < crx_small_end) return;

    if (RD32(node + NODE_PARTS) != NODE_PARTS_LOSSY || RD32(table) != base || (base & 0xFFF) || !crx_part_sizes(piece))
    {
        crx_small_failed++;
        return;
    }

    uint32_t at = base;
    for (uint32_t i = 0; i <= NODE_PARTS_LOSSY; i++)
    {
        uint32_t part = table + i * PART_WORDS * 4, part2 = table2 + i * PART_WORDS * 4;
        RD32(part) = RD32(part + 8) = RD32(part2) = at;
        RD32(part + 4) = RD32(part + 12) = RD32(part2 + 4) = channel;
        RD32(part + 16) = crx_part_size[i];
        at += crx_part_size[i];
    }
    RD32(node + NODE_TOTAL) = RD32(node + NODE_FREE) = at - base;
    crx_small_base = base;
    crx_small_end = at;
    crx_small_piece = piece;
    crx_small_spare = ((uint64_t) RD32(node + NODE_BASE2 + 4) << 32) | RD32(node + NODE_BASE2);
    crx_small_done++;
}

/* Canon fills each part once, then waits until every result is released and starts again at the beginning. With
 * frames of 2.3 MB that stopped the encoder every 9 frames for up to 18 ms. So each part is used as a ring here:
 * when its end is near, the next frame goes to the beginning, as soon as that is free. This runs in the algsmgr
 * task, between two jobs and in order with the releases, and keeps Canon's rule for each part:
 * room left + released + in use = size of the part. */
#define CRX_RING_FRAMES     8u
#define CRX_RING_GAP        0x1000u
static struct { uint32_t start[NODE_PARTS_LOSSY + 1], used[NODE_PARTS_LOSSY + 1]; } crx_ring[CRX_RING_FRAMES];
static uint32_t crx_ring_in, crx_ring_out;      /* results that came back, and that were released */
static int crx_ring_off;                        /* why it was switched off, 0 = on */
static int crx_ring_short_part;
static int crx_ring_wraps, crx_ring_short, crx_ring_most, crx_ring_fill;

static uint32_t crx_ring_node(void)
{
    uint32_t node = RD32(crx_small_mgr + MGR_RESULT_LIST + 4);
    return RD32(node + NODE_BASE) == crx_small_base && RD32(node + NODE_STATE) == 2 ? node : 0;
}

/* Finds the room for the next frame. Not while a job has its parts: then the sum is not right, and nothing is done. */
static int crx_ring_room(uint32_t node)
{
    uint32_t table = RD32(node + NODE_TABLE), table2 = RD32(node + NODE_TABLE2);
    for (uint32_t i = 0; i <= NODE_PARTS_LOSSY; i++)
    {
        uint32_t part = table + i * PART_WORDS * 4, part2 = table2 + i * PART_WORDS * 4;
        uint32_t base = RD32(part), end = base + crx_part_size[i], at = RD32(part + 8), room = RD32(part + 16);
        uint32_t used = 0, want = crx_part_want[i];

        for (uint32_t k = crx_ring_out; k != crx_ring_in; k++) used += crx_ring[k % CRX_RING_FRAMES].used[i];
        if (room + RD32(part2 + 16) + used != crx_part_size[i]) return 0;

        uint32_t oldest = crx_ring[crx_ring_out % CRX_RING_FRAMES].start[i];
        if (oldest > at) room = oldest - at > CRX_RING_GAP ? oldest - at - CRX_RING_GAP : 0;
        else if (end - at >= want || oldest - base < want + CRX_RING_GAP) room = end - at;
        else
        {
            room = oldest - base - CRX_RING_GAP;
            at = base;
            crx_ring_wraps++;
        }
        if (room < want)
        {
            crx_ring_short++;
            crx_ring_short_part = i;
        }
        RD32(part + 8) = at;
        RD32(part + 16) = room;
        RD32(part2 + 16) = crx_part_size[i] - room - used;
    }
    return 1;
}

static void crx_ring_turn(uint32_t handle)
{
    uint32_t n = 0, *sizes = 0;
    uint64_t *addrs = 0;

    if (!crx_small_mgr || !crx_small_done || crx_ring_off) return;
    uint32_t node = handle && !crx_small_failed ? crx_ring_node() : 0;
    if (!node) { crx_ring_off = 1; return; }
    if (((alg_ring_t)(ALG_FN_RING | 1u))(handle, &n, &addrs, &sizes) != 0 || n != 2 * NODE_PARTS_LOSSY + 3) { crx_ring_off = 2; return; }

    uint32_t frame = crx_ring_in % CRX_RING_FRAMES, in_use = ++crx_ring_in - crx_ring_out;
    if (!in_use || in_use > CRX_RING_FRAMES) { crx_ring_off = 3; return; }
    crx_ring_most = MAX(crx_ring_most, (int) in_use);

    uint32_t table = RD32(node + NODE_TABLE);
    for (uint32_t i = 0; i <= NODE_PARTS_LOSSY; i++)
    {
        uint32_t piece = i == NODE_PARTS_LOSSY ? 1 : 3 + 2 * i, start = (uint32_t) addrs[piece];
        uint32_t base = RD32(table + i * PART_WORDS * 4), at = RD32(table + i * PART_WORDS * 4 + 8);
        uint32_t used = (sizes[piece] + 15) & ~15u;
        if (sizes[piece + 1] || (used && (start < base || start + used != at))) { crx_ring_off = 4; return; }
        crx_ring[frame].used[i] = used;
        crx_ring[frame].start[i] = at - used;
        crx_ring_fill = MAX(crx_ring_fill, (int) (used / (crx_part_want[i] / 100)));
    }
    if (!crx_ring_room(node)) crx_ring_off = 5;
}

/* after a release: a job may be waiting for room */
static void crx_ring_released(void)
{
    crx_ring_out++;
    if (!crx_small_mgr || !crx_small_done || crx_ring_off || crx_ring_in == crx_ring_out) return;
    uint32_t node = crx_ring_node();
    if (node) crx_ring_room(node);
}

static void crx_room_changed(uint32_t ctx, uint32_t a, uint32_t room, uint32_t b)
{
    uint32_t end = crx_small_mgr + MGR_RESULT_LIST;
    for (uint32_t node = RD32(end + 4), n = 0; crx_small_mgr && node && node != end && n < 16; node = RD32(node + 4), n++)
    {
        crx_small_layout(node);
    }
    crx_room_cb(ctx, a, room, b);
}

void craw_crx_small_results(int on)
{
    if (!on)
    {
        if (crx_small_mgr && RD32(crx_small_mgr + MGR_ROOM_CB) == (uint32_t) crx_room_changed)
        {
            RD32(crx_small_mgr + MGR_ROOM_CB) = (uint32_t) crx_room_cb;
        }
        crx_small_mgr = 0;
        return;
    }
    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    uint32_t old = mgr ? RD32(mgr + MGR_ROOM_CB) : 0;
    crx_small_base = crx_small_end = 0;
    crx_ring_in = crx_ring_out = 0;
    crx_ring_off = crx_ring_wraps = crx_ring_short = crx_ring_most = crx_ring_fill = 0;
    if (crx_small_mgr || !reserve_patched || crx_codec != CODEC_LOSSY || (old >> 28) != 0xE ||
        RD32(mgr + MGR_RESULT_LIST + 4) != mgr + MGR_RESULT_LIST) return;
    crx_room_cb = (void *) old;
    crx_small_mgr = mgr;
    core_barrier();
    RD32(mgr + MGR_ROOM_CB) = (uint32_t) crx_room_changed;
}

uint64_t craw_crx_spare(uint32_t *size)
{
    *size = crx_small_piece;
    return crx_small_mgr && crx_small_done && !crx_small_failed ? crx_small_spare : 0;
}

void craw_crx_stop(void)
{
    if (!crx_started) return;
    crx_started = 0;

    int movie = crx_codec == CODEC_MOVIE_CRM, idle = 1;
    crx_job_drop();
    craw_crx_release();
    if (crx_issued)
    {
        for (int i = 0; movie && crx_late && i < CRX_LATE_WAIT_MS / 10; i++) msleep(10);
        /* let a late job finish, then release any handle/orphan it left behind */
        msleep(100);
        craw_crx_release();
        crx_free_orphans();
        idle = crx_wait_free(0) && !(movie && crx_late);
    }

    craw_crx_small_results(0);
    if (movie)
    {
        movie_crm_off(idle);        /* the change of mode also makes Canon set up its encoders again */
    }
    else if (crx_issued)
    {
        /* the encoder is configured for our frames: make Canon set it up again */
        RD32(crx_flag_addr) = 0;
        RD32(crx_header_addr) = 0;
        if (idle) crx_work_restore();
    }
    else
    {
        RD32(crx_flag_addr) = crx_flag_old;
        RD32(crx_header_addr) = crx_header_old;
    }
}

/* ---- encode -------------------------------------------------------------- */

/* The main header and ring entry 0 are 32-bit CPU addresses (high word 0),
 * the other entries are complete IBus addresses. Returns 0 if not RAM. */
static uint64_t crx_to_ibus(uint64_t v)
{
    uint64_t ibus = (v >> 32) ? v : cpu_to_ibus((const void *)(uintptr_t)(uint32_t)v);
    uint32_t ch = IBUS_DRAM_CH(ibus);
    return (ch >= 1 && ch <= 3 && IBUS_LO(ibus)) ? ibus : 0;
}

const void *craw_crx_cpu(uint64_t ibus)
{
    uint32_t cpu = ibus_to_cpu(ibus);
    return cpu ? UNCACHEABLE(cpu) : 0;
}

static int crx_read_result(struct craw_crx_frame *out)
{
    uint32_t hdr = 0, hs = 0, n = 0;
    uint64_t *addrs = 0;
    uint32_t *sizes = 0;

    memset(out, 0, sizeof(*out));

    if (((alg_hdr_t)(ALG_FN_HDR | 1u))(crx_held, &hdr, &hs) != 0 ||
        ((alg_ring_t)(ALG_FN_RING | 1u))(crx_held, &n, &addrs, &sizes) != 0)
    {
        crx_error = "no result list";
        return 0;
    }

    if (!hs || hs > CRAW_CRX_MAX_CMP1 || !n || n > CRX_MAX_RING || !addrs || !sizes)
    {
        snprintf(crx_error_text, sizeof(crx_error_text), "bad result, header %d, list %d", hs, n);
        crx_error = crx_error_text;
        return 0;
    }

    out->hs = hs;
    out->hdr_ibus = crx_to_ibus(hdr);
    int ok = out->hdr_ibus != 0;

    for (uint32_t i = 0; i < n; i++)
    {
        if (!sizes[i]) continue;            /* unused ring entry */
        if (out->n == CRAW_CRX_MAX_CHUNKS || sizes[i] > CRX_MAX_CHUNK)
        {
            snprintf(crx_error_text, sizeof(crx_error_text), "piece %d of %d has %d bytes", i, n, sizes[i]);
            crx_error = crx_error_text;
            return 0;
        }
        out->chunk_ibus[out->n] = crx_to_ibus(addrs[i]);
        out->chunk_size[out->n] = sizes[i];
        ok = ok && out->chunk_ibus[out->n];
        if (ok && i)                        /* entry 0 is a small header in normal memory */
        {
            uint32_t at = IBUS_LO(out->chunk_ibus[out->n]);
            if (IBUS_DRAM_CH(out->chunk_ibus[out->n]) != 1) crx_stat.out_other++;
            if (crx_small_mgr && crx_small_done && at + sizes[i] > crx_small_end) crx_small_failed++;
            if (!crx_stat.out_first || at < crx_stat.out_first) crx_stat.out_first = at;
            crx_stat.out_end = MAX(crx_stat.out_end, at + sizes[i]);
        }
        out->n++;
    }

    if (!ok || !out->n)
    {
        crx_error = "bad result address";
        return 0;
    }

    return 1;
}

static int crx_start_encode(uint64_t src_ibus)
{
    uint32_t desc[CRX_DESC_WORDS];
    memset(desc, 0, sizeof(desc));
    desc[0] = crx_codec;
    desc[1] = crx_w;
    desc[2] = crx_h;
    desc[5] = crx_bpp;
    desc[6] = IBUS_LO(src_ibus);
    desc[7] = IBUS_DRAM_CH(src_ibus);
    desc[8] = crx_line_px;
    desc[DESC_STRENGTH] = crx_strength << 8;
    if (crx_codec == CODEC_MOVIE_CRM)
    {
        desc[10] = crx_mbps;
        desc[11] = crx_fps_x100;
    }
    return !(((alg_start_t)(ALG_FN_START | 1u))(desc, 1, crx_encode_cb, 0) & 1);
}

/* Gives one frame to algsmgr, does not wait for the result. */
static int crx_job_start(uint64_t src_ibus)
{
    if (!crx_started)
    {
        crx_error = "not started";
        return CRAW_CRX_DEAD;
    }
    if (crx_late)
    {
        crx_error = "encoder timeout";
        return CRAW_CRX_DEAD;
    }

    crx_free_orphans();
    if (!crx_wait_free(crx_codec == CODEC_MOVIE_CRM ? 0 : CRX_FREE_OPEN_MAX))
    {
        crx_error = "buffer not freed";
        return CRAW_CRX_DEAD;
    }

    /* we cleared the flag; if it is set before our first job, Canon has
     * started encoding something itself */
    if (!crx_issued && RD32(crx_flag_addr) != 0)
    {
        crx_error = "encoder used by Canon";
        return CRAW_CRX_DEAD;
    }

    crx_drain(crx_sem);
    crx_handle = 0;
    crx_waiting = 1;
    crx_job_us = get_us_clock();
    if (!crx_start_encode(src_ibus))
    {
        crx_waiting = 0;
        crx_error = "StartEncode refused";
        return CRAW_CRX_BAD_FRAME;
    }

    crx_issued = 1;
    crx_job = src_ibus;
    return CRAW_CRX_OK;
}

void craw_crx_ahead(uint64_t src_ibus)
{
    /* the movie encoder has a single output buffer */
    if (crx_job || crx_codec == CODEC_MOVIE_CRM) return;
    if (crx_job_start(src_ibus) == CRAW_CRX_OK) crx_stat.ahead++;
}

int craw_crx_queue(void (*next)(int job, int start))
{
    if (!crx_started || !crx_issued || crx_codec == CODEC_MOVIE_CRM || crx_job || crx_held) return 0;
    crx_drain(crx_sem);
    crx_queue_in = crx_queue_done = crx_queue_out = 0;
    core_barrier();
    crx_queue_next = next;
    return 1;
}

int craw_crx_queue_free(void)
{
    return crx_queue_in - crx_queue_out < CRAW_CRX_QUEUE;
}

int craw_crx_queue_empty(void)
{
    return crx_queue_in == crx_queue_out;
}

void craw_crx_queue_start(int ahead)
{
    int job = crx_queue_in % CRAW_CRX_QUEUE;
    crx_queue[job].start_us = get_us_clock();
    crx_queue[job].handle = 0;
    crx_queue_in++;
    if (crx_start_encode(crx_queue[job].src))
    {
        crx_stat.ahead += ahead;
        return;
    }
    crx_stat.refused++;
    crx_queue_finish(0);
}

int craw_crx_queue_job(uint64_t src_ibus)
{
    int job = crx_queue_in % CRAW_CRX_QUEUE;
    crx_queue[job].src = src_ibus;
    return job;
}

/* The oldest job. Its result goes to crx_held, 0 if there is none. Returns the time it took. */
static int crx_queue_wait(uint64_t src_ibus, int timeout_ms)
{
    crx_held = 0;
    int start_ms = get_ms_clock();
    while (crx_queue_done == crx_queue_out)
    {
        int left_ms = timeout_ms - (get_ms_clock() - start_ms);
        if (left_ms <= 0) return 0;
        take_semaphore(crx_sem, left_ms);
    }
    core_barrier();
    int job = crx_queue_out % CRAW_CRX_QUEUE;
    int us = crx_queue[job].done_us - crx_queue[job].start_us;
    crx_held = crx_queue[job].handle;
    if (src_ibus && crx_queue[job].src != src_ibus) craw_crx_release();
    crx_queue_out++;
    return us;
}

void craw_crx_queue_drop(int timeout_ms)
{
    crx_queue_wait(0, timeout_ms);
    craw_crx_release();
}

int craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms)
{
    int queue_us = 0;
    if (crx_queue_next)
    {
        uint32_t taken = crx_queue_out;
        queue_us = crx_queue_wait(src_ibus, timeout_ms);
        if (!crx_held && crx_queue_out != taken)
        {
            crx_error = "no result";
            return CRAW_CRX_BAD_FRAME;
        }
    }
    else
    {
        if (crx_job != src_ibus) crx_job_drop();
        if (!crx_job)
        {
            int rc = crx_job_start(src_ibus);
            if (rc != CRAW_CRX_OK) return rc;
        }
        crx_job_wait(timeout_ms);
    }
    if (!crx_held)
    {
        /* Do not reset algsmgr's ring here: it also holds Canon's own buffers,
         * and doing so froze the camera. The job may still run: keep its workspace. */
        crx_work_new = crx_work_old = 0;
        crx_error = "encoder timeout";
        return CRAW_CRX_DEAD;
    }

    int us = crx_queue_next ? queue_us : (int) (crx_done_us - crx_job_us);
    if (!crx_work_new)
    {
        uint32_t end = 0;
        uint32_t cur = crx_work_cursor(&end);
        if (cur && crx_work_old && cur >= crx_work_old && end >= cur)
        {
            crx_work_new = cur;
            crx_stat.work_clip = cur - crx_work_old;
            crx_stat.work_left = end - cur;
        }
    }

    if (!crx_read_result(out))
    {
        craw_crx_release();
        return CRAW_CRX_BAD_FRAME;
    }

    out->us = us;
    if (crx_stat.ok++)
    {
        crx_stat.us_max = MAX(crx_stat.us_max, us);
        crx_stat.us_sum += us;
        if (us > CRX_SLOW_US)
        {
            if (crx_slow_n < CRX_SLOW_MAX)
            {
                crx_slow[crx_slow_n].frame = crx_stat.ok;
                crx_slow[crx_slow_n].us = us;
            }
            crx_slow_n++;
        }
    }
    return CRAW_CRX_OK;
}

static uint32_t be32(const uint8_t *p)
{
    return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

int craw_crx_check_cmp1(const uint8_t *cmp1, uint32_t hs)
{
    return hs >= 28 && cmp1[0] == 0xFF && cmp1[1] == (crx_codec == CODEC_LOSSLESS ? 0x00 : 0x10) &&
           be32(cmp1 + 8) == (uint32_t)crx_w && be32(cmp1 + 12) == (uint32_t)crx_h &&
           cmp1[24] == crx_bpp;
}

void craw_crx_pack_header(const struct craw_crx_frame *f, uint32_t *dst)
{
    int n = (f->n < CRAW_CRX_HDR_CHUNKS) ? f->n : CRAW_CRX_HDR_CHUNKS;
    memset(dst, 0, CRAW_CRX_HDR_SIZE);
    memcpy(dst, "CRXV", 4);
    dst[1] = CRAW_CRX_VER;
    dst[2] = (uint32_t)n;
    dst[3] = f->hs;
    for (int i = 0; i < n; i++)
        dst[8 + i] = f->chunk_size[i];
}

int craw_crx_report(char *buf, int size)
{
    if (!buf || size <= 1) return 0;
    int len = snprintf(buf, (size_t)size - 1, "codec %d, %d Mbps (0: not fixed); encode avg %d max %d us, %d started ahead; "
                       "encoder buffers: not freed %d, late %d, lost %d, refused %d; "
                       "workspace: clip %d, left %d; strength %d; release max %d us; results at %08x to %08x, other channel %d\n",
                       crx_codec, crx_codec == CODEC_MOVIE_CRM ? crx_mbps : 0,
                       (int) (crx_stat.us_sum / MAX(crx_stat.ok - 1, 1)), crx_stat.us_max, crx_stat.ahead,
                       crx_stat.free_timeouts, crx_stat.orphans, crx_stat.orphans_lost, crx_stat.refused,
                       crx_stat.work_clip, crx_stat.work_left, crx_strength, crx_stat.free_us_max,
                       crx_stat.out_first, crx_stat.out_end, crx_stat.out_other);
    len = (len > 0) ? MIN(len, size - 2) : 0;

    if (crx_small_done + crx_small_failed && len < size - 130)
    {
        len += snprintf(buf + len, 130, "results: set up %d, failed %d, ring %d (0 = on), turns %d, short %d (part %d), most %d, piece %d%%\n", crx_small_done, crx_small_failed, crx_ring_off, crx_ring_wraps, crx_ring_short, crx_ring_short_part, crx_ring_most, crx_ring_fill);
    }
    if (len < size - 40) len += snprintf(buf + len, 40, "%d encodes above %d us, frame:us", crx_slow_n, CRX_SLOW_US);
    for (int i = 0; i < MIN(crx_slow_n, CRX_SLOW_MAX) && len < size - 20; i++)
    {
        len += snprintf(buf + len, 18, " %d:%d", crx_slow[i].frame, crx_slow[i].us);
    }
    buf[len++] = '\n';
    buf[len] = 0;
    return len;
}
