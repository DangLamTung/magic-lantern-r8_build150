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
 * the "encoder id 0 already initialised" flag at MEM(0x12938)+0x1A8, which is
 * saved/cleared on start() and restored on stop() so Canon re-initialises the
 * encoder from OUR descriptor instead of its own.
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
#define CRAW_CRX_MAX_CHUNKS 8

struct craw_crx_frame
{
    int      n;                                   /* bitstream chunks              */
    uint32_t hs;                                  /* CMP1 main header size (bytes) */
    uint64_t hdr_fio;                             /* main header, FIO IBus form    */
    uint64_t chunk_fio[CRAW_CRX_MAX_CHUNKS];      /* chunks, FIO IBus form         */
    uint32_t chunk_size[CRAW_CRX_MAX_CHUNKS];
    /* Raw (unconverted) addresses exactly as the encoder returned them, and the
     * converted forms we stream from. Logging both proves or refutes the DRAM
     * channel guess (review section 4, unknown #3) on the next hardware run. */
    uint32_t hdr_raw;
    uint32_t chunk_raw[CRAW_CRX_MAX_CHUNKS];
};

/* Bring the encoder stage up. Returns 0 on success, <0 on error (all logged). */
int  craw_crx_start(int w, int h, int bpp, int line);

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

/* One-line clip report: geometry, source form, fps, direct flag. Call once per
 * clip right after craw_crx_start(). */
void craw_crx_note_clip(int w, int h, int line, int bpp, int enc_bpp, int fps,
                        int direct, uint32_t src_lo, uint32_t src_hi, uint32_t region);

/* First successful frame: raw encoder addresses and the converted FIO forms, so
 * the DRAM-channel guess can be checked from the log alone. */
void craw_crx_note_addrs(uint32_t hdr_raw, uint64_t hdr_fio,
                         uint32_t c0_raw, uint64_t c0_fio, uint32_t c0_size);

#endif /* _craw_crx_h_ */
