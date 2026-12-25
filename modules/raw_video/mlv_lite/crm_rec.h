#ifndef _crm_rec_h_
#define _crm_rec_h_

/** Records C-RAW frames into a Canon .CRM file instead of an MLV.
 *
 * mlv_lite captures, compresses, buffers and writes as for MLV. This file keeps what the
 * .CRM header needs (where each frame and each chunk of sound is) and writes that header
 * when the clip ends. The container is the one of the EOS R6 port, see crm/crm_writer.h.
 *
 * Until crm_rec_finish() has run, the file has no header and no program can open it.
 *
 * All functions are for the recording task, except crm_rec_prefix() (compress_task). */

#ifndef CRM_HOST_TEST
#include <dryos.h>
#endif

/* Memory for tables, header and sound; uncached, aligned to 64 bytes. */
#define CRM_REC_MEM         0x480000

/* Offsets in a frame, which starts on a 512-byte sector */
#define CRM_FRAME_CRX       34848       /* the CRX sample; before it: timecode and metadata */
#define CRM_CMP1_SIZE       64          /* main header of codec 13; it goes into the file header */

struct crm_rec_info
{
    int width, height;
    int fps_x1000;
    int iso;                            /* 0: unknown, also below */
    int shutter_us;
    int aperture_x100;
    int focal_len;
    int lens_id;
    const char *lens_name;
    int year, month, day, hour, min, sec;       /* year 2026, month 1-12 */
};

/* New clip. Returns 0, or the reason why it can't be recorded. */
const char *crm_rec_init(void *mem, const struct crm_rec_info *info);

/* The main header of the first compressed frame. Returns 0 if it isn't a C-RAW one. */
int crm_rec_set_cmp1(const volatile uint32_t *cmp1, int size);

/* The first CRM_FRAME_CRX bytes of a frame, uncached; valid until the next call.
 * number: from 0, the same as in crm_rec_add_frame. */
const void *crm_rec_prefix(int number);

/* Fill the header region of a new file. Returns its size, 0 = card full. */
int crm_rec_open(FILE *f);

/* A frame was written at this offset, with that many bytes of CRX data. Lost numbers since
 * the last frame are filled by showing that one again, so sound and picture stay together. */
void crm_rec_add_frame(int number, int64_t offset, int crx_bytes);

/* No room for more frames in the header: continue in a new file. */
int crm_rec_full(void);

/* ---- sound: 48 kHz 16-bit stereo ---- */

/* Can sound be passed on now? It can't before the first frame. */
int crm_rec_sound_ready(void);

/* Little-endian samples; must stay valid until crm_rec_sound_chunk() returns 0.
 * us: time of the first sample after the first frame (first call of a clip only). */
void crm_rec_sound_put(const void *pcm, int bytes, int us);

/* The next chunk to be written, or 0 */
enum
{
    CRM_SOUND_FULL,         /* only full ones */
    CRM_SOUND_ALL,          /* also one that isn't full */
    CRM_SOUND_FILE,         /* full ones, and the last one for the frames in this file */
};
void *crm_rec_sound_chunk(int *bytes, int which);

/* Is the sound for all frames in this file written? */
int crm_rec_sound_complete(void);

/* ... it was written at this offset */
void crm_rec_sound_written(int64_t offset);

/* Write the header. Returns the number of frames in the file, 0 = nothing usable. */
int crm_rec_finish(FILE *f, int64_t file_bytes);

/* Text for the clip log */
int crm_rec_report(char *buf, int size);

/* frames in all files of this clip; lost: of these, repeated ones */
int crm_rec_frames(int *lost);

/* why the last header could not be written, or 0 */
const char *crm_rec_error(void);

#endif
