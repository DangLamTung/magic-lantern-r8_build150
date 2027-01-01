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
#define CRM_CMP1_MIN        52          /* ... with a 10-bit source */
#define CRM_CMP1_MAX        128         /* codec 16 (movie CRM) appends a 32-byte RC/FPS block */

struct crm_expo
{
    int iso;                            /* 0: unknown, also below */
    int shutter_us;
    int aperture_x100;
};

/* The camera's white balance: gains (green is 1024), and the temperature if one is set (0: worked
 * out from the gains). r 0: unknown, the file keeps what it has. */
struct crm_wb
{
    int r, b;
    int kelvin;
};

struct crm_rec_info
{
    int width, height;
    int fps_x1000;
    struct crm_expo expo;
    struct crm_wb wb;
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
 * number: from 0, the same as in crm_rec_add_frame. expo: goes into the metadata of this frame,
 * and into the header of the file if this is its first frame. wb: only into the frame. */
const void *crm_rec_prefix(int number, const struct crm_expo *expo, const struct crm_wb *wb);

/* time of one frame in the file */
int crm_rec_period_us(void);

/* Fill the header region of a new file. Returns its size, 0 = card full. */
int crm_rec_open(FILE *f);

/* A frame was written at this offset, with that many bytes of CRX data. Numbers left out since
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

/* Sound in a finished file that belongs to the next one. Between crm_rec_finish() of the old file
 * and crm_rec_open() of the new one: read it from the old file, which must be open for reading.
 * Returns the size of this part. After crm_rec_open(): write it before anything else, say where
 * it went, and go on until nothing is left. */
int crm_rec_carry_left(void);
int crm_rec_carry_load(FILE *f);
const void *crm_rec_carry(int *bytes);
void crm_rec_carry_written(int64_t offset);

/* Write the header. Returns the number of frames in the file, 0 = nothing usable. */
int crm_rec_finish(FILE *f, int64_t file_bytes);

/* Text for the clip log */
int crm_rec_report(char *buf, int size);

/* frames in all files of this clip; lost: of these, repeated ones */
int crm_rec_frames(int *lost);

/* why the last header could not be written, or 0 */
const char *crm_rec_error(void);

#endif
