#ifndef _craw_crx_h_
#define _craw_crx_h_

/** Canon CR3 (CRX) encoder for mlv_lite, EOS R8 1.5.0: lossless or lossy (C-RAW).
 *
 * mlv_lite passes the IBus address of one captured RAW LiveView frame. Canon's
 * encoder manager (algsmgr) compresses it and hands back, asynchronously,
 *   - a main header (CMP1)
 *   - a ring list: the "Sub" header plus the bitstream chunks
 * mlv_lite copies them into a frame slot as one CRXV record (the layout of the
 * EOS R port, read by crx2mlv.py) and releases the encoder's buffer.
 *
 * Nothing here patches ROM. The only Canon word we write is the per-encoder
 * "already initialised" flag at MEM(0x12938)+0x1A8+4*id: cleared on start so
 * Canon configures the encoder from our descriptor, handed back on stop.
 */

#include <stdint.h>

#define CRAW_CRX_VER        1

/* CRXV fixed header: tag(4) ver(4) n(4) hs(4), then n u32 sizes at +32.
 * The CMP1 main header starts at +192; it and every chunk are padded to 64. */
#define CRAW_CRX_HDR_SIZE   192
#define CRAW_CRX_HDR_CHUNKS 40      /* sizes that fit in this header */

/* Longest ring list: the "Sub" header plus two entries for each part of the output buffer
 * (0xE0882FC6; the second one is used when the part wraps around). Lossless has 4 parts,
 * lossy 40 or 41, so a lossy frame has 41 to 83 entries. */
#define CRAW_CRX_MAX_CHUNKS 83
#define CRAW_CRX_MAX_CMP1   256     /* 52 on R8 lossless, 64 on R6 lossy, 96 movie CRM */

struct craw_crx_frame
{
    int      n;                                 /* non-empty ring entries */
    uint32_t hs;                                /* CMP1 header size (bytes) */
    uint64_t hdr_ibus;
    uint64_t chunk_ibus[CRAW_CRX_MAX_CHUNKS];
    uint32_t chunk_size[CRAW_CRX_MAX_CHUNKS];
};

/* Rounding of the lossy encoder: each step up doubles the rounding of the fine detail */
#define CRAW_CRX_QUALITY_MAX 3

/* craw_crx_encode() results */
#define CRAW_CRX_OK         0
#define CRAW_CRX_BAD_FRAME  (-1)    /* this frame is lost, the encoder still works */
#define CRAW_CRX_DEAD       (-2)    /* no answer, or Canon took the encoder: end the clip */

/* Take the encoder for one clip. line_px: source pitch in pixels.
 * bpp: bit depth of the source data (14, 12 or 10). lossy: C-RAW, 12-bit only.
 * quality: lossy only, 0 = Canon's finest, up to CRAW_CRX_QUALITY_MAX for smaller files.
 * Returns 0, or < 0 with the reason in craw_crx_error(). */
int  craw_crx_start(int w, int h, int bpp, int line_px, int lossy, int quality);

/* The same for Canon's movie CRM encoder: 12-bit, lossy with a fixed bitrate. fps_x100: 2398, 2400, ... */
int  craw_crx_start_movie(int w, int h, int bpp, int line_px, int mbps, int fps_x100);

/* Hand the encoder back to Canon. Safe to call twice. */
void craw_crx_stop(void);

/* Encode the frame at src_ibus, wait for the result. On success the caller must
 * copy the data out and then call craw_crx_release(). Task context only. */
int  craw_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms);

/* Free the encoder's buffer of the last frame. Does not wait: the next
 * craw_crx_encode() (or stop) waits until Canon has confirmed it. */
void craw_crx_release(void);

/* Uncached CPU address of an encoder buffer, 0 on DRAM Ch3. */
const void *craw_crx_cpu(uint64_t ibus);

/* Does the CMP1 header describe the frame we asked for? */
int  craw_crx_check_cmp1(const uint8_t *cmp1, uint32_t hs);

/* CRXV fixed header, 48 words; only for frames of up to CRAW_CRX_HDR_CHUNKS chunks */
void craw_crx_pack_header(const struct craw_crx_frame *f, uint32_t *dst);

const char *craw_crx_error(void);

/* Encoder part of the clip's log file; returns the text length */
int  craw_crx_report(char *buf, int size);

#endif /* _craw_crx_h_ */
