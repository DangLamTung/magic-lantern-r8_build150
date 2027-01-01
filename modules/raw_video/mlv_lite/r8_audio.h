#ifndef _r8_audio_h_
#define _r8_audio_h_

/** Sound for MLV on the EOS R8 1.5.0: records 48 kHz / 16-bit / stereo PCM with Canon's own
 * movie sound functions and packs it into AUDF blocks. See docs/R8_MLV_AUDIO.md.
 *
 * Task context only: Canon's functions wait for its audio tasks. */

#include <stdint.h>

/* Why sound can't be recorded now, or 0 if it can. Only reads memory. */
const char *r8_audio_check(void);

/* Start recording sound. mlv_start: time 0 of the MLV timestamps, from get_us_clock().
 * Returns 0, or the reason why there is no sound; nothing is left running then. */
const char *r8_audio_start(uint64_t mlv_start, int for_card);    /* for_card: the blocks are written as they are */

/* One AUDF block, ready to be written, or 0 if none is waiting. Valid until the next call. */
void *r8_audio_block(int *size);

/* Stop recording. The remaining blocks can still be read, then call r8_audio_end(). */
void r8_audio_stop(void);

/* Give the device back to Canon; the ring buffer may be gone after this. Always safe. */
void r8_audio_end(void);

/* Text for the clip log, 0 bytes if sound was not started. first_frame: MLV timestamp of
 * the first video frame. */
int r8_audio_report(char *buf, int size, uint64_t first_frame);

#endif
