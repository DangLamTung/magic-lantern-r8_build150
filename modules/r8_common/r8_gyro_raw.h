#ifndef _R8_GYRO_RAW_H_
#define _R8_GYRO_RAW_H_

/** Gyro log for RAW clips: what mlv_lite tells gyroprb. The functions are in gyro_probe/gyro_raw.c;
 * without that module mlv_lite gets 0 from each of them.
 *
 * Order for one clip: bytes, start, then event / saved / file while it records, stop, finish.
 * stop and finish may be called without a start, and more than once. */

#include <stdint.h>

/* What gyro_raw_event() stands for */
enum
{
    GYRO_RAW_DMA,       /* interrupt: the sensor frame is complete in memory */
    GYRO_RAW_JOB,       /* Canon prepares the job of a frame (4K full width) */
    GYRO_RAW_TIMER,     /* ML's software vsync: any phase */
};

struct gyro_raw_info
{
    int source;         /* GYRO_RAW_* */
    int rows;           /* height of the recorded picture, in sensor rows */
    int centre;         /* its middle row minus the middle row of the full picture */
};

#ifndef GYRO_RAW_API
#define GYRO_RAW_API(type) extern WEAK_FUNC(ret_0) type
#endif

/* Memory for the log of a clip, 0 = no log wanted. A smaller block means a shorter log. */
GYRO_RAW_API(int) gyro_raw_bytes(void);

/* mem: uncached, only for the log until gyro_raw_finish(). Returns 0, or why there is no log. */
GYRO_RAW_API(const char *) gyro_raw_start(void *mem, int size, const struct gyro_raw_info *info);

/* Sensor frame seq, counted without gaps. Any context. */
GYRO_RAW_API(void) gyro_raw_event(uint32_t seq);

/* Frame `number` of the clip is sensor frame seq. */
GYRO_RAW_API(void) gyro_raw_saved(int number, uint32_t seq);

/* This file starts with that frame. */
GYRO_RAW_API(void) gyro_raw_file(const char *path, int number);

/* After the last frame, before the memory of the log is freed */
GYRO_RAW_API(void) gyro_raw_stop(void);

/* Write the gyro files. path: used if gyro_raw_file() was not called; 0 = no clip, write nothing.
 * text: lines for the clip log, returns the length. */
GYRO_RAW_API(int) gyro_raw_finish(const char *path, char *text, int size);

/* One line for the LCD about the last clip, or 0 if it had no log */
GYRO_RAW_API(const char *) gyro_raw_result(void);

#endif
