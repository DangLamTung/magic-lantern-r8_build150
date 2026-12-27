#ifndef _gyro_raw_h_
#define _gyro_raw_h_

/* gyro_probe.c, for the log of RAW clips in gyro_raw.c */
#include <stdint.h>
#include <stddef.h>
#include <fio-ml.h>
#include "gyro_sync_math.h"

extern int gp_auto_rec, gp_raw_shift;

const char *gp_raw_begin(void);                             /* 0, or who has the sampler */
int gp_raw_sample(struct sync_imu *ring, uint32_t cap);     /* 1 = running */
void gp_raw_sample_stop(void);
void gp_raw_end(void);
uint32_t gp_clip_exposure_us(char *why, size_t cap);
uint32_t gp_write_rows(FILE *f, char *buf, uint32_t cap, uint32_t valid, uint32_t start_us,
                       uint32_t end_us, uint32_t period_us);

#endif
