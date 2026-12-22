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
 *   FreeEncBuffer         0xE0A2D6A2  posts EVENT 4 and calls cb(ctx,0,0) from the
 *                                     algsmgr task just before unlinking the node
 *   algsmgrEncInit        0xE088280C  reads mgr+0x1A8+4*id and SKIPS init when != 0.
 *                                     The id is NOT always 0: it is derived from the
 *                                     descriptor type by the table in
 *                                     analysis/CRX_DESC_R8_LAYOUT.md section 9
 *                                     (0..0xF -> 0,1,2,3,8,0xA,0xB,0xC,0xD,0x12,
 *                                     0x13,0x14,0x15,0x16,0x17,0x18; >0xF asserts).
 *
 * The descriptor is 0x58 bytes (22 words), NOT the 11 words the EOS R fork declares,
 * because StartEncode copies n*0x58 bytes from the caller's array.
 *
 * Release: R8 has NO scalar equivalent of the EOS R result counter. The
 * "handed out but not yet freed" set is a circular list whose sentinel is at
 * mgr+0x120 (head.next) / mgr+0x124 (tail.prev); FreeEncBuffer's event-4 handler
 * unlinks the node there (analysis/CRX_MGR_R8_FIELDS.md sections 1, 3 and 7).
 * craw_crx_release() waits for the free callback via crx_free_sem and then for
 * our handle's node to leave that list (not the whole list: it is shared), both bounded.
 */

#include "craw_crx.h"

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>
#include <fio-ml.h>

/* Module builds compile with -DMODULE, so config-defines.h does not pull in
 * platform/R8.150/internals.h and CONFIG_DIGIC_X is not defined; ibus.h gates
 * its whole body on it. R8 1.5.0 is DIGIC X, so enable it here (this file
 * includes no header after ibus.h that could be affected). */
#ifndef CONFIG_DIGIC_X
#define CONFIG_DIGIC_X
#endif
#include "ibus.h"   /* cpu_to_ibus(): Canon MemifWindow conversion, header-only */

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
/* GetRingList: addresses are 8-byte entries (stride 8), sizes are 4-byte
 * (analysis/CRX_OUTPUT_ADDR_R8.md section 3.2). */
typedef uint32_t (*alg_ring_t)(uint32_t h, uint32_t *n,
                               uint64_t **addrs, uint32_t **sizes);
typedef uint32_t (*alg_free_t)(uint32_t h,
                               void (*cb)(void *, uint32_t, uint32_t), void *ctx);

/* ---- state --------------------------------------------------------------- */

static struct semaphore *crx_sem;
static struct semaphore *crx_free_sem;
static volatile uint32_t crx_handle;
static volatile uint32_t crx_cb_count;
static volatile int      crx_started;
static volatile int      crx_waiting;     /* an encode is waiting for its callback */
/* A callback that arrives after its encode already timed out still owns a
 * result handle. Nobody is waiting for it, so stash it here and free it on the
 * next encode (or in stop) instead of leaking it in algsmgr's result list. */
/* Late callbacks (a frame that timed out and finished afterwards) still own a
 * result handle each. One slot silently dropped the second one and leaked it in
 * algsmgr's result list, which can leave Canon without buffers. */
#define CRX_ORPHAN_MAX 4
static volatile uint32_t crx_orphan[CRX_ORPHAN_MAX];
static volatile int      crx_orphan_n;
/* 1 once StartEncode has queued our first job this clip. From then on the init
 * flag is legitimately 1: algsmgrEncInit sets mgr[0x1A8+4*id] = 1 itself
 * (0xE088293E, r7 = 1 from 0xE088285E) after configuring from OUR descriptor. */
static int               crx_issued;
static uint32_t          crx_flag_addr;
static uint32_t          crx_flag_old;
static int               crx_w, crx_h, crx_src_bpp, crx_enc_bpp, crx_line;
static int               crx_enc_bpp_want = 14;   /* knob value, logged only */
static int               crx_crop_x = -1, crx_crop_y = -1;  /* real crop from raw_capture_info */

void craw_crx_set_crop(int x, int y)
{
    crx_crop_x = x;
    crx_crop_y = y;
}

/* Sweep knobs, defined by CONFIG_INT in mlv_lite.c, declared here so the encode
 * and release paths can read them without a second definition. */
extern int crx_desc_type;
extern int crx_desc_word4;
extern int crx_desc_word8;
extern int crx_desc_word9;
extern int crx_skip_x, crx_skip_y;
extern int crx_ndesc;
extern int crx_desc_w, crx_desc_h, crx_release_ms;
extern int crx_free_wait;

/* 1 = the encoder stopped answering; the clip must end instead of retrying. */
static int crx_hard_error = 0;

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
    /* FreeEncBuffer wait (analysis/CRX_MGR_R8_FIELDS.md section 7) */
    int      free_wait_seen;
    int      free_ms_min, free_ms_max;
    int      n_free_timeout;
    int      n_orphan;                       /* late handles freed after a timeout */
    int      n_orphan_lost;                  /* >0 means algsmgr may be leaking */
    uint32_t to_head, to_tail, to_busy2b8;  /* first timeout snapshot */
    /* raw result-handle words: GetMainHeader reads +8/+12, GetRingList reads
     * +24/+28/+32, so a dump of 16 words shows exactly what the encoder
     * returned when the getters succeed but report size 0 / n 0. */
    int      have_handle;
    uint32_t handle_words[16];
    uint32_t raw_hdr_addr, raw_hdr_size, raw_ring_n;
    int      n_chunk_empty;                  /* ring slots with size 0 (skipped) */
    int      n_chunk_kept;                   /* entries actually streamed        */
    int      n_chunk_badaddr;                /* slots with size>0 but addr 0     */
    /* Raw GetRingList contents of the first frame, one line per slot, so the log
     * shows which ring entries carry data and which are placeholders. */
    int      n_ring_log;
    uint32_t ring_lo[CRAW_CRX_MAX_CHUNKS], ring_hi[CRAW_CRX_MAX_CHUNKS];
    uint32_t ring_sz[CRAW_CRX_MAX_CHUNKS];
    /* Converted forms of the first frame: hdr_fio then one line per chunk, so the
     * log shows which converted address the sanity check rejected (the previous
     * run printed bad_addr=0, which means the rejected value itself was 0). */
    uint64_t fio_hdr;
    int      fio_n;
    uint64_t fio_chunk[CRAW_CRX_MAX_CHUNKS];
    uint32_t fio_sz[CRAW_CRX_MAX_CHUNKS];
    /* first descriptor we sent in this clip, for the log */
    int      have_desc0;
    uint32_t desc0[22];
    /* first successful frame: proves or refutes the address conversion */
    int      have_first;
    uint32_t hdr_raw, c0_raw, c0_hi, c0_size;
    uint64_t hdr_fio, c0_fio;
    /* Address sanity guard (-7): first converted address that would make
     * FIO_WriteFileIBus target an invalid channel/window. have_bad_addr tells
     * 0x0000000000000000 apart from "not set". */
    uint64_t bad_addr;
    int      have_bad_addr;
} crx_meta;

static struct crx_log_rec crx_log[CRAW_CRX_LOG_MAX];
static int crx_log_n;

/* ---- hang-locating breadcrumbs ------------------------------------------ */
/* Last stage reached by the recording task. Volatile because a hard hang can
 * leave this in RAM and a late reader/dump should see the latest value. */
static volatile int crx_stage;
static volatile int crx_stage_arg;
/* Completed frames in this clip. It is still 0 for the whole of frame 0
 * (including its release), so craw_crx_breadcrumb() writes only then. The
 * increment happens at the start of the NEXT encode, after stage 37 was seen. */
static int crx_frames;
static int crx_frame_done_pending;
/* Last successfully encoded frame, copied before craw_crx_encode() returns 0,
 * so the breadcrumb can show the addresses of the frame being written. */
static struct craw_crx_frame crx_last;

void craw_crx_set_stage(int s)
{
    crx_stage = s;
    if (s == 37) crx_frame_done_pending = 1;
}

void craw_crx_set_stage_arg(int a)
{
    crx_stage_arg = a;
}

/* Rewrite ML/LOGS/CRAW_STG.LOG with ONE line describing where the recording
 * task is. Written for every stage of frame 0, then once per BREADCRUMB_EVERY
 * frames, so a hang at frame 200 still leaves its last stage on the card
 * instead of frame 0's. Cost: one small write per 100 frames (~0.4 % of the
 * per-frame bytes actually going to the card). */
#define BREADCRUMB_EVERY 100
void craw_crx_breadcrumb(const char *tag)
{
    FILE *f;
    char line[256];
    int len;
    uint64_t c0_fio = crx_last.n > 0 ? crx_last.chunk_fio[0] : 0;

    if (crx_frames > 0 && (crx_frames % BREADCRUMB_EVERY) != 0) return;

    f = FIO_CreateFile("ML/LOGS/CRAW_STG.LOG");
    if (!f) return;

    len = snprintf(line, sizeof(line),
                   "stage=%d arg=%d tag=%s frames=%d hdr_raw=0x%08X "
                   "hdr_fio=0x%08X%08X c0_raw=0x%08X c0_hi=0x%08X "
                   "c0_fio=0x%08X%08X c0_size=%d n=%d\n",
                   (int)crx_stage, (int)crx_stage_arg, tag ? tag : "-",
                   crx_frames,
                   (unsigned)crx_last.hdr_raw,
                   (unsigned)(crx_last.hdr_fio >> 32),
                   (unsigned)(uint32_t)crx_last.hdr_fio,
                   (unsigned)crx_last.chunk_raw[0],
                   (unsigned)crx_last.chunk_hi[0],
                   (unsigned)(c0_fio >> 32),
                   (unsigned)(uint32_t)c0_fio,
                   (int)crx_last.chunk_size[0],
                   crx_last.n);
    if (len > 0) FIO_WriteFile(f, line, len);
    FIO_CloseFile(f);
}

/* ---- latched source address ------------------------------------------------
 *
 * With craw.direct the encoder reads Canon's LiveView surface, and +0x88 is
 * rewritten by Canon every frame. Reading it inside the writer task would encode
 * "whatever frame is current when the writer gets there" (finding P1): if the
 * writer lags, one frame is encoded twice and another never. The LiveView task
 * therefore latches the address when it queues a frame; the writer pops the
 * oldest entry so frame N is encoded from frame N's surface.
 *
 * Single producer (LiveView task) / single consumer (writer task); head and tail
 * are volatile indices into a power-of-two ring, so no lock is needed.
 */
#define CRX_SRC_FIFO 64
static volatile uint64_t crx_src_ring[CRX_SRC_FIFO];
static volatile int      crx_src_head;
static volatile int      crx_src_tail;
static volatile int      crx_src_overflow;
static volatile int      crx_src_stale;      /* frames encoded from the live addr */

/* Modules build with -march=armv5te (ARM mode), where the ARMv7 `dmb` mnemonic
 * is rejected by the assembler. CP15 Data Memory Barrier (mcr p15,0,r0,c7,c10,5)
 * assembles cleanly under armv5te and executes as DMB on DIGIC X (ARMv7-A). */
static inline void crx_dmb(void)
{
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" :: "r"(zero) : "memory");
}

void craw_crx_latch_src(uint64_t ibus)
{
    int next = (crx_src_tail + 1) & (CRX_SRC_FIFO - 1);

    if (next == crx_src_head) { crx_src_overflow++; return; }   /* full: drop */
    crx_src_ring[crx_src_tail] = ibus;
    crx_dmb();
    crx_src_tail = next;
}

/* Oldest latched address, or 0 when the ring is empty. */
static uint64_t crx_take_src(void)
{
    uint64_t v;

    if (crx_src_head == crx_src_tail) return 0;
    crx_dmb();
    v = crx_src_ring[crx_src_head];
    crx_dmb();
    crx_src_head = (crx_src_head + 1) & (CRX_SRC_FIFO - 1);
    return v;
}

/* Source address for the frame about to be encoded: the latched one when the
 * LiveView task queued a matching frame, otherwise the live register (and counted
 * as stale). */
uint64_t craw_crx_take_src_or_live(uint64_t live)
{
    uint64_t v = crx_take_src();

    if (v) return v;
    crx_src_stale++;
    return live;
}

uint64_t craw_crx_src_counters(int *stale, int *overflow)
{
    if (stale) *stale = crx_src_stale;
    if (overflow) *overflow = crx_src_overflow;
    return 0;
}

void craw_crx_reset_src(void)
{
    crx_dmb();
    crx_src_head = crx_src_tail = 0;
    crx_dmb();
}

/* ---- manager state + liveness watchdog ------------------------------------
 *
 * The clip that hung did so INSIDE Canon's StartEncode (breadcrumb stuck at
 * stage 21, no CRAW_TEST.LOG, no RAWREC.LOG), which is what "algsmgr's task
 * waits forever for its output memory" looks like. The EOS R port monitors the
 * manager with cx_mgr_log(): "prohibit", allocation counts and buffers held.
 * Those field offsets are DIGIC 8 values, so on R8 we dump a block of the
 * manager verbatim (read-only) right before the first StartEncode of a clip and
 * compare it against a dump taken while Canon itself encodes a C-RAW still.
 *
 * The heartbeat answers a different question: was the whole system frozen, or
 * only the recording task blocked in the call? It is driven by CBR_SECONDS_CLOCK
 * (mlv_lite), so it keeps ticking only while the system still runs.
 */
#define CRX_MGR_DUMP_WORDS 256          /* mgr+0x000 .. +0x3FC */
#define CRX_HB_MAX_LINES   24
static char crx_hb_buf[CRX_HB_MAX_LINES * 40];
static int  crx_hb_len;

void craw_crx_dump_mgr(const char *tag, const uint32_t *desc, int nwords)
{
    FILE *f;
    char line[256];
    uint32_t m = RD32(ALG_MGR_GLOBAL);
    int base, i, len;

    f = FIO_CreateFile("ML/LOGS/CRXMGR.LOG");
    if (!f) return;

    len = snprintf(line, sizeof(line),
                   "mgr=%08X tag=%s stage=%d frames=%d surf=%08X region=%08X\n",
                   (unsigned)m, tag ? tag : "-", (int)crx_stage, crx_frames,
                   (unsigned)RD32(0x00016078u + 0x58u), (unsigned)RD32(0xD24302A0u));
    FIO_WriteFile(f, line, len);

    /* The descriptor we are about to hand to Canon: without it a hang leaves no
     * record of the source address (desc[6]/[7]) that the encoder will DMA. */
    if (desc && nwords > 0)
    {
        len = snprintf(line, sizeof(line), "desc");
        for (i = 0; i < nwords && i < 22; i++)
            len += snprintf(line + len, sizeof(line) - (size_t)len, " %08X",
                            (unsigned)desc[i]);
        len += snprintf(line + len, sizeof(line) - (size_t)len, "\n");
        FIO_WriteFile(f, line, len);
        len = snprintf(line, sizeof(line),
                       "  type=%d w=%d h=%d bpp=%d src_lo=%08X src_hi=%08X line=%d\n",
                       (int)desc[0], (int)desc[1], (int)desc[2], (int)desc[5],
                       (unsigned)desc[6], (unsigned)desc[7], (int)desc[8]);
        FIO_WriteFile(f, line, len);
    }
    if (!m) { FIO_CloseFile(f); return; }

    /* 16 words (0x40 bytes) per line, so 16 lines cover mgr+0x000..0x3FC with no
     * overlap. (An earlier version stepped 0x10 while printing 0x40, which made
     * every line overlap the next and stopped the dump at +0x0FF.) */
    for (base = 0; base < (int)CRX_MGR_DUMP_WORDS * 4; base += 0x40)
    {
        len = snprintf(line, sizeof(line), "+%03X:", base);
        for (i = 0; i < 16; i++)
            len += snprintf(line + len, sizeof(line) - (size_t)len, " %08X",
                            (unsigned)RD32(m + (uint32_t)base + (uint32_t)i * 4u));
        len += snprintf(line + len, sizeof(line) - (size_t)len, "\n");
        FIO_WriteFile(f, line, len);
    }
    FIO_CloseFile(f);
}

/* Called from CBR_SECONDS_CLOCK while a CRX clip is live. One line per second,
 * bounded to CRX_HB_MAX_LINES so a stuck clip cannot fill the card. */
void craw_crx_heartbeat(void)
{
    FILE *f;
    int n;

    if (!crx_started) return;
    if (crx_hb_len >= (int)sizeof(crx_hb_buf) - 40) return;

    n = snprintf(crx_hb_buf + crx_hb_len, sizeof(crx_hb_buf) - (size_t)crx_hb_len,
                 "hb %7d stage=%d arg=%d frames=%d\n",
                 get_ms_clock(), (int)crx_stage, (int)crx_stage_arg, crx_frames);
    if (n <= 0) return;
    /* snprintf may report the length it wanted, not what fitted */
    if (n > (int)sizeof(crx_hb_buf) - crx_hb_len - 1)
        n = (int)sizeof(crx_hb_buf) - crx_hb_len - 1;
    crx_hb_len += n;

    f = FIO_CreateFile("ML/LOGS/CRXALIVE.LOG");
    if (!f) return;
    FIO_WriteFile(f, crx_hb_buf, (size_t)crx_hb_len);
    FIO_CloseFile(f);
}

/* Free a handle whose callback arrived after its encode timed out (B2). If the
 * encoder never answered there is no orphan and this is a no-op. */
static void crx_release_orphan(void)
{
    int i;

    for (i = 0; i < CRX_ORPHAN_MAX; i++)
    {
        uint32_t h = crx_orphan[i];
        if (!h) continue;
        crx_orphan[i] = 0;
        craw_crx_release(h);
        crx_meta.n_orphan++;
    }
    crx_orphan_n = 0;
}

/* Called from the algsmgr task: no allocation, no waiting, bounded slots. */
static void crx_stash_orphan(uint32_t h)
{
    int i;
    if (!h) return;
    for (i = 0; i < CRX_ORPHAN_MAX; i++)
    {
        if (!crx_orphan[i]) { crx_orphan[i] = h; crx_orphan_n = i + 1; return; }
    }
    crx_meta.n_orphan_lost++;
}

/* Convert one address returned by the encoder to a real 64-bit IBus value.
 *
 * Canon hands back two kinds of value (analysis/CRX_OUTPUT_ADDR_R8.md
 * sections 3.1, 3.2 and 5):
 *   - GetMainHeader's address and ring slot 0 ("Sub") are 32-bit CPU window
 *     addresses (high word 0) and must go through MemifWindow:GetIBusAddress
 *     (0xE0930F3C), which is exactly what cpu_to_ibus() implements.
 *   - ring slots 1.. are 8-byte entries that may already carry a DRAM channel
 *     in the high word; those must be passed through verbatim. FIO_WriteFileIBus
 *     does NOT convert anything and rejects an address with hi == 0.
 *
 * Returns 0 when the value cannot be converted (not a CPU window address, or a
 * window that maps no RAM); the caller turns that into the "address not
 * convertible" failure instead of writing from a bogus channel.
 */
static uint64_t crx_to_ibus64(uint64_t v)
{
    uint32_t hi = (uint32_t)(v >> 32);
    uint32_t lo = (uint32_t)v;

    if (hi != 0) return v;                         /* already a 64-bit IBus */
    if (lo >= 0xC0000000u) return 0;               /* not a CPU window address */
    /* No alias stripping here: cpu_to_ibus() indexes MemifWindow by addr>>28 and
     * ibus.h:47 documents that window 4 carries the same register value as window
     * 0, so the uncached alias 0x4174FDA0 resolves exactly like 0x0174FDA0
     * (verified: it returns 1:0174FDA0). An earlier version cleared 0x40000000
     * here on the wrong theory that this conversion was what failed; the real
     * failure was the chunk count (n=9 > CRAW_CRX_MAX_CHUNKS). */
    return cpu_to_ibus((const void *)(uintptr_t)lo);  /* Canon MemifWindow 0xE0930F3C; 0 if unmapped */
}

/* Sanity of a converted address before it goes to FIO_WriteFileIBus: the DRAM
 * channel must be 1..3, and for Ch1/Ch2 the CPU must also have a window onto
 * it (Ch3 has no fixed CPU window, see ibus.h). A bad address here is exactly
 * the kind that can make the card DMA block forever. */
static int crx_ibus_ok(uint64_t a)
{
    uint32_t hi = (uint32_t)(a >> 32);

    if (hi < 1u || hi > 3u) return 0;
    if (hi == 3u) return 1;                        /* Ch3: no CPU window */
    return ibus_to_cpu(a) != 0;
}

/* ---- completion callback (runs in the algsmgr task) ---------------------- */

/* ROM: GetMainHeader (0xE0A2D67C) and GetRingList (0xE0A2D5C6) both validate
 * handle[0] == mgr[0] and return 7 otherwise - that is the rc=-4 we hit on the
 * card (hs=0, n=0). mgr[0] is the constant tag 0xE22F9D3C (CRXMGR.LOG +000).
 * These fields record the raw values so the next run says WHY the compare fails
 * instead of only that it failed. */
static volatile uint32_t crx_dbg_h0;      /* handles[0] as delivered          */
static volatile uint32_t crx_dbg_h0_0;    /* *(uint32_t*)handles[0]           */
static volatile uint32_t crx_dbg_mgr0;    /* mgr[0] at encode time            */
static volatile int      crx_dbg_hdr_rc = -1;
static volatile int      crx_dbg_ring_rc = -1;

static void crx_cb(void *ctx, uint32_t *handles)
{
    (void)ctx;
    crx_dbg_h0 = handles ? handles[0] : 0;
    /* Only dereference something that looks like a RAM pointer. */
    if (crx_dbg_h0 >= 0x00010000u && crx_dbg_h0 < 0x40000000u && (crx_dbg_h0 & 3u) == 0u)
        crx_dbg_h0_0 = RD32(crx_dbg_h0);
    /* A callback that arrives after its encode already timed out belongs to a
     * frame we gave up on; it must not overwrite the handle of the next one.
     * Keep its handle instead, so the buffer is freed and does not stay in
     * algsmgr's result list (B2). */
    if (!crx_waiting)
    {
        crx_stash_orphan(handles ? handles[0] : 0);
        return;
    }
    crx_cb_count = crx_cb_count + 1;
    crx_handle = handles ? handles[0] : 0;
    if (crx_sem) give_semaphore(crx_sem);
}

/* FreeEncBuffer(h, cb, ctx) calls cb(ctx,0,0) from the algsmgr task, just before
 * it unlinks the result node from the list at mgr+0x120
 * (analysis/CRX_MGR_R8_FIELDS.md sections 1 and 3.2). */
static void crx_free_cb(void *ctx, uint32_t a, uint32_t b)
{
    (void)ctx; (void)a; (void)b;
    crx_stage = 42;                 /* free callback received */
    if (crx_free_sem) give_semaphore(crx_free_sem);
}

/* Descriptor type -> encoder id, R8 1.5.0
 * (analysis/CRX_DESC_R8_LAYOUT.md section 9). The profile is derived from the
 * type inside algsmgrEncInit and is NOT a descriptor field. Anything outside
 * 0..0xF makes Canon ASSERT (0xE08828E0..EC), so refuse it here. */
static int crx_type_to_id(int type)
{
    static const int id[16] =
    {
        0x00, 0x01, 0x02, 0x03, 0x08, 0x0A, 0x0B, 0x0C,
        0x0D, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
    };
    if (type < 0 || type > 0xF) return -1;
    return id[type];
}

/* Empty iff both ends of the circular result list point at the sentinel
 * mgr+0x120 (analysis/CRX_MGR_R8_FIELDS.md section 7). No manager = no list. */
static int crx_list_empty(uint32_t m)
{
    if (!m) return 1;
    return RD32(m + 0x120u) == m + 0x120u &&
           RD32(m + 0x124u) == m + 0x120u;
}

/* 1 while OUR handle still has a node in the result list. The list is shared
 * with every algsmgr client (Canon's H.264/JPEG too), so "list empty" would
 * stall on someone else's buffer; match node+8 == handle instead, exactly the
 * compare the event-4 handler does (0xE05E1A9A). Bounded walk: the list is
 * edited concurrently by the algsmgr task, so a torn read must not loop. */
static int crx_node_present(uint32_t m, uint32_t handle)
{
    uint32_t s, n;
    int k;

    if (!m) return 0;
    s = m + 0x120u;
    n = RD32(s);
    for (k = 0; k < 64 && n && n != s && !(n & 3u); k++)
    {
        if (RD32(n + 8u) == handle) return 1;
        n = RD32(n);
    }
    return 0;
}

/* ---- public API ---------------------------------------------------------- */

int craw_crx_manager_ok(void)
{
    return RD32(ALG_MGR_GLOBAL) ? 1 : 0;
}

int craw_crx_start(int w, int h, int src_bpp, int line, int enc_bpp)
{
    uint32_t mgr;
    int id;

    crx_hb_len = 0;
    crx_src_head = crx_src_tail = 0;
    crx_src_stale = crx_src_overflow = 0;
    crx_stage = 10;
    crx_stage_arg = 0;
    if (crx_started) return 0;
    if (w <= 0 || h <= 0 || src_bpp <= 0 || line <= 0) return -1;

    /* Canon's algsmgrEncInit asserts on type > 0xF and crashes the camera. */
    id = crx_type_to_id(crx_desc_type);
    if (id < 0) return -5;

    mgr = RD32(ALG_MGR_GLOBAL);
    if (!mgr) return -2;                       /* algsmgr not up in this mode */

    /* The encoder-init flag must look like a boolean before we touch it
     * (algsmgrEncInit does `cmp r0,#0 / bne done`). Anything else means we have
     * the wrong offset for this mode - refuse rather than poke a live field.
     * The flag is per encoder id: mgr+0x1A8+4*id (section 9). */
    crx_flag_addr = mgr + ALG_INIT_FLAG_OFS + 4u * (uint32_t)id;
    crx_flag_old  = RD32(crx_flag_addr);
    if (crx_flag_old != 0u && crx_flag_old != 1u) return -3;

    if (!crx_sem)
        crx_sem = create_named_semaphore("crx_enc", SEM_CREATE_LOCKED);
    if (!crx_sem) return -4;
    while (take_semaphore_now(crx_sem) == 0) { }   /* drain stale */

    if (!crx_free_sem)
        crx_free_sem = create_named_semaphore("crx_free", SEM_CREATE_LOCKED);
    if (!crx_free_sem) return -4;
    while (take_semaphore_now(crx_free_sem) == 0) { }  /* drain stale */

    crx_w = w; crx_h = h; crx_line = line;
    /* src_bpp describes the SENSOR data (14-bit, packs the line length);
     * enc_bpp is what we ask the encoder to produce (14/12/10). They differ:
     * desc[8] must stay src_bpp-based (line = 3612 B -> 2064 px) while desc[5]
     * carries the requested output depth. */
    /* desc+0x14 (word 5) is the SOURCE bit depth: CRawEncIni does `ldrb [desc+0x14]`
     * and computes the read stride as line*bpp/8 (0xE0882864/0xE08828A4), and its
     * C-RAW branch requires exactly 14 (0xE088F5A2 `cmp #0xe`). Handing it a smaller
     * value makes the encoder read a 12/10-bit stride from 14-bit data: StartEncode
     * still returns success and the failure shows up later as an ASSERT in the algsmgr
     * worker or as a silently garbled frame. So the descriptor always carries src_bpp;
     * a knob asking for 12/10 is logged and ignored (analysis/CRX_DESC_R8_LAYOUT.md
     * sections 4.1 and 8). */
    crx_src_bpp = src_bpp;
    crx_enc_bpp = src_bpp;
    crx_enc_bpp_want = (enc_bpp >= 8 && enc_bpp <= 16) ? enc_bpp : src_bpp;
    crx_handle = 0;
    crx_cb_count = 0;
    crx_log_n = 0;
    crx_frames = 0;
    crx_frame_done_pending = 0;
    crx_src_overflow = 0;
    crx_src_stale = 0;
    craw_crx_reset_src();
    memset(&crx_last, 0, sizeof(crx_last));

    /* clear the flag so Canon re-inits the encoder from OUR descriptor */
    RD32(crx_flag_addr) = 0u;
    crx_issued = 0;
    crx_started = 1;
    crx_stage = 11;                 /* start ok */
    craw_crx_breadcrumb("start-ok");
    return 0;
}

void craw_crx_stop(void)
{
    craw_crx_reset_src();
    if (!crx_started) return;
    crx_started = 0;
    crx_handle = 0;
    /* A frame that timed out may have left its handle behind: free it BEFORE
     * Canon's init flag is restored, so the EDMAC result list is drained while
     * our encoder profile is still the active one (B2). */
    crx_release_orphan();
    if (!crx_flag_addr) return;
    if (crx_issued)
    {
        /* Our first encode made algsmgrEncInit configure encoder `id` from OUR
         * geometry/bpp and set the flag to 1. Leaving it at 1 would make Canon's
         * next CR3/JPEG skip re-init and run with our config (same failure the
         * EOS R port fixes in cx_release_cfg). Clear it so Canon re-inits from
         * its own descriptor. The settle delay lets a late EncInit (after a
         * timed-out frame) finish before we clear; it is best-effort only. */
        msleep(100);
        RD32(crx_flag_addr) = 0u;
    }
    else if (RD32(crx_flag_addr) == 0u)
    {
        /* Nothing was queued: put back exactly what we found. */
        RD32(crx_flag_addr) = crx_flag_old;
    }
}

void craw_crx_release(uint32_t handle)
{
    uint32_t m;
    int t0, ms;
    int sem_ok = 1;
    int list_ok;
    int i;

    crx_stage = 40;                 /* release entered */
    if (!handle) return;
    craw_crx_breadcrumb("release-entered");

    m = RD32(ALG_MGR_GLOBAL);

    if (!crx_free_wait)
    {
        /* Old behaviour: fire and forget. */
        ((alg_free_t)(ALG_FN_FREE | 1u))(handle, 0, 0);
        crx_stage = 41;             /* FreeEncBuffer returned */
        return;
    }

    /* BOUNDED drain: a stale give from a previous release must not make this
     * one look immediately done. */
    if (crx_free_sem)
        for (i = 0; i < 16 && take_semaphore_now(crx_free_sem) == 0; i++) { }

    t0 = get_ms_clock();
    ((alg_free_t)(ALG_FN_FREE | 1u))(handle, crx_free_cb, 0);
    crx_stage = 41;                 /* FreeEncBuffer returned */

    /* Wait 1: the event-4 handler has run its free-done callback. */
    /* Budget matters: this runs in the recording write path, and msleep(2)
     * stretches under load, so 500+500 ms of nominal waiting measured 3.06 s per
     * frame on the card - which is what capped the clip at 2 frames, NOT the
     * encoder. 100 ms + 50 steps keeps a frame under ~0.3 s even when stretched. */
    {
        int budget = crx_release_ms ? crx_release_ms : 100;
        if (budget < 10) budget = 10;
        if (budget > 5000) budget = 5000;
        if (crx_free_sem && take_semaphore(crx_free_sem, budget) != 0)
            sem_ok = 0;
    }

    /* Wait 2: the node is unlinked and the result list is empty. BOUNDED at
     * 500 ms; 2 ms per step. */
    {
        int budget = crx_release_ms ? crx_release_ms : 100;
        int steps  = (budget / 2) < 1 ? 1 : (budget / 2);
        for (i = 0; i < steps && crx_node_present(m, handle); i++)
            msleep(2);
    }
    list_ok = !crx_node_present(m, handle);
    if (list_ok) crx_stage = 43;    /* node gone */

    ms = get_ms_clock() - t0;
    if (ms < 0) ms = 0;
    if (!crx_meta.free_wait_seen || ms < crx_meta.free_ms_min)
        crx_meta.free_ms_min = ms;
    if (ms > crx_meta.free_ms_max) crx_meta.free_ms_max = ms;
    crx_meta.free_wait_seen = 1;

    if (!sem_ok || !list_ok)
    {
        /* Snapshot only the first timeout: it is the one that explains why the
         * list stuck (analysis/CRX_MGR_R8_FIELDS.md section 7). */
        if (crx_meta.n_free_timeout == 0 && m)
        {
            crx_meta.to_head     = RD32(m + 0x120u);
            crx_meta.to_tail     = RD32(m + 0x124u);
            crx_meta.to_busy2b8  = RD32(m + 0x2B8u);
        }
        crx_meta.n_free_timeout++;
        crx_hard_error = 1;
    }

    msleep(10);
}

/* 1 = the encoder stopped answering; the clip must end instead of retrying. */
int craw_crx_hard_error(void) { return crx_hard_error; }
void craw_crx_clear_hard_error(void) { crx_hard_error = 0; }

int craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms,
                    uint32_t *handle_out)
{
    /* 22 words = 0x58: ALGSMGR_StartEncode does malloc/memcpy(n * 0x58)
     * (0xE0A2D132..0xE0A2D144) and reads up to +0x44. The EOS R fork's 0x2C
     * is DIGIC 8; a 0x2C array here makes Canon copy 44 bytes of stack. */
    /* Up to 3 entries: StartEncode validates n <= 3 (0xE0A2D112 cmp r7,#3) and
     * copies n * 0x58 bytes from this array. Canon itself sends n = 1 or n = 2
     * depending on [params+4] == 2 (0xE05AF87A), filling a full second entry at
     * desc+0x58 - see analysis/CRX_STATIC_VERDICTS.md. craw.ndesc lets one card
     * cycle test whether the R8 profile for our type wants two entries. */
    uint32_t desc[22 * 3];
    /* Compile-time guard: one entry is 0x58 bytes. */
    typedef char crx_desc_size_check[(sizeof(desc) == 3 * 0x58) ? 1 : -1];
    (void)sizeof(crx_desc_size_check);
    int ndesc = (crx_ndesc >= 1 && crx_ndesc <= 3) ? crx_ndesc : 1;
    uint32_t rc;
    uint32_t hdr_addr = 0, hdr_size = 0, n = 0;
    uint64_t *addrs = 0;
    uint32_t *sizes = 0;
    int i, wait_rc;

    if (!crx_started || !out || !handle_out) return -1;
    memset(out, 0, sizeof(*out));
    *handle_out = 0;

    /* A completed previous frame (stage 37) moves the frame index on; during
     * frame 0 it stays 0, so breadcrumbs keep being written until the frame
     * has actually been completed. */
    if (crx_frame_done_pending)
    {
        crx_frame_done_pending = 0;
        crx_frames++;
    }

    /* A frame that timed out may have completed late, leaving an unreleased
     * handle in algsmgr's result list. Free it before queuing another encode,
     * or Canon's buffer pool runs dry and its next encode hangs (B2). */
    crx_release_orphan();

    crx_stage = 20;                 /* encode entered */

    /* algsmgr is a SHARED resource: the manager, its event queue and the 8-slot
     * buffer ring are the same ones Canon uses for movie (H.264/HEVC) and still
     * (JPEG/CR3) encoding. craw_crx_start() cleared the "encoder id 0 already
     * initialised" flag, so if it is 1 again something else called
     * algsmgrEncInit behind us - our descriptor is no longer the active
     * profile and encoding now would collide. Refuse instead of corrupting. */
    /* Only meaningful before our first job: afterwards the flag is 1 because
     * WE initialised the encoder (see crx_issued). */
    if (!crx_issued && crx_flag_addr && RD32(crx_flag_addr) != 0u)
        return -6;                     /* encoder taken over by Canon */

    /* Descriptor layout on R8 1.5.0 (DIGIC X), from ROM, not from EOS R:
     *   Canon's own caller (0xE05AF7FA..0xE05AF904) builds 2 x 0x58 bytes and
     *   stores the source address with strd at +0x18/+0x1C (64-bit), and
     *   StartEncode logs "%d_%#08x" as (+0x1C)_(+0x18) = channel_address.
     *   +0x00 type   +0x04 w   +0x08 h   +0x14 bpp
     *   +0x18 source address low 32   +0x1C source high 32 (DRAM channel)
     *   +0x20 line length (EOS R's desc[7], pushed down one word by the
     *         64-bit address; logged by StartEncode at 0xE0A2D194)
     * Knobs still sweep what is not proven:
     *   craw.desc_type  desc[0]  craw.desc_word4 desc[4]
     *   craw.desc_word8 desc[8]  (0 = line in pixels, as on EOS R)
     *   craw.desc_word9 desc[9]  (+0x24, default 0) */
    memset(desc, 0, sizeof(desc));
    desc[0] = (uint32_t)crx_desc_type;
    /* craw.desc_w / craw.desc_h override the geometry SENT to the encoder without
     * touching the MLV container, so a wrong w/line relationship can be probed
     * from the card alone. */
    desc[1] = (uint32_t)(crx_desc_w ? crx_desc_w : crx_w);
    desc[2] = (uint32_t)(crx_desc_h ? crx_desc_h : crx_h);
    if (crx_desc_word4) desc[4] = (uint32_t)crx_desc_word4;
    desc[5] = (uint32_t)crx_enc_bpp;
    /* Start the DMA at the first image pixel instead of the surface origin: the RAW tap
     * begins with the optical-black strip (154 columns in the 1920x1080 direct-mode clip,
     * 50 in the 1920x540 one), which is why exported C-RAW frames showed a black band on
     * the left. Byte offset = skip_y * line + skip_x * src_bpp / 8. */
    {
        /* Prefer the crop origin mlv_lite derived from raw_capture_info (binning/skipping of
         * the actual readout); fall back to the manual knobs only when it is unknown. */
        int sx = (crx_crop_x >= 0) ? crx_crop_x : crx_skip_x;
        int sy = (crx_crop_y >= 0) ? crx_crop_y : crx_skip_y;
        if ((sx > 0 || sy > 0) && crx_line > 0)
        {
            uint64_t off = (uint64_t)sy * (uint64_t)crx_line;
            if (sx > 0 && crx_src_bpp > 0)
                off += ((uint64_t)sx * (uint64_t)crx_src_bpp) / 8u;
            src_ibus += off;
        }
    }
    desc[6] = (uint32_t)(src_ibus & 0xFFFFFFFFu);
    desc[7] = (uint32_t)(src_ibus >> 32);
    /* crx_line carries bytes; EOS R passes pixels. */
    desc[8] = crx_desc_word8 ? (uint32_t)crx_desc_word8
            : (crx_src_bpp > 0) ? (uint32_t)(crx_line * 8 / crx_src_bpp) : (uint32_t)crx_w;
    /* +0x24, knob only: 0 keeps the previous behaviour. */
    desc[9] = (uint32_t)crx_desc_word9;
    /* desc[11] (+0x2C) is NOT the encoder profile on R8 1.5.0: the profile is
     * derived from desc[0] (type) by 0xE088263A (analysis/CRX_DESC_R8_LAYOUT.md
     * section 9). Keep 0, as memset already did. */
    desc[11] = 0;

    /* Diagnostic: entry 1..n-1 are copies of entry 0. Canon fills its second
     * entry with a different type/geometry/address, which we cannot justify yet,
     * so a copy keeps every field valid (a zeroed entry would hand the encoder a
     * null DMA address). The point of the experiment is only to answer "does the
     * job complete with n = 2 at all". */
    for (int e = 1; e < ndesc; e++)
        memcpy(desc + e * 22, desc, 0x58);

    /* Remember the first descriptor of the clip for CRAW_TEST.LOG. */
    if (!crx_meta.have_desc0)
    {
        memcpy(crx_meta.desc0, desc, 0x58);   /* entry 0 only; desc0 is 22 words */
        crx_meta.have_desc0 = 1;
    }

    /* Drain before every encode: if the previous frame timed out, its callback
     * may still fire later and would otherwise leave a stale signal that makes
     * this encode look complete with a stale handle.
     * BOUNDED: an unbounded loop here sits in the recording write path, so a
     * callback that keeps firing would hang the writer instead of failing it. */
    for (int drain = 0; drain < 16 && take_semaphore_now(crx_sem) == 0; drain++) { }
    crx_handle = 0;
    crx_cb_count = 0;

    crx_waiting = 1;
    crx_stage = 21;                 /* before StartEncode */
    craw_crx_breadcrumb("before-startencode");
    if (crx_frames == 0) craw_crx_dump_mgr("before-startencode", desc, 22);
    craw_crx_heartbeat();
    rc = ((alg_start_t)(ALG_FN_START | 1u))(desc, (uint32_t)ndesc, crx_cb, 0);
    crx_stage = 22;                 /* StartEncode returned */
    if (rc & 1u) { crx_waiting = 0; return -2; }
    /* StartEncode accepted the descriptor: from here algsmgrEncInit may set the
     * per-id init flag to 1 itself (0xE0882938), so the flag being 1 no longer
     * means Canon took the encoder over. */
    crx_issued = 1;

    wait_rc = take_semaphore(crx_sem, timeout_ms);
    crx_waiting = 0;
    if (!crx_handle)
    {
        (void)wait_rc;
        /* No callback. The OLD code called FreeAllEncBuffer (event 7) here,
         * which resets algsmgr's WHOLE ring - including buffers Canon itself may
         * hold, since the encoder is shared with movie/JPEG/CR3. On the card that
         * path left the camera frozen (LOADING.LCK, no assert logged). Do not
         * touch the ring: mark the clip dead, let the writer stop recording, and
         * report. A late callback finds crx_waiting == 0 and is stashed by
         * crx_cb() so its handle is freed by crx_release_orphan(). */
        crx_hard_error = 1;
        return -3;
    }

    crx_stage = 23;                 /* callback received (crx_handle != 0) */

    crx_dbg_mgr0 = RD32(RD32(ALG_MGR_GLOBAL));
    if (!crx_meta.have_handle && crx_handle >= 0x00010000u && crx_handle < 0x40000000u &&
        (crx_handle & 3u) == 0u)
    {
        for (int w = 0; w < 16; w++)
            crx_meta.handle_words[w] = RD32(crx_handle + (uint32_t)w * 4u);
        crx_meta.have_handle = 1;
    }
    rc = ((alg_hdr_t)(ALG_FN_HDR | 1u))(crx_handle, &hdr_addr, &hdr_size);
    crx_meta.raw_hdr_addr = hdr_addr;
    crx_meta.raw_hdr_size = hdr_size;
    crx_dbg_hdr_rc = (int)rc;
    if (rc != 0u) { goto fail; }
    crx_stage = 24;                 /* GetMainHeader done */

    rc = ((alg_ring_t)(ALG_FN_RING | 1u))(crx_handle, &n, &addrs, &sizes);
    crx_dbg_ring_rc = (int)rc;
    crx_meta.raw_ring_n = n;
    if (rc != 0u || !n || !addrs || !sizes) { goto fail; }
    crx_stage = 25;                 /* GetRingList done */
    if (!hdr_size || hdr_size > CRAW_CRX_MAX_HDR) goto fail;

    /* GetRingList returns the whole ring (R8: 9 slots), and some slots are empty
     * (size 0) - Canon itself skips them when it writes the bitstream
     * (crxtest_r.c: `for (i...) if (es[i]) FIO_WriteFile(...)`). Treating an
     * empty slot as a fatal error rejected valid frames, and refusing n > the
     * array size dropped the frame before anything was examined. Compact the
     * non-empty entries into out->chunk_* and keep the count in out->n; only a
     * frame with no data at all is refused. */
    out->hs = hdr_size;
    out->hdr_raw = hdr_addr;
    out->hdr_fio = crx_to_ibus64(hdr_addr);
    if (!out->hdr_fio)
    {
        if (!crx_meta.have_bad_addr)
        {
            crx_meta.have_bad_addr = 1;
            crx_meta.bad_addr = hdr_addr;
        }
        goto fail_addr;
    }
    {
        int kept = 0;
        int empty = 0;
        /* Snapshot the ring of ONE frame only (the first that reaches here):
         * appending later frames to the same 16 slots mixed frame 0 and 1. */
        int log_ring = (crx_meta.n_ring_log == 0);
        for (i = 0; i < (int)n && i < 64; i++)
        {
            if (log_ring && crx_meta.n_ring_log < CRAW_CRX_MAX_CHUNKS)
            {
                int r = crx_meta.n_ring_log++;
                crx_meta.ring_lo[r] = (uint32_t)addrs[i];
                crx_meta.ring_hi[r] = (uint32_t)(addrs[i] >> 32);
                crx_meta.ring_sz[r] = sizes[i];
            }
            if (!sizes[i]) { empty++; continue; }        /* empty ring slot */
            /* size>0 with addr 0: refuse the frame (-7). Skipping it would
             * silently lose bitstream, and converting it is NOT safe either:
             * cpu_to_ibus(0) goes through MemifWindow 0 and returns 1:00000000,
             * which passes crx_ibus_ok() and would DMA from address 0. */
            if ((uint32_t)(addrs[i] >> 32) == 0u && (uint32_t)addrs[i] == 0u)
            {
                crx_meta.n_chunk_badaddr++;
                if (!crx_meta.have_bad_addr)
                {
                    crx_meta.have_bad_addr = 1;
                    crx_meta.bad_addr = 0;
                }
                goto fail_addr;
            }
            if (sizes[i] > CRAW_CRX_MAX_CHUNK) goto fail;
            if (kept >= CRAW_CRX_MAX_CHUNKS) goto fail;  /* header cannot hold them */
            out->chunk_raw[kept]  = (uint32_t)addrs[i];
            out->chunk_hi[kept]   = (uint32_t)(addrs[i] >> 32);
            out->chunk_fio[kept]  = crx_to_ibus64(addrs[i]);
            if (!out->chunk_fio[kept])
            {
                if (!crx_meta.have_bad_addr)
                {
                    crx_meta.have_bad_addr = 1;
                    crx_meta.bad_addr = addrs[i];
                }
                goto fail_addr;
            }
            out->chunk_size[kept] = sizes[i];
            kept++;
        }
        crx_meta.n_chunk_empty = empty;
        crx_meta.n_chunk_kept  = kept;
        crx_meta.fio_hdr = out->hdr_fio;
        crx_meta.fio_n   = kept;
        for (i = 0; i < kept && i < CRAW_CRX_MAX_CHUNKS; i++)
        {
            crx_meta.fio_chunk[i] = out->chunk_fio[i];
            crx_meta.fio_sz[i]    = out->chunk_size[i];
        }
        if (kept <= 0) goto fail;                        /* encoder produced no data */
        out->n = kept;
    }

    crx_stage = 26;                 /* addresses converted */

    /* Address sanity guard: a converted address whose channel is not 1..3, or
     * whose Ch1/Ch2 window the CPU cannot map, must never reach the card DMA.
     * FIO_WriteFileIBus on such an address can block forever in DMA. */
    if (!crx_ibus_ok(out->hdr_fio))
    {
        if (!crx_meta.have_bad_addr)
        {
            crx_meta.have_bad_addr = 1;
            crx_meta.bad_addr = out->hdr_fio;
        }
        goto fail_addr;
    }
    /* Only the out->n slots that were filled: the ring count n includes empty
     * slots, and chunk_fio[] past out->n is 0 (memset) -> false bad_addr=0. */
    for (i = 0; i < out->n && i < CRAW_CRX_MAX_CHUNKS; i++)
    {
        if (!crx_ibus_ok(out->chunk_fio[i]))
        {
            if (!crx_meta.have_bad_addr)
            {
                crx_meta.have_bad_addr = 1;
                crx_meta.bad_addr = out->chunk_fio[i];
            }
            goto fail_addr;
        }
    }

    /* First-frame evidence for the log flush below (on the card before any
     * IBus write) and for the breadcrumb. note_addrs is idempotent, so
     * mlv_lite may call it again with the same values. */
    if (!crx_meta.have_first)
        craw_crx_note_addrs(out->hdr_raw, out->hdr_fio,
                            out->n > 0 ? out->chunk_raw[0] : 0,
                            out->n > 0 ? out->chunk_hi[0] : 0,
                            out->n > 0 ? out->chunk_fio[0] : 0,
                            out->n > 0 ? out->chunk_size[0] : 0);

    crx_last = *out;                /* breadcrumb source for this frame */

    /* Do NOT free here: FreeEncBuffer is asynchronous, so freeing now would let
     * algsmgr reuse the buffer while the caller is still streaming it (B1).
     * The caller releases it after the writes. */
    *handle_out = crx_handle;
    crx_handle = 0;

    /* Frame 0 only: put the full log on the card before mlv_lite performs the
     * first IBus write, so a DMA hang still leaves the descriptor and the
     * first addresses behind. */
    if (crx_frames == 0)
    {
        craw_crx_log_flush("ML/LOGS/CRAW_TEST.LOG");
        craw_crx_breadcrumb("after-convert");
    }
    return 0;

fail:
    craw_crx_release(crx_handle);
    crx_handle = 0;
    return -4;

fail_addr:
    /* -7 = an encoder address could not be converted to a real IBus value.
     * Deliberately distinct from the other failures so the log shows it. */
    craw_crx_release(crx_handle);
    crx_handle = 0;
    return -7;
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
                         uint32_t c0_raw, uint32_t c0_hi, uint64_t c0_fio,
                         uint32_t c0_size)
{
    if (crx_meta.have_first) return;
    crx_meta.have_first = 1;
    crx_meta.hdr_raw = hdr_raw; crx_meta.hdr_fio = hdr_fio;
    crx_meta.c0_raw = c0_raw;   crx_meta.c0_hi = c0_hi;
    crx_meta.c0_fio = c0_fio;   crx_meta.c0_size = c0_size;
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
    char line[512];
    uint32_t mgr, lh, lt, b2b8;
    int i, len;

    /* Same pattern as the other R8 probes: build in RAM, one FIO write, close.
     * ML's stdio has no usable fprintf-on-FIO path. */
    f = FIO_CreateFile(path);
    if (!f) return;

    len = snprintf(line, sizeof(line), "CRAW_TEST 6\n");
    FIO_WriteFile(f, line, len);

    /* --- where the writer was when this log was flushed (v6) --- */
    len = snprintf(line, sizeof(line), "stage=%d arg=%d\n",
                   (int)crx_stage, (int)crx_stage_arg);
    FIO_WriteFile(f, line, len);

    /* --- address sanity guard: first address that would not be writable --- */
    if (crx_meta.have_bad_addr)
    {
        len = snprintf(line, sizeof(line), "bad_addr=0x%08X%08X\n",
                       (unsigned)(crx_meta.bad_addr >> 32),
                       (unsigned)(uint32_t)crx_meta.bad_addr);
        FIO_WriteFile(f, line, len);
    }

    /* --- what was attempted (answers: did it even reach the encoder?) --- */
    len = snprintf(line, sizeof(line),
                   "clip w=%d h=%d line=%d bpp=%d desc5=%d req=%d depth_ignored=%d fps=%d.%03d "
                   "direct=%d ndesc=%d desc_type=%d w4=%d w8=%d\n",
                   crx_meta.w, crx_meta.h, crx_meta.line, crx_meta.bpp,
                   crx_meta.enc_bpp, crx_enc_bpp_want,
                   (crx_enc_bpp_want != crx_meta.bpp) ? 1 : 0,
                   crx_meta.fps / 1000, crx_meta.fps % 1000,
                   crx_meta.direct, crx_ndesc, crx_desc_type, crx_desc_word4,
                   crx_desc_word8);
    FIO_WriteFile(f, line, len);

    /* --- type -> encoder id and the per-id init flag we poked (section 9) --- */
    len = snprintf(line, sizeof(line),
                   "encoder type=%d id=%d flag_addr=0x%08X\n",
                   crx_desc_type, crx_type_to_id(crx_desc_type),
                   (unsigned)crx_flag_addr);
    FIO_WriteFile(f, line, len);

    /* --- first descriptor of the clip, 22 words (fits in 512 bytes) --- */
    len = snprintf(line, sizeof(line), "desc0");
    for (i = 0; i < 22; i++)
        len += snprintf(line + len, sizeof(line) - (size_t)len,
                        " %08X", (unsigned)crx_meta.desc0[i]);
    len += snprintf(line + len, sizeof(line) - (size_t)len, "\n");
    FIO_WriteFile(f, line, len);

    /* --- manager / init flag (answers: is algsmgr alive and did our clear work) --- */
    len = snprintf(line, sizeof(line),
                   "mgr=0x%08X flag_old=%d flag_final=%d dwt_force=%d\n",
                   (unsigned)crx_meta.mgr, (int)crx_flag_old,
                   (int)(crx_flag_addr ? RD32(crx_flag_addr) : 0),
                   (int)((crx_meta.mgr && (RD32(crx_meta.mgr + 0x114u) & 2u)) ? 1 : 0));
    FIO_WriteFile(f, line, len);

    /* --- source address form (answers: DRAM3 slot vs Canon RAW LV, unknown #2) --- */
    len = snprintf(line, sizeof(line),
                   "source lo=0x%08X hi=0x%08X region=0x%X\n",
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

    /* --- FreeEncBuffer wait: callback timing and result-list drain --- */
    mgr = RD32(ALG_MGR_GLOBAL);
    if (crx_meta.n_free_timeout)
    {
        /* Snapshot of the first timeout (section 7). */
        lh = crx_meta.to_head; lt = crx_meta.to_tail; b2b8 = crx_meta.to_busy2b8;
    }
    else
    {
        /* No timeout: show the live list so a stale node is still visible. */
        lh   = mgr ? RD32(mgr + 0x120u) : 0;
        lt   = mgr ? RD32(mgr + 0x124u) : 0;
        b2b8 = mgr ? RD32(mgr + 0x2B8u) : 0;
    }
    len = snprintf(line, sizeof(line),
                   "free_wait on=%d ms_min=%d ms_max=%d timeouts=%d list_head=0x%08X list_tail=0x%08X busy2b8=0x%08X orphans=%d\n",
                   crx_free_wait, crx_meta.free_ms_min, crx_meta.free_ms_max,
                   crx_meta.n_free_timeout,
                   (unsigned)lh, (unsigned)lt, (unsigned)b2b8,
                   crx_meta.n_orphan);
    FIO_WriteFile(f, line, len);

    len = snprintf(line, sizeof(line), "list_empty_now=%d\n",
                   crx_list_empty(mgr) ? 1 : 0);
    FIO_WriteFile(f, line, len);        /* the line above used to be dropped */
    /* chunk compaction: ring slots returned vs entries actually streamed */
    len = snprintf(line, sizeof(line), "chunks kept=%d empty_skipped=%d addr0_skipped=%d\n",
                   crx_meta.n_chunk_kept, crx_meta.n_chunk_empty,
                   crx_meta.n_chunk_badaddr);
    FIO_WriteFile(f, line, len);
    len = snprintf(line, sizeof(line), "fio hdr=%08X:%08X n=%d\n",
                   (unsigned)(crx_meta.fio_hdr >> 32), (unsigned)(uint32_t)crx_meta.fio_hdr,
                   crx_meta.fio_n);
    FIO_WriteFile(f, line, len);
    for (i = 0; i < crx_meta.fio_n && i < CRAW_CRX_MAX_CHUNKS; i++)
    {
        len = snprintf(line, sizeof(line), "fio[%d] %08X:%08X size=%d\n", i,
                       (unsigned)(crx_meta.fio_chunk[i] >> 32),
                       (unsigned)(uint32_t)crx_meta.fio_chunk[i],
                       (int)crx_meta.fio_sz[i]);
        FIO_WriteFile(f, line, len);
    }
    for (i = 0; i < crx_meta.n_ring_log; i++)
    {
        len = snprintf(line, sizeof(line), "ring[%d] addr=%08X:%08X size=%d\n",
                       i, (unsigned)crx_meta.ring_hi[i], (unsigned)crx_meta.ring_lo[i],
                       (int)crx_meta.ring_sz[i]);
        FIO_WriteFile(f, line, len);
    }
    {
        int st = 0, ov = 0;
        craw_crx_src_counters(&st, &ov);
        len = snprintf(line, sizeof(line), "latch stale=%d overflow=%d\n", st, ov);
        FIO_WriteFile(f, line, len);
    }
    /* raw getter results + handle words */
    len = snprintf(line, sizeof(line),
                   "getters hdr_addr=%08X hdr_size=%d ring_n=%d\n",
                   (unsigned)crx_meta.raw_hdr_addr, (int)crx_meta.raw_hdr_size,
                   (int)crx_meta.raw_ring_n);
    FIO_WriteFile(f, line, len);
    if (crx_meta.have_handle)
    {
        for (i = 0; i < 16; i += 8)
        {
            len = snprintf(line, sizeof(line), "hw%02d:%08X %08X %08X %08X %08X %08X %08X %08X\n",
                           i,
                           (unsigned)crx_meta.handle_words[i+0], (unsigned)crx_meta.handle_words[i+1],
                           (unsigned)crx_meta.handle_words[i+2], (unsigned)crx_meta.handle_words[i+3],
                           (unsigned)crx_meta.handle_words[i+4], (unsigned)crx_meta.handle_words[i+5],
                           (unsigned)crx_meta.handle_words[i+6], (unsigned)crx_meta.handle_words[i+7]);
            FIO_WriteFile(f, line, len);
        }
    }

    /* handle validation evidence for the rc=-4 path (see crx_cb comment) */
    len = snprintf(line, sizeof(line),
                   "handle h0=%08X h0[0]=%08X mgr[0]=%08X hdr_rc=%d ring_rc=%d\n",
                   (unsigned)crx_dbg_h0, (unsigned)crx_dbg_h0_0,
                   (unsigned)crx_dbg_mgr0, (int)crx_dbg_hdr_rc, (int)crx_dbg_ring_rc);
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
                       "first_chunk0 raw=0x%08X hi=0x%08X fio=0x%08X%08X size=%d\n",
                       (unsigned)crx_meta.c0_raw,
                       (unsigned)crx_meta.c0_hi,
                       (unsigned)(crx_meta.c0_fio >> 32),
                       (unsigned)(uint32_t)crx_meta.c0_fio,
                       (int)crx_meta.c0_size);
        FIO_WriteFile(f, line, len);
    }

    /* --- per frame (bounded) --- */
    len = snprintf(line, sizeof(line), "per_frame %d\n", crx_log_n);
    FIO_WriteFile(f, line, len);
    for (i = 0; i < crx_log_n; i++)
    {
        len = snprintf(line, sizeof(line),
                       "frame %d rc=%d ms=%d hs=%d n=%d chunk=%08X,%08X,%08X total=%d\n",
                       i, crx_log[i].rc, crx_log[i].ms, (int)crx_log[i].hs,
                       crx_log[i].n,
                       (unsigned)crx_log[i].b0, (unsigned)crx_log[i].b1,
                       (unsigned)crx_log[i].b2, (int)crx_log[i].total);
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
