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
#include "movie_crm.h"
#include "../../r8_common/r8_strbuf.h"

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>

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

typedef uint32_t (*alg_start_t)(const void *desc, uint32_t n,
                                void (*cb)(void *, uint32_t *), void *ctx);
typedef uint32_t (*alg_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n,
                               uint64_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h,
                               void (*cb)(void *, uint32_t, uint32_t), void *ctx);

static struct semaphore *crx_sem;           /* encode finished */
static struct semaphore *crx_free_sem;      /* buffer freed */
static volatile uint32_t crx_handle;
static volatile int      crx_waiting;       /* an encode is waiting for its callback */

/* A callback that arrives after its encode timed out still owns a buffer.
 * It is kept here and freed later, or algsmgr would leak it. */
#define CRX_ORPHAN_MAX 4
static volatile uint32_t crx_orphan[CRX_ORPHAN_MAX];

static int      crx_started;
static int      crx_issued;                 /* our first job was queued: the init flag is ours */
static volatile int crx_late;               /* a frame was given to algsmgr and never came back */
static int      crx_free_pending;
static uint32_t crx_flag_addr;
static uint32_t crx_flag_old;
static uint32_t crx_header_addr;            /* size of the main header that Canon keeps */
static uint32_t crx_header_old;
static uint32_t crx_work_old, crx_work_new; /* workspace cursor before and after our init */
static int      crx_w, crx_h, crx_bpp, crx_line_px, crx_codec, crx_strength;
static int      crx_mbps, crx_fps_x100;     /* movie CRM only */

static const char *crx_error = "none";
static char crx_error_text[48];             /* for reasons with numbers */

static struct
{
    int ok, ms_max, ms_sum;                 /* times without the first, slow one */
    int free_timeouts, orphans, orphans_lost;
    int work_clip, work_left;               /* encoder workspace: taken by the clip, left after it */
} crx_stat;

const char *craw_crx_error(void)
{
    return crx_error;
}

/* ---- callbacks, run in the algsmgr task: no waiting, no allocation ------- */

static void crx_encode_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    uint32_t h = handles ? handles[0] : 0;
    uint32_t fl = cli();

    if (crx_waiting)
    {
        crx_handle = h;
        crx_waiting = 0;
        sei(fl);
        give_semaphore(crx_sem);
        return;
    }

    crx_late = 0;
    for (int i = 0; h && i < CRX_ORPHAN_MAX; i++)
    {
        if (!crx_orphan[i])
        {
            crx_orphan[i] = h;
            sei(fl);
            return;
        }
    }
    sei(fl);
    if (h) crx_stat.orphans_lost++;
}

static void crx_free_cb(void *ctx, uint32_t a, uint32_t b)
{
    (void)ctx; (void)a; (void)b;
    give_semaphore(crx_free_sem);
}

/* ---- release ------------------------------------------------------------- */

static void crx_free(uint32_t handle)
{
    crx_free_pending++;
    ((alg_free_t)(ALG_FN_FREE | 1u))(handle, crx_free_cb, 0);
}

/* The algsmgr task handles its queue in order: once the free callback has run,
 * the buffer is unlinked before it looks at the next StartEncode. */
static int crx_wait_free(void)
{
    while (crx_free_pending)
    {
        crx_free_pending--;
        if (take_semaphore(crx_free_sem, CRX_FREE_TIMEOUT_MS) != 0)
        {
            crx_stat.free_timeouts++;
            crx_free_pending = 0;
            return 0;
        }
    }
    return 1;
}

static void crx_free_orphans(void)
{
    for (int i = 0; i < CRX_ORPHAN_MAX; i++)
    {
        uint32_t fl = cli();
        uint32_t h = crx_orphan[i];
        if (h) crx_orphan[i] = 0;
        sei(fl);
        if (!h) continue;
        crx_stat.orphans++;
        crx_free(h);
    }
}

void craw_crx_release(void)
{
    uint32_t h = crx_handle;
    crx_handle = 0;
    if (h) crx_free(h);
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
        bpp < 10 || bpp > 14 || (codec != CODEC_LOSSLESS && bpp != 12))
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
    crx_handle = 0;
    crx_free_pending = 0;
    crx_issued = 0;
    crx_late = 0;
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

void craw_crx_stop(void)
{
    if (!crx_started) return;
    crx_started = 0;

    int movie = crx_codec == CODEC_MOVIE_CRM, idle = 1;
    craw_crx_release();
    if (crx_issued)
    {
        for (int i = 0; movie && crx_late && i < CRX_LATE_WAIT_MS / 10; i++) msleep(10);
        /* let a late job finish, then release any handle/orphan it left behind */
        msleep(100);
        craw_crx_release();
        crx_free_orphans();
        idle = crx_wait_free() && !(movie && crx_late);
    }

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

    if (((alg_hdr_t)(ALG_FN_HDR | 1u))(crx_handle, &hdr, &hs) != 0 ||
        ((alg_ring_t)(ALG_FN_RING | 1u))(crx_handle, &n, &addrs, &sizes) != 0)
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
        out->n++;
    }

    if (!ok || !out->n)
    {
        crx_error = "bad result address";
        return 0;
    }

    return 1;
}

int craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms)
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
    if (!crx_wait_free())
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

    crx_drain(crx_sem);
    crx_handle = 0;
    crx_waiting = 1;

    int t0 = get_ms_clock();
    if (((alg_start_t)(ALG_FN_START | 1u))(desc, 1, crx_encode_cb, 0) & 1)
    {
        crx_waiting = 0;
        crx_error = "StartEncode refused";
        return CRAW_CRX_BAD_FRAME;
    }

    crx_issued = 1;
    take_semaphore(crx_sem, timeout_ms);
    {
        uint32_t fl = cli();
        crx_late = crx_waiting;
        crx_waiting = 0;
        sei(fl);
    }
    if (!crx_handle)
    {
        /* Do not reset algsmgr's ring here: it also holds Canon's own buffers,
         * and doing so froze the camera. The job may still run: keep its workspace. */
        crx_work_new = crx_work_old = 0;
        crx_error = "encoder timeout";
        return CRAW_CRX_DEAD;
    }

    int ms = get_ms_clock() - t0;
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

    if (crx_stat.ok++)
    {
        crx_stat.ms_max = MAX(crx_stat.ms_max, ms);
        crx_stat.ms_sum += ms;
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
    int len = snprintf(buf, (size_t)size - 1, "codec %d, %d Mbps (0: not fixed); encode avg %d max %d; "
                       "encoder buffers: not freed %d, late %d, lost %d; "
                       "workspace: clip %d, left %d; strength %d\n",
                       crx_codec, crx_codec == CODEC_MOVIE_CRM ? crx_mbps : 0,
                       crx_stat.ms_sum / MAX(crx_stat.ok - 1, 1), crx_stat.ms_max,
                       crx_stat.free_timeouts, crx_stat.orphans, crx_stat.orphans_lost,
                       crx_stat.work_clip, crx_stat.work_left, crx_strength);
    return (len > 0) ? MIN(len, size - 2) : 0;
}
