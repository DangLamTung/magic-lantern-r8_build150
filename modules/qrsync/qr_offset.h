#ifndef QR_OFFSET_H
#define QR_OFFSET_H
#include <stdint.h>

/* Collects (time in the code, camera clock) pairs. A displayed code is always a little old,
 * by up to one screen refresh, so the largest offset is the best one. */
#define QR_SAMPLES_NEEDED   5
#define QR_SPREAD_MAX_MS    400
#define QR_STILL_MS         1500

enum qr_offset_state { QR_OFFSET_MORE, QR_OFFSET_READY, QR_OFFSET_STILL };

struct qr_offset
{
    int n;
    int64_t first_code_ms, last_code_ms;
    int64_t first_cam_ms;
    int64_t min_ms, max_ms;     /* code time - camera clock */
};

void qr_offset_reset(struct qr_offset *o);
enum qr_offset_state qr_offset_add(struct qr_offset *o, int64_t code_ms, int64_t cam_ms);

/* The next time code frame that starts at or after wall_ms (ms of the day).
 * ntsc_nondrop: the time code runs at fps/1.001 without dropping, so like GoPro it shows clock time / 1.001. */
struct qr_frame { int hour, minute, second, frame; int wall_ms; };
void qr_next_frame(int wall_ms, int fps, int ntsc_nondrop, struct qr_frame *out);
#endif
