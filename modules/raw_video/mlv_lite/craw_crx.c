/** C-RAW encoder stage — see craw_crx.h and analysis/R8_CRAW_INTO_MLVLITE_PLAN.md.
 *
 * Every ROM address below was read out of gang100.bin by disassembly (plan §3/§3b/§3c/§3f):
 *
 *   ALGSMGR_StartEncode   0xE0A2D0EC  validates MEM(0x12938)!=0 and n<=3, copies n*0x58
 *                                     bytes of descriptor, sets req[0x50]=190 for desc
 *                                     types 0..12 and posts EVENT 2 to the queue at
 *                                     mgr+0x4. Returns with bit0 = error.
 *   GetMainHeader         0xE0A2D656  handle+0x08 -> *addr, +0x0C -> *size
 *   GetRingList           0xE0A2D59C  handle+0x18 -> *n, +0x1C -> *addrs, +0x20 -> *sizes
 *   FreeEncBuffer         0xE0A2D6A2  posts EVENT 4
 *   algsmgrEncInit        0xE088280C  reads mgr+0x1A8+4*id and SKIPS init when != 0
 *
 * The descriptor is 0x58 bytes (22 words), NOT the 11 words the EOS R fork declares,
 * because StartEncode copies n*0x58 bytes from the caller's array.
 */

#include "craw_crx.h"

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>
#include <fio-ml.h>

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

/* ---- ROM interface ------------------------------------------------------- */

#define ALG_MGR_GLOBAL      0x00012938u
#define ALG_FN_START        0xE0A2D0ECu
#define ALG_FN_HDR          0xE0A2D656u
#define ALG_FN_RING         0xE0A2D59Cu
#define ALG_FN_FREE         0xE0A2D6A2u
#define ALG_FN_FREEALL      0xE0A2D730u
#define ALG_INIT_FLAG_OFS   0x1A8u
/* Sanity bounds for what the encoder hands back (B5): a CMP1 header is small and
 * one chunk can never exceed the uncompressed frame by much. */
#define CRAW_CRX_MAX_HDR    (1024u * 1024u)
#define CRAW_CRX_MAX_CHUNK  (64u * 1024u * 1024u)

typedef uint32_t (*alg_start_t)(const void *desc, uint32_t n,
                                void (*cb)(void *, uint32_t *), void *ctx);
typedef uint32_t (*alg_hdr_t)(uint32_t h, uint32_t *addr, uint32_t *size);
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n, uint32_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h, void *cb, void *ctx);

/* ---- state --------------------------------------------------------------- */

static struct semaphore *crx_sem;
static volatile uint32_t crx_handle;
static volatile uint32_t crx_cb_count;
static volatile int      crx_started;
static uint32_t          crx_flag_addr;
static uint32_t          crx_flag_old;
static int               crx_w, crx_h, crx_bpp, crx_line;

struct crx_log_rec
{
    int      rc, ms, n;
    uint32_t hs, b0, b1, b2, total;
    uint32_t hdr_raw, c0_raw, c0_size;  /* first-frame address evidence */
    uint64_t hdr_fio, c0_fio;
};

/* Per-clip extras so one card dump answers every open question in the review:
 * geometry, source form, init-flag state and timing statistics. */
static struct
{
    int      w, h, line, bpp, enc_bpp, fps, direct;
    uint32_t mgr, flag_old, flag_final;
    uint32_t src_lo, src_hi, region;
    int      n_frames, n_ok, n_fail, n_timeout, n_takenover;
    int      ms_min, ms_max, ms_sum;
    /* first successful frame: proves or refutes the address conversion */
    int      have_first;
    uint32_t hdr_raw, c0_raw, c0_size;
    uint64_t hdr_fio, c0_fio;
} crx_meta;

static struct crx_log_rec crx_log[CRAW_CRX_LOG_MAX];
static int crx_log_n;


/* Address conversion is the ONE thing the plan still lists as unmeasured
 * (Phase-0 item #7): Canon returns IBus addresses such as 0xBB990000, while
 * FIO_WriteFileIBus wants ((u64)dram_ch << 32) | physical. EOS R's buffers live
 * on DRAM Ch2. Until the hardware probe confirms the channel for R8's encoder
 * output, this derives it from the address the same way the RAW LiveView state
 * documents it (consts.h: "region (0xa0) holds the DRAM channel (0x22 = Ch2)"),
 * and logs every address it sees so a wrong guess is visible in the log rather
 * than silently corrupting the stream.
 */
#define CRX_DEFAULT_DRAM_CH 2

static uint64_t crx_ibus_to_fio(uint32_t a)
{
    /* bit31 set = Canon IBus-space address (0x8....-0xF....); strip it and tag
     * the DRAM channel. A page-aligned physical address is what FIO wants. */
    uint32_t phys = a & 0x7FFFFFFFu;
    return ((uint64_t)CRX_DEFAULT_DRAM_CH << 32) | phys;
}

/* ---- completion callback (runs in the algsmgr task) ---------------------- */

static void crx_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    crx_cb_count = crx_cb_count + 1;
    crx_handle = handles ? handles[0] : 0;
    if (crx_sem) give_semaphore(crx_sem);
}

/* ---- public API ---------------------------------------------------------- */

int craw_crx_manager_ok(void)
{
    return RD32(ALG_MGR_GLOBAL) ? 1 : 0;
}

int craw_crx_start(int w, int h, int bpp, int line)
{
    uint32_t mgr;

    if (crx_started) return 0;
    if (w <= 0 || h <= 0 || bpp <= 0 || line <= 0) return -1;

    mgr = RD32(ALG_MGR_GLOBAL);
    if (!mgr) return -2;                       /* algsmgr not up in this mode */

    /* The encoder-init flag must look like a boolean before we touch it
     * (algsmgrEncInit does `cmp r0,#0 / bne done`). Anything else means we have
     * the wrong offset for this mode - refuse rather than poke a live field. */
    crx_flag_addr = mgr + ALG_INIT_FLAG_OFS;
    crx_flag_old  = RD32(crx_flag_addr);
    if (crx_flag_old != 0u && crx_flag_old != 1u) return -3;

    if (!crx_sem)
        crx_sem = create_named_semaphore("crx_enc", SEM_CREATE_LOCKED);
    if (!crx_sem) return -4;
    while (take_semaphore_now(crx_sem) == 0) { }   /* drain stale */

    crx_w = w; crx_h = h; crx_bpp = bpp; crx_line = line;
    crx_handle = 0;
    crx_cb_count = 0;
    crx_log_n = 0;

    /* clear the flag so Canon re-inits the encoder from OUR descriptor */
    RD32(crx_flag_addr) = 0u;
    crx_started = 1;
    return 0;
}

void craw_crx_stop(void)
{
    if (!crx_started) return;
    crx_started = 0;
    crx_handle = 0;
    /* Only hand it back if it is still 0 (the value we wrote). If Canon re-inited
     * the encoder during the clip the field is 1 again, and clobbering it would
     * make the next session skip initialisation (B9). */
    if (crx_flag_addr && RD32(crx_flag_addr) == 0u)
        RD32(crx_flag_addr) = crx_flag_old;
}

void craw_crx_release(uint32_t handle)
{
    if (!handle) return;
    ((alg_free_t)(ALG_FN_FREE | 1u))(handle, 0, 0);
}

int craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms,
                    uint32_t *handle_out)
{
    uint32_t desc[22];
    uint32_t rc;
    uint32_t hdr_addr = 0, hdr_size = 0, n = 0;
    uint32_t *addrs = 0, *sizes = 0;
    int i, wait_rc;

    if (!crx_started || !out || !handle_out) return -1;
    memset(out, 0, sizeof(*out));
    *handle_out = 0;

    /* algsmgr is a SHARED resource: the manager, its event queue and the 8-slot
     * buffer ring are the same ones Canon uses for movie (H.264/HEVC) and still
     * (JPEG/CR3) encoding. craw_crx_start() cleared the "encoder id 0 already
     * initialised" flag, so if it is 1 again something else called
     * algsmgrEncInit behind us - our descriptor is no longer the active
     * profile and encoding now would collide. Refuse instead of corrupting. */
    if (crx_flag_addr && RD32(crx_flag_addr) != 0u)
        return -6;                     /* encoder taken over by Canon */

    /* descriptor: 0x58 bytes, only the fields we can justify are set */
    memset(desc, 0, sizeof(desc));
    desc[0] = 0;                       /* type 0 = lossless CR3            */
    desc[1] = (uint32_t)crx_w;
    desc[2] = (uint32_t)crx_h;
    desc[5] = (uint32_t)crx_bpp;
    desc[6] = (uint32_t)(src_ibus & 0xFFFFFFFFu);
    desc[7] = (uint32_t)crx_line;

    /* Drain before every encode: if the previous frame timed out, its callback
     * may still fire later and would otherwise leave a stale signal that makes
     * this encode look complete with a stale handle. */
    while (take_semaphore_now(crx_sem) == 0) { }
    crx_handle = 0;
    crx_cb_count = 0;

    rc = ((alg_start_t)(ALG_FN_START | 1u))(desc, 1u, crx_cb, 0);
    if (rc & 1u) return -2;            /* descriptor rejected */

    wait_rc = take_semaphore(crx_sem, timeout_ms);
    if (!crx_handle)
    {
        (void)wait_rc;
        /* No callback: the encoder still owns the buffers we just handed it.
         * The ring only has a few slots, so leaking them makes every later
         * encode fail too. Reset the whole ring (event 7) and report hard. */
        ((alg_free_t)(ALG_FN_FREEALL | 1u))(0, 0, 0);
        return -3;
    }

    rc = ((alg_hdr_t)(ALG_FN_HDR | 1u))(crx_handle, &hdr_addr, &hdr_size);
    if (rc != 0u) { goto fail; }

    rc = ((alg_ring_t)(ALG_FN_RING | 1u))(crx_handle, &n, &addrs, &sizes);
    if (rc != 0u || !n || !addrs || !sizes) { goto fail; }
    if (n > CRAW_CRX_MAX_CHUNKS)
    {
        /* Silently dropping chunks would produce a CRXV header that looks valid
         * but is missing data. Refuse instead. */
        goto fail;
    }
    if (!hdr_size || hdr_size > CRAW_CRX_MAX_HDR) goto fail;

    out->n  = (int)n;
    out->hs = hdr_size;
    out->hdr_raw = hdr_addr;
    out->hdr_fio = crx_ibus_to_fio(hdr_addr);
    for (i = 0; i < (int)n; i++)
    {
        if (!sizes[i] || sizes[i] > CRAW_CRX_MAX_CHUNK) goto fail;
        out->chunk_raw[i]  = addrs[i];
        out->chunk_fio[i]  = crx_ibus_to_fio(addrs[i]);
        out->chunk_size[i] = sizes[i];
    }

    /* Do NOT free here: FreeEncBuffer is asynchronous, so freeing now would let
     * algsmgr reuse the buffer while the caller is still streaming it (B1).
     * The caller releases it after the writes. */
    *handle_out = crx_handle;
    crx_handle = 0;
    return 0;

fail:
    craw_crx_release(crx_handle);
    crx_handle = 0;
    return -4;
}

/* ---- data collection ---------------------------------------------------- */

void craw_crx_note_result(int rc, int ms, uint32_t hs, int n,
                          uint32_t b0, uint32_t b1, uint32_t b2, uint32_t total)
{
    if (crx_log_n >= CRAW_CRX_LOG_MAX) return;
    crx_log[crx_log_n].rc = rc;
    crx_log[crx_log_n].ms = ms;
    crx_log[crx_log_n].hs = hs;
    crx_log[crx_log_n].n  = n;
    crx_log[crx_log_n].b0 = b0;
    crx_log[crx_log_n].b1 = b1;
    crx_log[crx_log_n].b2 = b2;
    crx_log[crx_log_n].total = total;
    crx_log_n++;

    crx_meta.n_frames++;
    if (rc == 0)
    {
        crx_meta.n_ok++;
        if (ms > 0)
        {
            if (!crx_meta.ms_min || ms < crx_meta.ms_min) crx_meta.ms_min = ms;
            if (ms > crx_meta.ms_max) crx_meta.ms_max = ms;
            crx_meta.ms_sum += ms;
        }
    }
    else if (rc == -3) crx_meta.n_timeout++;
    else if (rc == -6) crx_meta.n_takenover++;
    else crx_meta.n_fail++;
}

/* Called by mlv_lite after the first successful encode of a clip. */
void craw_crx_note_addrs(uint32_t hdr_raw, uint64_t hdr_fio,
                         uint32_t c0_raw, uint64_t c0_fio, uint32_t c0_size)
{
    if (crx_meta.have_first) return;
    crx_meta.have_first = 1;
    crx_meta.hdr_raw = hdr_raw; crx_meta.hdr_fio = hdr_fio;
    crx_meta.c0_raw = c0_raw;   crx_meta.c0_fio = c0_fio;
    crx_meta.c0_size = c0_size;
}

/* Called by mlv_lite once per clip, before the first frame. */
void craw_crx_note_clip(int w, int h, int line, int bpp, int enc_bpp, int fps,
                        int direct, uint32_t src_lo, uint32_t src_hi, uint32_t region)
{
    memset(&crx_meta, 0, sizeof(crx_meta));
    crx_meta.w = w; crx_meta.h = h; crx_meta.line = line;
    crx_meta.bpp = bpp; crx_meta.enc_bpp = enc_bpp; crx_meta.fps = fps;
    crx_meta.direct = direct;
    crx_meta.src_lo = src_lo; crx_meta.src_hi = src_hi; crx_meta.region = region;
    crx_meta.mgr = RD32(ALG_MGR_GLOBAL);
}

void craw_crx_log_flush(const char *path)
{
    FILE *f;
    char line[220];
    int i, len;

    /* Same pattern as the other R8 probes: build in RAM, one FIO write, close.
     * ML's stdio has no usable fprintf-on-FIO path. */
    f = FIO_CreateFile(path);
    if (!f) return;

    len = snprintf(line, sizeof(line), "CRAW_TEST 3\n");
    FIO_WriteFile(f, line, len);

    /* --- what was attempted (answers: did it even reach the encoder?) --- */
    len = snprintf(line, sizeof(line),
                   "clip w=%d h=%d line=%d bpp=%d enc_bpp=%d fps=%d.%03d direct=%d\n",
                   crx_meta.w, crx_meta.h, crx_meta.line, crx_meta.bpp,
                   crx_meta.enc_bpp, crx_meta.fps / 1000, crx_meta.fps % 1000,
                   crx_meta.direct);
    FIO_WriteFile(f, line, len);

    /* --- manager / init flag (answers: is algsmgr alive and did our clear work) --- */
    len = snprintf(line, sizeof(line),
                   "mgr=0x%08X flag_old=%u flag_final=%u\n",
                   (unsigned)crx_meta.mgr, (unsigned)crx_meta.flag_old,
                   (unsigned)(crx_flag_addr ? RD32(crx_flag_addr) : 0));
    FIO_WriteFile(f, line, len);

    /* --- source address form (answers: DRAM3 slot vs Canon RAW LV, unknown #2) --- */
    len = snprintf(line, sizeof(line),
                   "source lo=0x%08X hi=0x%08X region=0x%02X\n",
                   (unsigned)crx_meta.src_lo, (unsigned)crx_meta.src_hi,
                   (unsigned)crx_meta.region);
    FIO_WriteFile(f, line, len);

    /* --- outcome histogram (answers: usable at all? timeout? taken over?) --- */
    len = snprintf(line, sizeof(line),
                   "frames total=%d ok=%d fail=%d timeout=%d takenover=%d\n",
                   crx_meta.n_frames, crx_meta.n_ok, crx_meta.n_fail,
                   crx_meta.n_timeout, crx_meta.n_takenover);
    FIO_WriteFile(f, line, len);

    len = snprintf(line, sizeof(line),
                   "encode_ms min=%d max=%d avg=%d (frame budget at this fps: %d ms)\n",
                   crx_meta.ms_min, crx_meta.ms_max,
                   crx_meta.n_ok ? crx_meta.ms_sum / crx_meta.n_ok : 0,
                   crx_meta.fps ? 1000000 / crx_meta.fps : 0);
    FIO_WriteFile(f, line, len);

    /* --- first successful frame: the address conversion evidence --- */
    if (crx_meta.have_first)
    {
        len = snprintf(line, sizeof(line),
                       "first_hdr raw=0x%08X fio=0x%08X%08X\n",
                       (unsigned)crx_meta.hdr_raw,
                       (unsigned)(crx_meta.hdr_fio >> 32),
                       (unsigned)(uint32_t)crx_meta.hdr_fio);
        FIO_WriteFile(f, line, len);
        len = snprintf(line, sizeof(line),
                       "first_chunk0 raw=0x%08X fio=0x%08X%08X size=%u\n",
                       (unsigned)crx_meta.c0_raw,
                       (unsigned)(crx_meta.c0_fio >> 32),
                       (unsigned)(uint32_t)crx_meta.c0_fio,
                       (unsigned)crx_meta.c0_size);
        FIO_WriteFile(f, line, len);
    }

    /* --- per frame (bounded) --- */
    len = snprintf(line, sizeof(line), "per_frame %d\n", crx_log_n);
    FIO_WriteFile(f, line, len);
    for (i = 0; i < crx_log_n; i++)
    {
        len = snprintf(line, sizeof(line),
                       "frame %d rc=%d ms=%d hs=%u n=%d chunk=%u,%u,%u total=%u\n",
                       i, crx_log[i].rc, crx_log[i].ms, (unsigned)crx_log[i].hs,
                       crx_log[i].n,
                       (unsigned)crx_log[i].b0, (unsigned)crx_log[i].b1,
                       (unsigned)crx_log[i].b2, (unsigned)crx_log[i].total);
        FIO_WriteFile(f, line, len);
    }

    FIO_CloseFile(f);
}

int craw_crx_pack_header(const struct craw_crx_frame *f, uint8_t *dst)
{
    int i;

    if (!f || !dst) return -1;
    memset(dst, 0, CRAW_CRX_HDR_SIZE);

    dst[0] = 'C'; dst[1] = 'R'; dst[2] = 'X'; dst[3] = 'V';
    memcpy(dst + 4, &(uint32_t){CRAW_CRX_VER}, 4);
    memcpy(dst + 8, &f->n, 4);
    memcpy(dst + 12, &f->hs, 4);
    for (i = 0; i < f->n && i < CRAW_CRX_MAX_CHUNKS; i++)
        memcpy(dst + 32 + 4 * i, &f->chunk_size[i], 4);
    return CRAW_CRX_HDR_SIZE;
}
