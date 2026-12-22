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
 * plain lossless profile (encoder id 0). It takes any depth >= 8 (0xE088F5C4);
 * only the lossy C-RAW profile insists on 14 bits (0xE088F5A2). The encoder
 * computes its read pitch as line * depth / 8, so word 5 must be the depth the
 * sensor data is really packed with.
 */

#include "craw_crx.h"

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
#define ALG_INIT_FLAG_OFS   0x1A8u          /* + 4 * encoder id; id 0 for type 0 */

#define CRX_DESC_WORDS      22
#define CRX_MAX_CHUNK       (64u * 1024u * 1024u)
#define CRX_MAX_RING        64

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
static int      crx_free_pending;
static uint32_t crx_flag_addr;
static uint32_t crx_flag_old;
static int      crx_w, crx_h, crx_bpp, crx_line_px;

static const char *crx_error = "none";

static struct
{
    int      ok, bad, dead;
    int      ms_min, ms_max, ms_sum, ms_first;
    int      free_timeouts, orphans, orphans_lost;
    uint32_t desc[CRX_DESC_WORDS];          /* first descriptor of the clip */
    struct craw_crx_frame first;            /* first result: sizes and addresses */
    int      ring_n;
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

    if (crx_waiting)
    {
        crx_handle = h;
        give_semaphore(crx_sem);
        return;
    }

    for (int i = 0; h && i < CRX_ORPHAN_MAX; i++)
    {
        if (!crx_orphan[i])
        {
            crx_orphan[i] = h;
            return;
        }
    }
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
        uint32_t h = crx_orphan[i];
        if (!h) continue;
        crx_orphan[i] = 0;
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

/* ---- start / stop -------------------------------------------------------- */

static void crx_drain(struct semaphore *sem)
{
    for (int i = 0; i < 16 && take_semaphore_now(sem) == 0; i++) { }
}

int craw_crx_start(int w, int h, int bpp, int line_px)
{
    if (crx_started) craw_crx_stop();
    memset(&crx_stat, 0, sizeof(crx_stat));

    if (w <= 0 || h <= 0 || line_px < w || (w & 1) || (h & 1) || bpp < 10 || bpp > 14)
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
    uint32_t flag_addr = mgr + ALG_INIT_FLAG_OFS;
    uint32_t flag = RD32(flag_addr);
    if (flag > 1)
    {
        crx_error = "unexpected init flag";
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

    crx_w = w;
    crx_h = h;
    crx_bpp = bpp;
    crx_line_px = line_px;
    crx_handle = 0;
    crx_free_pending = 0;
    crx_issued = 0;
    crx_error = "none";

    crx_flag_addr = flag_addr;
    crx_flag_old  = flag;
    RD32(flag_addr) = 0;
    crx_started = 1;
    return 0;
}

void craw_crx_stop(void)
{
    if (!crx_started) return;
    crx_started = 0;

    craw_crx_release();
    if (crx_issued)
    {
        /* let a late job finish, then free what it left behind */
        msleep(100);
        crx_free_orphans();
        crx_wait_free();
        /* the encoder is configured for our frames: make Canon set it up again */
        RD32(crx_flag_addr) = 0;
    }
    else
    {
        RD32(crx_flag_addr) = crx_flag_old;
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
        crx_error = "empty result";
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
            crx_error = "too much data";
            return 0;
        }
        out->chunk_ibus[out->n] = crx_to_ibus(addrs[i]);
        out->chunk_size[out->n] = sizes[i];
        ok = ok && out->chunk_ibus[out->n];
        out->n++;
    }
    crx_stat.ring_n = n;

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

    crx_free_orphans();
    if (!crx_wait_free())
    {
        crx_error = "buffer not freed";
        crx_stat.dead++;
        return CRAW_CRX_DEAD;
    }

    /* we cleared the flag; if it is set before our first job, Canon has
     * started encoding something itself */
    if (!crx_issued && RD32(crx_flag_addr) != 0)
    {
        crx_error = "encoder used by Canon";
        crx_stat.dead++;
        return CRAW_CRX_DEAD;
    }

    uint32_t desc[CRX_DESC_WORDS];
    memset(desc, 0, sizeof(desc));
    desc[1] = crx_w;
    desc[2] = crx_h;
    desc[5] = crx_bpp;
    desc[6] = IBUS_LO(src_ibus);
    desc[7] = IBUS_DRAM_CH(src_ibus);
    desc[8] = crx_line_px;

    crx_drain(crx_sem);
    crx_handle = 0;
    crx_waiting = 1;

    int t0 = get_ms_clock();
    if (((alg_start_t)(ALG_FN_START | 1u))(desc, 1, crx_encode_cb, 0) & 1)
    {
        crx_waiting = 0;
        crx_error = "StartEncode refused";
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    if (!crx_issued)
    {
        crx_issued = 1;
        memcpy(crx_stat.desc, desc, sizeof(desc));
    }

    take_semaphore(crx_sem, timeout_ms);
    crx_waiting = 0;
    if (!crx_handle)
    {
        /* Do not reset algsmgr's ring here: it also holds Canon's own buffers,
         * and doing so froze the camera. */
        crx_error = "encoder timeout";
        crx_stat.dead++;
        return CRAW_CRX_DEAD;
    }

    int ms = get_ms_clock() - t0;

    if (!crx_read_result(out))
    {
        craw_crx_release();
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    if (!crx_stat.ok)
    {
        /* includes the encoder's own start-up: kept out of the statistics */
        crx_stat.ms_first = ms;
        crx_stat.first = *out;
    }
    else
    {
        if (crx_stat.ok == 1 || ms < crx_stat.ms_min) crx_stat.ms_min = ms;
        if (ms > crx_stat.ms_max) crx_stat.ms_max = ms;
        crx_stat.ms_sum += ms;
    }
    crx_stat.ok++;
    return CRAW_CRX_OK;
}

static uint32_t be32(const uint8_t *p)
{
    return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

int craw_crx_check_cmp1(const uint8_t *cmp1, uint32_t hs)
{
    return hs >= 28 && cmp1[0] == 0xFF && cmp1[1] == 0x00 &&
           be32(cmp1 + 8) == (uint32_t)crx_w && be32(cmp1 + 12) == (uint32_t)crx_h &&
           cmp1[24] == crx_bpp;
}

void craw_crx_pack_header(const struct craw_crx_frame *f, uint32_t *dst)
{
    memset(dst, 0, CRAW_CRX_HDR_SIZE);
    memcpy(dst, "CRXV", 4);
    dst[1] = CRAW_CRX_VER;
    dst[2] = f->n;
    dst[3] = f->hs;
    for (int i = 0; i < f->n; i++)
        dst[8 + i] = f->chunk_size[i];
}

int craw_crx_report(char *buf, int size)
{
    int len = 0;

    #define ADD(fmt, ...) do { \
        if (len < size - 1) len += snprintf(buf + len, size - len, fmt, ## __VA_ARGS__); \
        if (len > size - 1) len = size - 1; } while (0)

    int n = crx_stat.ok - 1;
    ADD("encoder: %dx%d %d-bit line %d px, last error: %s\n",
        crx_w, crx_h, crx_bpp, crx_line_px, crx_error);
    ADD("encoded: ok %d bad %d dead %d, free timeouts %d, orphans %d lost %d\n",
        crx_stat.ok, crx_stat.bad, crx_stat.dead, crx_stat.free_timeouts,
        crx_stat.orphans, crx_stat.orphans_lost);
    ADD("encode ms: first %d, then min %d avg %d max %d\n", crx_stat.ms_first,
        crx_stat.ms_min, n > 0 ? crx_stat.ms_sum / n : 0, crx_stat.ms_max);
    ADD("desc:");
    for (int i = 0; i < CRX_DESC_WORDS; i++)
        ADD(" %x", crx_stat.desc[i]);
    ADD("\nfirst result: ring %d, hdr %x:%x size %d\n", crx_stat.ring_n,
        IBUS_DRAM_CH(crx_stat.first.hdr_ibus), IBUS_LO(crx_stat.first.hdr_ibus), crx_stat.first.hs);
    for (int i = 0; i < crx_stat.first.n; i++)
        ADD("  chunk %d: %x:%x size %d\n", i, IBUS_DRAM_CH(crx_stat.first.chunk_ibus[i]),
            IBUS_LO(crx_stat.first.chunk_ibus[i]), crx_stat.first.chunk_size[i]);
    #undef ADD
    return len;
}
