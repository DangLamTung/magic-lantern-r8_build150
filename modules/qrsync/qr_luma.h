#ifndef QR_LUMA_H
#define QR_LUMA_H

#include <stdint.h>

int qr_luma_from_raw14le(const uint8_t *rows, int pitch, int x0, int w, int step,
                         uint8_t *dst, int dst_w, int dst_h);

#endif
