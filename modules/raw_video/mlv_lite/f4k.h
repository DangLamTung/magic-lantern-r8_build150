#ifndef _f4k_h_
#define _f4k_h_

/** 4K RAW frames of the full sensor width, EOS R8 1.5.0.
 *
 * In stock 4K the RawPro engine crops the 6192x3496 readout to 6024x3388 and shrinks it, still
 * as Bayer data, to 4016x2256. Canon develops its 4K from the picture before the shrink; the
 * small one normally stays inside the engine. The patches here turn on RawPro's second output,
 * which writes the small picture to our buffers (12 bits per pixel, no border, black level and
 * colour order as in the full readout). See RAW_4K_FULL_WIDTH.md.
 *
 * Canon runs that output only for frames that get an address from us. So outside of a clip the
 * patches do nothing, frame by frame.
 *
 * Canon reads the patched setting when it sets up LiveView. At power-on this is over before the
 * module loads, so LiveView has to be set up once more, see f4k_ready().
 */

#include <stdint.h>

#define F4K_WIDTH       4016
#define F4K_HEIGHT      2256
#define F4K_SENSOR_W    6024                    /* the part of the sensor that is in the picture */
#define F4K_SENSOR_H    3384
#define F4K_FRAME       (F4K_WIDTH * F4K_HEIGHT * 3 / 2)
#define F4K_BUFFER      ((F4K_FRAME + 127) & ~63)       /* with some space after it */
#define F4K_MIN_BUFFERS 3
#define F4K_MAX_BUFFERS 8

/* Once, when the module loads: patches Canon's code. All or nothing. */
void f4k_patch(void);
void f4k_unpatch(void);
int f4k_patched(void);

/* Does Canon use the setting in the LiveView that runs now? If not, f4k_why() says what to do. */
int f4k_ready(void);
const char *f4k_why(void);

/* Stock 4K without crop, 24 to 60p: LiveView only has to be set up again. */
int f4k_right_mode(void);

/* Can Canon's DMA write a frame to this address (multiple of 64)? */
int f4k_usable(const void *memory);

/* Let Canon write to n buffers of F4K_FRAME bytes, all f4k_usable().
 * Returns a complete frame for a test (its buffer number), or -1 and f4k_why(). */
int f4k_start(void * const *memory, int n);

/* From here on frame_ready(buffer) is called for a complete frame while none is in work, from Canon's task: no
 * waiting in there. f4k_release() returns the next one that is complete already, or -1: at 60p a frame that
 * takes longer than 16 ms would otherwise cost the next one too. */
void f4k_run(void (*frame_ready)(int buffer));
int f4k_release(int buffer);

/* No frame is written any more after this */
void f4k_stop(void);

uint8_t *f4k_buffer(int buffer);
uint32_t f4k_time_us(int buffer);               /* DIGIC timer when Canon asked for its address */
uint32_t f4k_number(int buffer);                /* counts all LiveView frames, also those not written */
uint32_t f4k_frames(void);

/* Text for the clip log */
int f4k_report(char *buf, int size);

#endif
