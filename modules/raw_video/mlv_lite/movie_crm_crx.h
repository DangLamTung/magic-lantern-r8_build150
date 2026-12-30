#ifndef _movie_crm_crx_h_
#define _movie_crm_crx_h_

/** Dedicated Canon Movie CRM (codec 16) encoder backend for EOS R8 1.5.0.
 *
 * Completely separate from Still CRX (codec 0 / 13 in craw_crx.c).
 * Codec 16 runs in algsmgr movie mode (0x2000), which drives the Sitter/VCodec
 * sub-core (0xD2710000, IRQ 395). In idle LiveView that sub-core is powered
 * off, so this backend brings it up via MovieDS::MovieCommon.c's ref-counted
 * pair (0xE05B7608(0, 1, 0) / 0xE05B77B0(0)). The output buffer is two WorkMem
 * areas on DRAM Ch1, taken here and given to algsmgr before the first frame, because
 * StartQEncode asks for area 97, which the R8 does not have. No ROM patches.
 *
 * Step checkpoints are flushed immediately to ML/LOGS/CRM_STEP.LOG on start,
 * first encode frame, and stop (zero SD I/O on frames 2+).
 */

#include <stdint.h>
#include "craw_crx.h"

/* Bring up Movie CRM (codec 16) with fixed hardware bitrate (Mbps).
 * bpp must be 12; fps_x1000 is snapped to Canon's 23.98/24/25/29.97/50/59.94.
 * Returns 0 on success, or < 0 with reason in movie_crm_crx_error(). */
int  movie_crm_crx_start(int w, int h, int bpp, int line_px, int bitrate_mbps, int fps_x1000);

/* Encode one frame at src_ibus into Canon's movie ring buffer.
 * On CRAW_CRX_OK, copy out chunks then call movie_crm_crx_release(). */
int  movie_crm_crx_encode(uint64_t src_ibus, struct craw_crx_frame *out, int timeout_ms);

/* Queue asynchronous release of the last frame's encoder buffer. */
void movie_crm_crx_release(void);

/* Tear down Movie CRM (event 10 -> VCodec stop). Safe to call twice or from deinit.
 * If a frame never came back, everything is left as it is, see movie_crm_crx_stuck(). */
void movie_crm_crx_stop(void);

/* 1: Canon's encoder hangs in movie mode. No CRX of any kind until the battery was removed. */
int  movie_crm_crx_stuck(void);

/* Check whether CMP1 matches the active Movie CRM clip geometry and 12-bit lossy mode. */
int  movie_crm_crx_check_cmp1(const uint8_t *cmp1, uint32_t hs);

const char *movie_crm_crx_error(void);

/* Append encoder summary line into buf; returns written length. */
int  movie_crm_crx_report(char *buf, int size);

#endif /* _movie_crm_crx_h_ */
