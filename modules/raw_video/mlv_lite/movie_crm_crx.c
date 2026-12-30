/** Dedicated Canon Movie CRM (codec 16) encoder backend for EOS R8 1.5.0.
 *
 * Kept separate from craw_crx.c (Still CRX codec 0 / 13) because codec 16
 * switches algsmgr to ENC_MODE_MOVIE (0x2000) and requires the Sitter/VCodec
 * sub-core (0xD2710000, IRQ 395) to be powered on and initialized first.
 *
 * Verified R8 1.5.0 ROM entry points:
 *   ALG_MGR_GLOBAL        0x00012938  algsmgr state pointer
 *   SITTER_INIT_GLOBAL    0x00012404  checked non-zero by 0xE0536E72 (SitterInit)
 *   SITTER_OBJ_ADDR       0x0001C888  set by 0xE05E1346 (SitterInit), cleared by 0xE05E1372
 *   SITTER_VER_MMIO       0xD2710074  expected 0x107F0249 (only read when SITTER_OBJ_ADDR != 0)
 *   VCODEC_REFCOUNT_ADDR  0x00004F20  MovieDS::MovieCommon.c refcount struct
 *   ENC_DRIVER_GLOBAL     0x0002BEC4  drv (+0x08 ws base, +0x0C ws size, +0x10 mode)
 *   ALG_FN_SET_ERR_CB     0xE0A2D02E  event 12: set error callback (EncDrvWrapperRaw 0xE05B0B8A)
 *   ALG_FN_CLR_ERR_CB     0xE0A2D08E  event 12: clear error callback
 *   ALG_FN_START          0xE0A2D0EC  ALGSMGR_StartEncode
 *   ALG_FN_HDR            0xE0A2D656  GetMainHeader
 *   ALG_FN_RING           0xE0A2D59C  GetRingList
 *   ALG_FN_FREE           0xE0A2D6A2  FreeEncBuffer
 *   ALG_FN_END_MOVIE      0xE0A2D78E  event 10: mode 0x2000->0x1001 + WorkMem_Free
 *   ALG_FN_CHANGE_MODE    0xE0A2D946  event 11: algsmgrChangeMode(mgr, codec) -> CRawCreate(0x2000)
 *   VCODEC_FN_START       0xE05B7608  (dec_sram, enc_sram, keep_wm) -> SitterInit + VCodecInit + ENC SRAM
 *   VCODEC_FN_STOP        0xE05B77B0  (keep_wm) -> VCodecTerminate + SitterStop + WorkMem 21 free
 *   ALG_FN_ADD_RING       0xE05E142C  give one half of the output buffer to algsmgr
 *   WM_FN_IBUS / _SIZE    0xE084C7D4 / 0xE084C7E0  address / size of a WorkMem part
 *
 * Output buffer: the first StartEncode in movie mode runs StartQEncode (0xE05E2A46).
 * With [mgr+0x2A4] == 0 it asks for WorkMem 97, which has no entry in the R8 area
 * table, and waits for it without a timeout (0xE05E2B14). With a handle in
 * [mgr+0x2A4] it skips that. So we take two neighbouring areas on DRAM Ch1 (0xDC and 0xDD)
 * ourselves, with a timeout, put a handle for both in [mgr+0x2A4], and do what
 * 0xE05E2B3A..0xE05E2BB2 does with it. Event 10 frees one handle, we free the other. No ROM patch.
 */

#include "movie_crm_crx.h"
#include "../../r8_common/r8_strbuf.h"

#include <dryos.h>
#include <fio-ml.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <mem.h>

extern WEAK_FUNC(ret_0) void WorkMem_Alloc(uint32_t id, void (*cbr)(void *ctx, void *handle), void *ctx);
extern WEAK_FUNC(ret_0) void WorkMem_Free(void *handle, void (*cbr)(void *ctx), void *ctx);

#ifndef CONFIG_DIGIC_X
#define CONFIG_DIGIC_X
#endif
#include "ibus.h"

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define ALG_MGR_GLOBAL       0x00012938u
#define SITTER_INIT_GLOBAL   0x00012404u
#define SITTER_OBJ_ADDR      0x0001C888u
#define SITTER_VER_MMIO      0xD2710074u
#define VCODEC_REFCOUNT_ADDR 0x00004F20u
#define ENC_DRIVER_GLOBAL    0x0002BEC4u

#define ALG_FN_SET_ERR_CB    0xE0A2D02Eu
#define ALG_FN_CLR_ERR_CB    0xE0A2D08Eu
#define ALG_FN_START         0xE0A2D0ECu
#define ALG_FN_HDR           0xE0A2D656u
#define ALG_FN_RING          0xE0A2D59Cu
#define ALG_FN_FREE          0xE0A2D6A2u
#define ALG_FN_END_MOVIE     0xE0A2D78Eu
#define ALG_FN_CHANGE_MODE   0xE0A2D946u
#define VCODEC_FN_START      0xE05B7608u
#define VCODEC_FN_STOP       0xE05B77B0u
#define MEMIF_STATE_ADDR     0x00004A14u     /* +0 saved mode, +4 current mode, +8 active client */
#define ALG_FN_ADD_RING      0xE05E142Cu
#define WM_FN_IBUS           0xE084C7D4u
#define WM_FN_SIZE           0xE084C7E0u

/* Do not start the sub-core with its own log on (SitterInit words 4..6): the camera froze at
 * the first frame in 2 of 2 tests. */

#define ALG_STATE_OFS        0x0Cu           /* state machine object, state at +0x1C */
#define ALG_MODE_OFS         0x30u           /* 0x1001 still, 0x2000 movie */
#define ALG_INIT_FLAG_OFS    0x1A8u          /* + 4 * encoder id */
#define ALG_NODE_LAST_OFS    0x118u          /* list of output buffers; empty: points to itself */
#define ALG_NODE_FIRST_OFS   0x11Cu
#define ALG_BUF_COUNT_OFS    0x190u          /* output buffers ready for movie frames */
#define ALG_FREE_REQ_OFS     0x1A0u          /* a buffer free request is waiting */
#define ALG_HOLD_OFS         0x220u          /* not 0: StartEncode only queues the frame (0xE05E2CD8) */
#define ALG_TEARDOWN_OFS     0x3B4u          /* set by event 10, cleared by StartQEncode */
#define ALG_WORKMEM_OFS      0x2A4u          /* movie CRM WorkMem handle while active */
#define ALG_HEADER_SIZE_OFS  0x2C4u          /* + 8 * encoder id */

#define CODEC_MOVIE_CRM      16
#define ENCODER_MOVIE_CRM    27

/* 44.6 MB areas on DRAM Ch1. Area 0xE7 has the same size, but is on Ch3: with it no frame ever
 * came back. */
#define WORKMEM_MOVIE_CH1    0xDDu
#define WORKMEM_MOVIE_CH1_IBUS 0x11C98F000ull
#define WORKMEM_MOVIE_SIZE   0x02A94000u
#define WORKMEM_WAIT_MS      500

/* RscMgr state, only read for the log: see 0xE0122CEC (allocate) */
#define RSCMGR_GLOBAL        0x00006E74u     /* [[..]+0x14] != 0: memory map is changing, all requests wait */
#define RSCMGR_BUSY_BITS     0x000F6B38u     /* one bit per block */
#define WORKMEM_MOVIE_DC_BLOCK  194          /* the block of area 0xDC */
#define WORKMEM_MOVIE_CH1_BLOCK 196          /* the block of area 0xDD */

#define ALG_STATE_IDLE       1               /* 2 = encoding */
#define NODE_STATE_READY     1
#define NODE_PARTS_MOVIE     40              /* asserted at 0xE088387E */

#define MCRM_DESC_WORDS      22
#define MCRM_MAX_CHUNK       (64u * 1024u * 1024u)
#define MCRM_MAX_RING        128
#define MCRM_FREE_TIMEOUT_MS 200
#define MCRM_LATE_WAIT_MS    1000            /* after a timeout: last chance for the callback */
#define MCRM_FIRST_WAIT_MS   1000            /* test frame: 25 times a frame period */
#define MCRM_ORPHAN_MAX      4
#define MCRM_STEP_LOG_PATH   "ML/LOGS/CRM_STEP.LOG"

typedef uint32_t (*alg_set_err_t)(void (*cb)(void *ctx, uint32_t a, uint32_t b), void *ctx);
typedef uint32_t (*alg_chmode_t)(uint32_t codec);
typedef uint32_t (*alg_start_t)(const void *desc, uint32_t n,
                                void (*cb)(void *, uint32_t *), void *ctx);
typedef uint32_t (*alg_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n,
                               uint64_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h,
                               void (*cb)(void *, uint32_t, uint32_t), void *ctx);
typedef void     (*vcodec_start_t)(uint32_t dec_sram, uint32_t enc_sram, uint32_t keep_wm);
typedef void     (*vcodec_stop_t)(uint32_t keep_wm);
typedef uint32_t (*alg_add_ring_t)(uint32_t mgr, uint32_t unused, uint64_t ibus, uint32_t size,
                                   uint32_t movie, uint32_t pair, uint32_t type);
typedef uint64_t (*wm_ibus_t)(void *handle, uint32_t part, uint32_t size);
typedef uint32_t (*wm_size_t)(void *handle, uint32_t part);

static struct semaphore *mcrm_sem;
static struct semaphore *mcrm_free_sem;
static struct semaphore *mcrm_wm_sem;

static volatile uint32_t mcrm_handle;
static volatile int      mcrm_waiting;
static volatile uint32_t mcrm_orphan[MCRM_ORPHAN_MAX];

static volatile int      mcrm_notify_cnt;
static volatile uint32_t mcrm_notify_a;
static volatile uint32_t mcrm_notify_b;

enum { MCRM_WM_IDLE, MCRM_WM_WAIT, MCRM_WM_GOT, MCRM_WM_LATE };
static volatile int      mcrm_wm_state;
static void * volatile   mcrm_wm_handle;

static int      mcrm_started;
static int      mcrm_issued;
static int      mcrm_free_pending;
static int      mcrm_vcodec_on;
static int      mcrm_errcb_on;
static void    *mcrm_wm0;
static void    *mcrm_wm1;
static uint32_t mcrm_fake_wm[8]; /* [6] = +0x18 = 2 * WORKMEM_MOVIE_SIZE read by WM_FN_SIZE (0xE0122706) */
static int      mcrm_mode_on;
static int      mcrm_timed_out;             /* a frame was given to algsmgr and never came back */
static int      mcrm_wedged;                /* until power off: Canon's encoder can't be used or shut down */
static uint32_t mcrm_flag_addr, mcrm_flag_old;
static uint32_t mcrm_header_addr, mcrm_header_old;
static int      mcrm_w, mcrm_h, mcrm_bpp, mcrm_line_px;
static int      mcrm_bitrate_mbps, mcrm_fps_x100;


static const char *mcrm_error = "none";
static char mcrm_error_text[48];
static char mcrm_step_buf[160];

static struct
{
    int ok, ms_max, ms_sum;
    int free_timeouts, orphans, orphans_lost;
    int bitrate_mbps, fps_x100, cmp1_bytes;
} mcrm_stat;

/* ---- step checkpoint log (flushed immediately, static buffer) ------------ */

static void mcrm_step_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(mcrm_step_buf, sizeof(mcrm_step_buf) - 1, fmt, ap);
    va_end(ap);
    if (len <= 0) return;
    if (len >= (int)sizeof(mcrm_step_buf) - 1) len = (int)sizeof(mcrm_step_buf) - 2;
    mcrm_step_buf[len] = '\0';

    FILE *f = FIO_CreateFileOrAppend(MCRM_STEP_LOG_PATH);
    if (f)
    {
        FIO_WriteFile(f, mcrm_step_buf, len);
        FIO_CloseFile(f);
    }
}

const char *movie_crm_crx_error(void)
{
    return mcrm_error;
}

/* ---- callbacks (algsmgr task context: no waiting, no allocation) --------- */

/* Canon calls it an error callback, but it also comes once for each good frame (7554 times for
 * 7551 frames in M30-2247). So it is only counted. */
static void mcrm_notify_cb(void *ctx, uint32_t a, uint32_t b)
{
    (void)ctx;
    mcrm_notify_a = a;
    mcrm_notify_b = b;
    mcrm_notify_cnt++;
}

static void mcrm_encode_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    uint32_t h = handles ? handles[0] : 0;
    uint32_t fl = cli();

    if (mcrm_waiting)
    {
        mcrm_handle = h;
        mcrm_waiting = 0;
        sei(fl);
        give_semaphore(mcrm_sem);
        return;
    }

    for (int i = 0; h && i < MCRM_ORPHAN_MAX; i++)
    {
        if (!mcrm_orphan[i])
        {
            mcrm_orphan[i] = h;
            sei(fl);
            return;
        }
    }
    sei(fl);
    if (h) mcrm_stat.orphans_lost++;
}

static void mcrm_free_cb(void *ctx, uint32_t a, uint32_t b)
{
    (void)ctx; (void)a; (void)b;
    give_semaphore(mcrm_free_sem);
}

static void mcrm_wm_alloc_cbr(void *ctx, void *handle)
{
    (void)ctx;
    uint32_t fl = cli();
    int late = (mcrm_wm_state == MCRM_WM_LATE);
    mcrm_wm_handle = handle;
    mcrm_wm_state = late ? MCRM_WM_IDLE : MCRM_WM_GOT;
    sei(fl);
    if (late)
    {
        if (handle) WorkMem_Free(handle, 0, 0);
    }
    else
    {
        give_semaphore(mcrm_wm_sem);
    }
}

/* ---- helpers ------------------------------------------------------------- */

static void mcrm_drain(struct semaphore *sem)
{
    for (int i = 0; i < 16 && take_semaphore_now(sem) == 0; i++) { }
}

static void mcrm_free(uint32_t handle)
{
    mcrm_free_pending++;
    ((alg_free_t)(ALG_FN_FREE | 1u))(handle, mcrm_free_cb, 0);
}

static int mcrm_wait_free(void)
{
    while (mcrm_free_pending)
    {
        mcrm_free_pending--;
        if (take_semaphore(mcrm_free_sem, MCRM_FREE_TIMEOUT_MS) != 0)
        {
            mcrm_stat.free_timeouts++;
            mcrm_free_pending = 0;
            return 0;
        }
    }
    return 1;
}

static void mcrm_free_orphans(void)
{
    for (int i = 0; i < MCRM_ORPHAN_MAX; i++)
    {
        uint32_t fl = cli();
        uint32_t h = mcrm_orphan[i];
        if (h) mcrm_orphan[i] = 0;
        sei(fl);
        if (!h) continue;
        mcrm_stat.orphans++;
        mcrm_free(h);
    }
}

void movie_crm_crx_release(void)
{
    uint32_t h = mcrm_handle;
    mcrm_handle = 0;
    if (h) mcrm_free(h);
}

static int mcrm_snap_fps_x100(int fps_x1000)
{
    /* the nearest: 23.98 and 24.00 are only 20 apart */
    static const int canon[] = { 2398, 2400, 2500, 2997, 5000, 5994 };
    int best = 0;
    for (int i = 1; i < (int)COUNT(canon); i++)
        if (ABS(fps_x1000 - canon[i] * 10) < ABS(fps_x1000 - canon[best] * 10)) best = i;
    return ABS(fps_x1000 - canon[best] * 10) <= 60 ? canon[best] : 0;
}

static int mcrm_valid_bitrate(int mbps)
{
    static const int rates[] = {
        138, 144, 172, 210, 212, 218, 221, 250,
        265, 287, 344, 420, 430, 448, 600, 900
    };
    for (int i = 0; i < (int)COUNT(rates); i++)
        if (rates[i] == mbps) return 1;
    return 0;
}

/* what decides whether algsmgr can take a frame, and whether RscMgr can give memory */
static void mcrm_log_state(const char *when)
{
    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    uint32_t sm  = mgr ? RD32(mgr + ALG_STATE_OFS) : 0;
    uint32_t rsc = RD32(RSCMGR_GLOBAL);
    if (!mgr) return;

    mcrm_step_log("%s: state=%d mode=%x wm=%x hold=%d freq=%x td=%d bufs=%d notify=%d\n", when,
                  sm ? (int)RD32(sm + 0x1C) : -1, (int)RD32(mgr + ALG_MODE_OFS),
                  (int)RD32(mgr + ALG_WORKMEM_OFS), (int)RD32(mgr + ALG_HOLD_OFS),
                  (int)RD32(mgr + ALG_FREE_REQ_OFS), (int)RD32(mgr + ALG_TEARDOWN_OFS),
                  (int)RD32(mgr + ALG_BUF_COUNT_OFS), mcrm_notify_cnt);
    mcrm_step_log("%s: dc busy=%d dd busy=%d memmap changing=%d memif=%d/%d/%d\n", when,
                  (int)((RD32(RSCMGR_BUSY_BITS + 4 * (WORKMEM_MOVIE_DC_BLOCK / 32)) >> (WORKMEM_MOVIE_DC_BLOCK % 32)) & 1),
                  (int)((RD32(RSCMGR_BUSY_BITS + 4 * (WORKMEM_MOVIE_CH1_BLOCK / 32)) >> (WORKMEM_MOVIE_CH1_BLOCK % 32)) & 1),
                  rsc ? (int)RD32(rsc + 0x14) : -1,
                  (int)RD32(MEMIF_STATE_ADDR),
                  (int)RD32(MEMIF_STATE_ADDR + 4),
                  (int)RD32(MEMIF_STATE_ADDR + 8));
}

/* Ask RscMgr for a memory area. If it does not answer in time the request stays queued:
 * the callback then gives the area back, and mcrm_wm_state stays LATE until it did. */
static void *mcrm_take_workmem(uint32_t id)
{
    if (!mcrm_wm_sem) mcrm_wm_sem = create_named_semaphore("mcrm_wm", SEM_CREATE_LOCKED);
    if (!mcrm_wm_sem) return 0;
    if (mcrm_wm_state != MCRM_WM_IDLE) return 0;

    mcrm_drain(mcrm_wm_sem);
    mcrm_wm_handle = 0;
    mcrm_wm_state = MCRM_WM_WAIT;
    WorkMem_Alloc(id, mcrm_wm_alloc_cbr, 0);
    take_semaphore(mcrm_wm_sem, WORKMEM_WAIT_MS);

    uint32_t fl = cli();
    int got = (mcrm_wm_state == MCRM_WM_GOT);
    void *h = got ? mcrm_wm_handle : 0;
    mcrm_wm_handle = 0;
    mcrm_wm_state = got ? MCRM_WM_IDLE : MCRM_WM_LATE;
    sei(fl);
    return h;
}

/* Give algsmgr its output buffer, like 0xE05E2B3A..0xE05E2BB2. algsmgr must be idle in
 * movie mode: Canon changes this list from the algsmgr task only, and there is no lock.
 * Both halves end up in one buffer node: the first call adds it, the second completes it. */
static int mcrm_give_buffer(uint32_t mgr, int pixels)
{
    uint32_t list = mgr + ALG_NODE_LAST_OFS;
    uint32_t sm = RD32(mgr + ALG_STATE_OFS);
    if (!sm || RD32(sm + 0x1C) != ALG_STATE_IDLE)
    {
        mcrm_error = "algsmgr not idle";
        return 0;
    }
    if (RD32(mgr + ALG_NODE_FIRST_OFS) != list)
    {
        /* StartQEncode would use the first one, not ours (0xE088406E) */
        mcrm_error = "encoder has other buffers";
        return 0;
    }

    static const struct { uint32_t id0, id1; uint64_t ibus0; } pairs[] = {
        { 0xDCu, 0xDDu, 0x119EFB000ull },
        { 0xDBu, 0xDCu, 0x117467000ull },
        { 0xDAu, 0xDBu, 0x1149D3000ull },
        { 0xD9u, 0xDAu, 0x111F3F000ull },
    };

    uint64_t ibus = 0;
    uint32_t half = 0;
    int got_buf = 0;

    for (int i = 0; i < (int)COUNT(pairs); i++)
    {
        void *wm0 = mcrm_take_workmem(pairs[i].id0);
        if (!wm0) continue;
        void *wm1 = mcrm_take_workmem(pairs[i].id1);
        if (!wm1)
        {
            WorkMem_Free(wm0, 0, 0);
            continue;
        }

        uint32_t sz0 = ((wm_size_t)(WM_FN_SIZE | 1u))(wm0, 0);
        uint64_t addr0 = ((wm_ibus_t)(WM_FN_IBUS | 1u))(wm0, 0, sz0);
        uint32_t sz1 = ((wm_size_t)(WM_FN_SIZE | 1u))(wm1, 0);
        uint64_t addr1 = ((wm_ibus_t)(WM_FN_IBUS | 1u))(wm1, 0, sz1);
        if (sz0 != WORKMEM_MOVIE_SIZE || sz1 != WORKMEM_MOVIE_SIZE ||
            addr0 != pairs[i].ibus0 || addr1 != pairs[i].ibus0 + WORKMEM_MOVIE_SIZE)
        {
            WorkMem_Free(wm1, 0, 0);
            WorkMem_Free(wm0, 0, 0);
            continue;
        }

        mcrm_wm0 = wm0;
        mcrm_wm1 = wm1;
        memset(mcrm_fake_wm, 0, sizeof(mcrm_fake_wm));
        mcrm_fake_wm[0] = pairs[i].id0;
        mcrm_fake_wm[1] = 1u;
        mcrm_fake_wm[4] = (uint32_t)addr0;
        mcrm_fake_wm[5] = (uint32_t)(addr0 >> 32);
        mcrm_fake_wm[6] = 2u * WORKMEM_MOVIE_SIZE;

        /* from here on event 10 frees it (after stop restores real wm0) */
        RD32(mgr + ALG_WORKMEM_OFS) = (uint32_t)(uintptr_t)mcrm_fake_wm;
        ibus = addr0;
        half = WORKMEM_MOVIE_SIZE;
        got_buf = 1;
        mcrm_step_log("wm_pair %x+%x ibus=%x:%x total=%x\n",
                      (int)pairs[i].id0, (int)pairs[i].id1,
                      (int)(addr0 >> 32), (int)(uint32_t)addr0,
                      (int)(2u * WORKMEM_MOVIE_SIZE));
        break;
    }

    /* one area is enough up to 4K; not tried on the camera */
    if (!got_buf && pixels <= 4016 * 2256)
    {
        void *wm0 = mcrm_take_workmem(WORKMEM_MOVIE_CH1);
        if (wm0)
        {
            uint32_t sz0 = ((wm_size_t)(WM_FN_SIZE | 1u))(wm0, 0);
            uint64_t addr0 = ((wm_ibus_t)(WM_FN_IBUS | 1u))(wm0, 0, sz0);
            if (sz0 == WORKMEM_MOVIE_SIZE && addr0 == WORKMEM_MOVIE_CH1_IBUS)
            {
                mcrm_wm0 = wm0;
                mcrm_wm1 = 0;
                RD32(mgr + ALG_WORKMEM_OFS) = (uint32_t)(uintptr_t)wm0;
                ibus = addr0;
                half = WORKMEM_MOVIE_SIZE / 2u;
                got_buf = 1;
                mcrm_step_log("wm_single %x ibus=%x:%x size=%x\n",
                              (int)WORKMEM_MOVIE_CH1,
                              (int)(addr0 >> 32), (int)(uint32_t)addr0, (int)sz0);
            }
            else
            {
                WorkMem_Free(wm0, 0, 0);
            }
        }
    }

    if (!got_buf)
    {
        mcrm_error = "workmem Ch1 not free";
        return 0;
    }

    uint32_t rc0 = ((alg_add_ring_t)(ALG_FN_ADD_RING | 1u))(mgr, 0, ibus, half, 1, 1, 0);
    uint32_t rc1 = ((alg_add_ring_t)(ALG_FN_ADD_RING | 1u))(mgr, 0, ibus + half, half, 1, 1, 0);
    uint32_t node = RD32(mgr + ALG_NODE_FIRST_OFS);
    int one = node != list && node == RD32(list);
    uint32_t state = one ? RD32(node + 8) : 0;
    uint32_t parts = one ? RD32(node + 52) : 0;
    uint32_t count = RD32(mgr + ALG_BUF_COUNT_OFS);
    mcrm_step_log("rings rc=%x,%x node=%x one=%d state=%d parts=%d count=%d\n",
                  (int)rc0, (int)rc1, (int)node, one, (int)state, (int)parts, (int)count);

    if ((rc0 & 1) || (rc1 & 1) || state != NODE_STATE_READY || parts != NODE_PARTS_MOVIE || count != 1)
    {
        /* event 10 only frees complete buffers, so this can't be undone */
        mcrm_wedged = 1;
        mcrm_error = "buffer setup failed, remove the battery";
        return 0;
    }

    RD32(mgr + ALG_TEARDOWN_OFS) = 0;
    RD32(mgr + ALG_HOLD_OFS) = 0;
    return 1;
}

/* ---- start / stop -------------------------------------------------------- */

int movie_crm_crx_start(int w, int h, int bpp, int line_px, int bitrate_mbps, int fps_x1000)
{
    if (mcrm_wedged)
    {
        mcrm_error = "encoder stuck, remove the battery";
        return -1;
    }
    if (mcrm_started) movie_crm_crx_stop();
    mcrm_issued = 0;
    mcrm_timed_out = 0;
    mcrm_free_pending = 0;
    mcrm_flag_addr = 0;
    memset(&mcrm_stat, 0, sizeof(mcrm_stat));

    if (w <= 0 || h <= 0 || line_px < w || (w & 1) || (h & 1) || bpp != 12)
    {
        mcrm_error = "bad geometry (Movie CRM needs 12-bit)";
        return -1;
    }
    if (!mcrm_valid_bitrate(bitrate_mbps))
    {
        mcrm_error = "bad Movie CRM bitrate";
        return -1;
    }
    int fps100 = mcrm_snap_fps_x100(fps_x1000);
    if (!fps100)
    {
        mcrm_error = "unsupported fps for Movie CRM";
        return -1;
    }

    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    if (!mgr)
    {
        mcrm_error = "algsmgr not running";
        return -1;
    }
    if (!RD32(SITTER_INIT_GLOBAL))
    {
        mcrm_error = "sitter not initialized";
        return -1;
    }
    if (RD32(mgr + ALG_WORKMEM_OFS) != 0)
    {
        mcrm_error = "movie encoder busy";
        return -1;
    }
    if (mcrm_wm0 || mcrm_wm1)
    {
        mcrm_error = "movie buffer still held";
        return -1;
    }

    uint32_t flag_addr = mgr + ALG_INIT_FLAG_OFS + 4 * ENCODER_MOVIE_CRM;
    uint32_t flag = RD32(flag_addr);
    uint32_t header_addr = mgr + ALG_HEADER_SIZE_OFS + 8 * ENCODER_MOVIE_CRM;
    uint32_t header_size = RD32(header_addr);
    if (flag > 1 || header_size > CRAW_CRX_MAX_CMP1)
    {
        mcrm_error = "unexpected init flag";
        return -1;
    }

    if (!mcrm_sem)      mcrm_sem      = create_named_semaphore("mcrm_enc",  SEM_CREATE_LOCKED);
    if (!mcrm_free_sem) mcrm_free_sem = create_named_semaphore("mcrm_free", SEM_CREATE_LOCKED);
    if (!mcrm_sem || !mcrm_free_sem)
    {
        mcrm_error = "no semaphore";
        return -1;
    }
    mcrm_drain(mcrm_sem);
    mcrm_drain(mcrm_free_sem);

    mcrm_notify_cnt = 0;
    mcrm_notify_a = 0;
    mcrm_notify_b = 0;

    FIO_RemoveFile(MCRM_STEP_LOG_PATH);
    mcrm_step_log("start %dx%d %dMbps fps=%d ref=%x obj=%x mode=%x\n",
                  w, h, bitrate_mbps, fps100,
                  (int)RD32(VCODEC_REFCOUNT_ADDR),
                  (int)RD32(SITTER_OBJ_ADDR),
                  (int)RD32(mgr + ALG_MODE_OFS));

    mcrm_log_state("before");

    mcrm_step_log("vcodec_on ref=%x\n", (int)RD32(VCODEC_REFCOUNT_ADDR));
    ((vcodec_start_t)(VCODEC_FN_START | 1u))(0, 1, 0);
    mcrm_vcodec_on = 1;
    {
        uint32_t sit_obj = RD32(SITTER_OBJ_ADDR);
        uint32_t sit_ver = sit_obj ? RD32(SITTER_VER_MMIO) : 0u;
        mcrm_step_log("vcodec_ok ref=%x obj=%x ver=%x\n",
                      (int)RD32(VCODEC_REFCOUNT_ADDR), (int)sit_obj, (int)sit_ver);
    }

    mcrm_step_log("errcb_on\n");
    ((alg_set_err_t)(ALG_FN_SET_ERR_CB | 1u))(mcrm_notify_cb, 0);
    mcrm_errcb_on = 1;

    /* event 11: algsmgrChangeMode(16) -> CRawCreate(0x2000), as in EncDrvWrapperRaw */
    mcrm_step_log("mode_16\n");
    uint32_t mrc = ((alg_chmode_t)(ALG_FN_CHANGE_MODE | 1u))(CODEC_MOVIE_CRM);
    if (mrc & 1u)
    {
        mcrm_step_log("mode_16 refused rc=%x\n", (int)mrc);
        mcrm_error = "algsmgrChangeMode refused";
        movie_crm_crx_stop();
        return -1;
    }
    for (int i = 0; i < 50 && RD32(mgr + ALG_MODE_OFS) != 0x2000u; i++)
        msleep(10);
    {
        uint32_t cur_mode = RD32(mgr + ALG_MODE_OFS);
        uint32_t drv = RD32(ENC_DRIVER_GLOBAL);
        uint32_t ws_base = drv ? RD32(drv + 8) : 0u;
        uint32_t ws_sz = drv ? RD32(drv + 12) : 0u;
        mcrm_step_log("mode_16_done mode=%x drv=%x ws=%x:%x notify=%d\n",
                      (int)cur_mode, (int)drv, (int)ws_base, (int)ws_sz, mcrm_notify_cnt);
        if (cur_mode != 0x2000u)
        {
            /* the event is still queued: the mode could change after we switched the codec off */
            mcrm_wedged = 1;
            mcrm_error = "algsmgr did not enter 0x2000";
            movie_crm_crx_stop();
            return -1;
        }
        mcrm_mode_on = 1;
    }

    mcrm_log_state("movie mode");
    if (!mcrm_give_buffer(mgr, w * h))
    {
        mcrm_step_log("no buffer: %s\n", mcrm_error);
        mcrm_log_state("no buffer");
        movie_crm_crx_stop();
        return -1;
    }

    mcrm_w = w;
    mcrm_h = h;
    mcrm_bpp = bpp;
    mcrm_line_px = line_px;
    mcrm_bitrate_mbps = bitrate_mbps;
    mcrm_fps_x100 = fps100;
    mcrm_stat.bitrate_mbps = bitrate_mbps;
    mcrm_stat.fps_x100 = fps100;
    mcrm_handle = 0;
    mcrm_error = "none";

    mcrm_flag_addr = flag_addr;
    mcrm_flag_old  = flag;
    mcrm_header_addr = header_addr;
    mcrm_header_old  = header_size;
    RD32(flag_addr) = 0;
    RD32(header_addr) = 0;
    mcrm_started = 1;
    mcrm_step_log("ready\n");
    return 0;
}

void movie_crm_crx_stop(void)
{
    if (!mcrm_started && !mcrm_vcodec_on && !mcrm_errcb_on && !mcrm_mode_on && !mcrm_wm0) return;

    int idle = 1;
    if (mcrm_started)
    {
        mcrm_started = 0;
        movie_crm_crx_release();
        if (mcrm_issued)
        {
            msleep(100);
            movie_crm_crx_release();
            mcrm_free_orphans();
            idle = mcrm_wait_free();
        }
    }

    /* A frame that never came back: algsmgr waits for something, and event 10 would then
     * wait for algsmgr without a timeout (0xE0A2D912) and hang this task too. */
    if (mcrm_timed_out)
    {
        for (int i = 0; i < MCRM_LATE_WAIT_MS / 10 && !mcrm_orphan[0]; i++)
            msleep(10);
        if (mcrm_orphan[0])
        {
            mcrm_free_orphans();
            idle = mcrm_wait_free();
        }
        else
        {
            idle = 0;
        }
        mcrm_timed_out = 0;
    }
    if (!idle) mcrm_wedged = 1;
    if (mcrm_wedged)
    {
        if (!mcrm_vcodec_on) return;    /* already reported */
        mcrm_vcodec_on = 0;             /* it stays on, but it is not ours to switch off any more */
        mcrm_log_state("stuck");
        mcrm_step_log("stuck: movie mode, vcodec and workmem stay on until power off\n");
        NotifyBox(10000, "Movie CRM encoder stuck\nRemove the battery");
        return;
    }

    mcrm_step_log("stop issued=%d idle=%d mode=%d vcodec=%d notify=%d\n",
                  mcrm_issued, idle, mcrm_mode_on, mcrm_vcodec_on, mcrm_notify_cnt);

    uint32_t mgr = RD32(ALG_MGR_GLOBAL);
    int need_ev10 = (mcrm_mode_on || mcrm_issued || (mgr && RD32(mgr + ALG_MODE_OFS) == 0x2000u));
    if (need_ev10)
    {
        /* Event 10: algsmgrChangeMode(mgr, 0) (0x2000->0x1001), then it removes the buffer
         * and frees [mgr+0x2A4]. Only when idle: state 2 asserts at 0xE05E3A64. */
        mcrm_step_log("stop_ev10\n");
        if (mgr && mcrm_wm0 && RD32(mgr + ALG_WORKMEM_OFS) == (uint32_t)(uintptr_t)mcrm_fake_wm)
            RD32(mgr + ALG_WORKMEM_OFS) = (uint32_t)(uintptr_t)mcrm_wm0;
        ((uint32_t (*)(void))(ALG_FN_END_MOVIE | 1u))();
        for (int i = 0; mgr && i < 20 && (RD32(mgr + ALG_WORKMEM_OFS) || RD32(mgr + ALG_MODE_OFS) == 0x2000u); i++)
            msleep(10);
        mcrm_mode_on = 0;
        mcrm_step_log("stop_ev10_done mode=%x wm=%x\n",
                      mgr ? (int)RD32(mgr + ALG_MODE_OFS) : 0,
                      mgr ? (int)RD32(mgr + ALG_WORKMEM_OFS) : 0);
        if (mgr && RD32(mgr + ALG_WORKMEM_OFS))
        {
            mcrm_wedged = 1;        /* Canon still holds the buffer: don't switch the codec off */
            mcrm_vcodec_on = 0;
            mcrm_log_state("not freed");
            NotifyBox(10000, "Movie CRM memory not freed\nRemove the battery");
            return;
        }
        mcrm_wm0 = 0;
        if (mcrm_wm1)
        {
            WorkMem_Free(mcrm_wm1, 0, 0);
            mcrm_wm1 = 0;
        }
    }
    else if (!mcrm_issued && mcrm_flag_addr)
    {
        RD32(mcrm_flag_addr) = mcrm_flag_old;
        RD32(mcrm_header_addr) = mcrm_header_old;
    }

    if (mcrm_errcb_on)
    {
        ((uint32_t (*)(void))(ALG_FN_CLR_ERR_CB | 1u))();
        mcrm_errcb_on = 0;
    }

    if (mcrm_vcodec_on)
    {
        mcrm_step_log("vcodec_off ref=%x\n", (int)RD32(VCODEC_REFCOUNT_ADDR));
        ((vcodec_stop_t)(VCODEC_FN_STOP | 1u))(0);
        mcrm_vcodec_on = 0;
        mcrm_step_log("vcodec_off_done ref=%x\n", (int)RD32(VCODEC_REFCOUNT_ADDR));
    }

    mcrm_issued = 0;        /* a second stop must not send event 10 again */
    mcrm_flag_addr = 0;
    mcrm_bitrate_mbps = mcrm_fps_x100 = 0;
    mcrm_step_log("stop_done\n");
}

/* ---- encode -------------------------------------------------------------- */

static uint64_t mcrm_to_ibus(uint64_t v)
{
    uint64_t ibus = (v >> 32) ? v : cpu_to_ibus((const void *)(uintptr_t)(uint32_t)v);
    uint32_t ch = IBUS_DRAM_CH(ibus);
    return (ch >= 1 && ch <= 3 && IBUS_LO(ibus)) ? ibus : 0;
}

static int mcrm_read_result(struct craw_crx_frame *out)
{
    uint32_t hdr = 0, hs = 0, n = 0;
    uint64_t *addrs = 0;
    uint32_t *sizes = 0;

    memset(out, 0, sizeof(*out));

    if (((alg_hdr_t)(ALG_FN_HDR | 1u))(mcrm_handle, &hdr, &hs) != 0 ||
        ((alg_ring_t)(ALG_FN_RING | 1u))(mcrm_handle, &n, &addrs, &sizes) != 0)
    {
        mcrm_error = "no result list";
        return 0;
    }

    if (!hs || hs > CRAW_CRX_MAX_CMP1 || !n || n > MCRM_MAX_RING || !addrs || !sizes)
    {
        snprintf(mcrm_error_text, sizeof(mcrm_error_text), "bad result, header %d, list %d", hs, n);
        mcrm_error = mcrm_error_text;
        return 0;
    }

    out->hs = hs;
    out->hdr_ibus = mcrm_to_ibus(hdr);
    int ok = out->hdr_ibus != 0;

    for (uint32_t i = 0; i < n; i++)
    {
        if (!sizes[i]) continue;
        if (out->n == CRAW_CRX_MAX_CHUNKS || sizes[i] > MCRM_MAX_CHUNK)
        {
            snprintf(mcrm_error_text, sizeof(mcrm_error_text), "piece %d of %d has %d bytes", i, n, sizes[i]);
            mcrm_error = mcrm_error_text;
            return 0;
        }
        out->chunk_ibus[out->n] = mcrm_to_ibus(addrs[i]);
        out->chunk_size[out->n] = sizes[i];
        ok = ok && out->chunk_ibus[out->n];
        out->n++;
    }

    if (!ok || !out->n)
    {
        mcrm_error = "bad result address";
        return 0;
    }

    return 1;
}

int movie_crm_crx_stuck(void)
{
    return mcrm_wedged;
}

int movie_crm_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms)
{
    if (!mcrm_started)
    {
        mcrm_error = "not started";
        return CRAW_CRX_DEAD;
    }
    if (mcrm_timed_out)
    {
        mcrm_error = "encoder timeout";
        return CRAW_CRX_DEAD;
    }

    mcrm_free_orphans();
    if (!mcrm_wait_free())
    {
        mcrm_error = "buffer not freed";
        return CRAW_CRX_DEAD;
    }

    if (!mcrm_issued && RD32(mcrm_flag_addr) != 0)
    {
        mcrm_error = "encoder used by Canon";
        return CRAW_CRX_DEAD;
    }

    uint32_t desc[MCRM_DESC_WORDS];
    memset(desc, 0, sizeof(desc));
    desc[0]  = CODEC_MOVIE_CRM;
    desc[1]  = mcrm_w;
    desc[2]  = mcrm_h;
    desc[5]  = mcrm_bpp;
    desc[6]  = IBUS_LO(src_ibus);
    desc[7]  = IBUS_DRAM_CH(src_ibus);
    desc[8]  = mcrm_line_px;
    desc[10] = (uint32_t)mcrm_bitrate_mbps;
    desc[11] = (uint32_t)mcrm_fps_x100;

    mcrm_drain(mcrm_sem);
    mcrm_handle = 0;
    mcrm_waiting = 1;

    int first = !mcrm_issued;
    if (first)
        mcrm_step_log("enc0_call src=%x:%x w=%d h=%d lp=%d\n",
                      (int)IBUS_DRAM_CH(src_ibus), (int)IBUS_LO(src_ibus),
                      mcrm_w, mcrm_h, mcrm_line_px);

    int t0 = get_ms_clock();
    if (((alg_start_t)(ALG_FN_START | 1u))(desc, 1, mcrm_encode_cb, 0) & 1)
    {
        mcrm_waiting = 0;
        mcrm_error = "StartEncode refused";
        if (first) mcrm_step_log("enc0_refused\n");
        return CRAW_CRX_BAD_FRAME;
    }

    mcrm_issued = 1;
    if (first) mcrm_step_log("enc0_wait\n");

    if (first)
    {
        /* one line soon after the start: tells "camera froze" from "no answer" */
        if (take_semaphore(mcrm_sem, 100) != 0)
        {
            mcrm_step_log("enc0_alive %d ms\n", get_ms_clock() - t0);
            take_semaphore(mcrm_sem, MIN(timeout_ms, MCRM_FIRST_WAIT_MS));
        }
    }
    else
    {
        take_semaphore(mcrm_sem, timeout_ms);
    }
    {
        uint32_t fl = cli();
        mcrm_waiting = 0;
        sei(fl);
    }
    if (first)
        mcrm_step_log("enc0_cb h=%x notify=%d:%x:%x\n",
                      (int)mcrm_handle, mcrm_notify_cnt,
                      (int)mcrm_notify_a, (int)mcrm_notify_b);

    if (!mcrm_handle)
    {
        mcrm_timed_out = 1;
        mcrm_log_state("timeout");
        mcrm_error = "encoder timeout";
        return CRAW_CRX_DEAD;
    }

    int ms = get_ms_clock() - t0;
    if (!mcrm_read_result(out))
    {
        movie_crm_crx_release();
        return CRAW_CRX_BAD_FRAME;
    }
    mcrm_stat.cmp1_bytes = (int)out->hs;
    if (first)
        mcrm_step_log("enc0_ok hs=%d n=%d c0=%d\n",
                      (int)out->hs, out->n, (int)out->chunk_size[0]);
    else if (mcrm_stat.ok == 1)
        mcrm_step_log("enc1_ok ms=%d hs=%d n=%d c0=%d\n",
                      ms, (int)out->hs, out->n, (int)out->chunk_size[0]);

    if (mcrm_stat.ok++)
    {
        mcrm_stat.ms_max = MAX(mcrm_stat.ms_max, ms);
        mcrm_stat.ms_sum += ms;
    }
    return CRAW_CRX_OK;
}

static uint32_t mcrm_be32(const uint8_t *p)
{
    return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

int movie_crm_crx_check_cmp1(const uint8_t *cmp1, uint32_t hs)
{
    return hs >= 28 && hs <= CRAW_CRX_MAX_CMP1 &&
           cmp1[0] == 0xFF && cmp1[1] == 0x10 &&
           mcrm_be32(cmp1 + 8) == (uint32_t)mcrm_w &&
           mcrm_be32(cmp1 + 12) == (uint32_t)mcrm_h &&
           cmp1[24] == mcrm_bpp;
}

int movie_crm_crx_report(char *buf, int size)
{
    if (!buf || size <= 1) return 0;
    int len = snprintf(buf, (size_t)size - 1,
                       "Movie CRM codec 16 (%d Mbps @ %d.%02dfps, CMP1 %d B); encode avg %d max %d; "
                       "encoder buffers: not freed %d, late %d, lost %d",
                       mcrm_stat.bitrate_mbps, mcrm_stat.fps_x100 / 100, mcrm_stat.fps_x100 % 100,
                       mcrm_stat.cmp1_bytes,
                       mcrm_stat.ms_sum / MAX(mcrm_stat.ok - 1, 1), mcrm_stat.ms_max,
                       mcrm_stat.free_timeouts, mcrm_stat.orphans, mcrm_stat.orphans_lost);
    if (len < 0) return 0;
    if (len > size - 2) len = size - 2;
    if (mcrm_notify_cnt > 0 && len < size - 2)
    {
        int n = snprintf(buf + len, (size_t)(size - 1 - len), "; notifications %d", mcrm_notify_cnt);
        if (n > 0) len = MIN(len + n, size - 2);
    }
    if (len < size - 1) buf[len++] = '\n';
    buf[len] = '\0';
    return len;
}
