#ifndef GYRO_PROBE_MP4_META_H
#define GYRO_PROBE_MP4_META_H

#include <stdint.h>

#define GP_GATE_FPS      25u
#define GP_MP4_BUF_SIZE  65536u

struct gp_mp4_info {
    int      moov_ok;           /* video track parsed completely */
    uint32_t codec;             /* sample entry fourcc */
    uint32_t width, height;
    uint32_t frames;            /* stsz sample count */
    uint32_t timescale;
    int      cfr25;             /* every stts delta is exactly timescale/25 */
    uint32_t exif_exposure_us;  /* 0 = missing, invalid or ambiguous */
};

uint32_t gp_bswap32(uint32_t w);
void gp_mp4_probe_path(const char *path, struct gp_mp4_info *mi);

#endif
