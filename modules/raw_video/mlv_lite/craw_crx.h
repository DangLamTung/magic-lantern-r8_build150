#ifndef _craw_crx_h_
#define _craw_crx_h_

/** C-RAW (Canon lossless CR3) recording via the algsmgr encoder manager.
 *
 * Design: analysis/R8_CRAW_INTO_MLVLITE_PLAN.md
 *
 * mlv_lite hands us the IBus address of one RAW LiveView frame; we ask Canon's
 * encoder manager to encode it losslessly and we get back, asynchronously,
 *   - a main header (CMP1) at hdr IBus addr / size hs
 *   - n bitstream chunks at IBus addrs / sizes
 * which is exactly the CRXV record the EOS R fork writes into each VIDF.
 *
 * Nothing here patches ROM and nothing writes to Canon memory except ONE word:
 * the per-encoder "already initialised" flag at MEM(0x12938)+0x1A8+4*id, where
 * id comes from the descriptor type (analysis/CRX_DESC_R8_LAYOUT.md section 9).
 * It is saved/cleared on start() and restored on stop() so Canon re-initialises
 * the encoder from OUR descriptor instead of its own.
 *
 * This file is deliberately a separate translation unit so that a failure to
 * build it (or a wrong descriptor) cannot affect the uncompressed recording
 * path in mlv_lite.c.
 */

#include <stdint.h>

/* 'CRXV' as it appears in a VIDF payload (EOS R fork convention). */
#define CRAW_CRX_TAG        0x56585243u
#define CRAW_CRX_VER        1

/* CRXV fixed header: tag(4) ver(4) n(4) hs(4) then n u32 sizes at +32.
 * The CMP1 main header starts at +192. */
#define CRAW_CRX_HDR_SIZE   192
/* R8 returns n = 9 for a 1920x540 frame (offset table + 8 stream chunks), so 8
 * was one short and craw_crx_encode() rejected every frame with rc=-4 before it
 * even looked at the entries. 16 leaves room for a larger profile while the CRXV
 * header still holds them: n u32 sizes at +32 end at 32+64 = 96 < 192. */
#define CRAW_CRX_MAX_CHUNKS 16

struct craw_crx_frame
{
    int      n;                                   /* bitstream chunks              */
    uint32_t hs;                                  /* CMP1 main header size (bytes) */
    uint64_t hdr_fio;                             /* main header, FIO IBus form    */
    uint64_t chunk_fio[CRAW_CRX_MAX_CHUNKS];      /* chunks, FIO IBus form         */
    uint32_t chunk_size[CRAW_CRX_MAX_CHUNKS];
    /* Raw (unconverted) addresses exactly as the encoder returned them, and the
     * converted forms we stream from. GetRingList entries are 8 bytes each, so
     * the raw address is split in low/high words: a non-zero high word is
     * already a DRAM channel (64-bit IBus), zero means a 32-bit CPU address
     * that had to go through the MEMIF conversion. Logging all three proves or
     * refutes the conversion on the next hardware run. */
    uint32_t hdr_raw;
    uint32_t chunk_raw[CRAW_CRX_MAX_CHUNKS];
    uint32_t chunk_hi[CRAW_CRX_MAX_CHUNKS];
};

/* Bring the encoder stage up. Returns 0 on success, <0 on error (all logged). */
/* src_bpp = sensor depth (packs `line`, 14 on R8); enc_bpp = depth asked of
 * Canon's encoder (14/12/10 - only 14 is proven to work). */
int  craw_crx_start(int w, int h, int src_bpp, int line, int enc_bpp);

/* Restore Canon's encoder-init flag and release the stage. Safe to call twice. */
void craw_crx_stop(void);

/* True when the manager object exists (we are in a mode where algsmgr is up). */
int  craw_crx_manager_ok(void);

/* Encode one RAW frame at `src_ibus` (the ((u64)dram_ch<<32)|phys form) and
 * wait up to `timeout_ms` for the callback. On success fills *out and returns 0.
 * On timeout/error returns <0 and Canon may need a restart (see the plan). */
/* Returns 0 on success and stores the encoder handle in *handle_out; the caller
 * MUST call craw_crx_release(*handle_out) AFTER it has finished streaming the
 * header/chunks. FreeEncBuffer is asynchronous (it posts event 4), so freeing
 * inside this function lets algsmgr reuse the buffer while the caller is still
 * writing it out (review finding B1). */
int  craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms,
                     uint32_t *handle_out);
void craw_crx_release(uint32_t handle);

/* ---- hang-locating breadcrumbs ------------------------------------------
 * crx_stage is the last stage the writer reached. On frame 0 of a clip each
 * interesting stage also rewrites ML/LOGS/CRAW_STG.LOG with one line, so one
 * card dump shows where the recording task stopped even when it never returns
 * (no RAM state survives a hard hang). Stages:
 *   10 start entered   11 start ok
 *   20 encode entered  21 before StartEncode   22 StartEncode returned
 *   23 callback        24 GetMainHeader done    25 GetRingList done
 *   26 addresses converted
 *   30 before VIDF header write                 31 before CRXV header write
 *   32 before header IBus write  33 after it
 *   34 before chunk IBus write (arg = chunk index)  35 after all chunks
 *   36 before craw_crx_release   37 after release (frame complete)
 *   40 release entered 41 FreeEncBuffer returned 42 free callback received
 *   43 node gone
 */
void craw_crx_set_stage(int s);
void craw_crx_set_stage_arg(int a);
void craw_crx_breadcrumb(const char *tag);

/* Serialise the CRXV fixed header (192 bytes) into `dst` using `f`. */
int  craw_crx_pack_header(const struct craw_crx_frame *f, uint8_t *dst);

/* ---- data collection for the hardware experiment -------------------------
 * Kept in RAM during the clip and written to ML/LOGS/CRAW_TEST.LOG once at
 * stop(), so the writer never does SD I/O per frame.
 */
#define CRAW_CRX_LOG_MAX 64
void craw_crx_note_result(int rc, int ms, uint32_t hs, int n,
                          uint32_t b0, uint32_t b1, uint32_t b2, uint32_t total);
void craw_crx_log_flush(const char *path);

/* 1 = the encoder stopped answering and the shared algsmgr ring was left alone
 * (it belongs to Canon too). The writer must end the clip instead of retrying. */
/* Read-only manager dump before the first StartEncode of a clip
 * (ML/LOGS/CRXMGR.LOG) and a once-per-second liveness line while a clip is
 * active (ML/LOGS/CRXALIVE.LOG), to tell "blocked in Canon's call" apart from
 * "whole system frozen". */
void craw_crx_dump_mgr(const char *tag, const uint32_t *desc, int nwords);
void craw_crx_heartbeat(void);

/* LiveView task: latch the surface address together with the frame being queued,
 * so the writer encodes frame N from frame N's surface (craw_crx.c, finding P1). */
void craw_crx_latch_src(uint64_t ibus);
void craw_crx_reset_src(void);
/* Source address for the next encoded frame: the latched one if the LiveView task
 * queued a frame, else `live` (counted as stale). */
uint64_t craw_crx_take_src_or_live(uint64_t live);
uint64_t craw_crx_src_counters(int *stale, int *overflow);

int  craw_crx_hard_error(void);
void craw_crx_clear_hard_error(void);

/* One-line clip report: geometry, source form, fps, direct flag. Call once per
 * clip right after craw_crx_start(). */
/* Real crop origin of the current readout, taken from raw_capture_info by mlv_lite.
 * Without it the direct-mode source address starts at the sensor surface origin and the
 * optical-black strip is encoded (154 columns in 6k readout; different in low-res readout
 * where raw.c uses skipping_y=5, so a hardcoded value cannot be correct for every mode). */
void craw_crx_set_crop(int x, int y);

void craw_crx_note_clip(int w, int h, int line, int bpp, int enc_bpp, int fps,
                        int direct, uint32_t src_lo, uint32_t src_hi, uint32_t region);

/* First successful frame: raw encoder addresses (low and high words) and the
 * converted FIO forms, so the address conversion can be checked from the log
 * alone. */
void craw_crx_note_addrs(uint32_t hdr_raw, uint64_t hdr_fio,
                         uint32_t c0_raw, uint32_t c0_hi, uint64_t c0_fio,
                         uint32_t c0_size);

#endif /* _craw_crx_h_ */
