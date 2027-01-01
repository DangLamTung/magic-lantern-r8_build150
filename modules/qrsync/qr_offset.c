#include "qr_offset.h"

void qr_offset_reset(struct qr_offset *o)
{
    o->n = 0;
    o->first_code_ms = o->last_code_ms = o->first_cam_ms = o->min_ms = o->max_ms = 0;
}

static void start(struct qr_offset *o, int64_t code_ms, int64_t cam_ms)
{
    o->n = 1;
    o->first_code_ms = o->last_code_ms = code_ms;
    o->first_cam_ms = cam_ms;
    o->min_ms = o->max_ms = code_ms - cam_ms;
}

enum qr_offset_state qr_offset_add(struct qr_offset *o, int64_t code_ms, int64_t cam_ms)
{
    int64_t offset = code_ms - cam_ms;

    if (!o->n)
    {
        start(o, code_ms, cam_ms);
        return QR_OFFSET_MORE;
    }
    if (code_ms == o->last_code_ms)
        return o->n == 1 && cam_ms - o->first_cam_ms > QR_STILL_MS ? QR_OFFSET_STILL : QR_OFFSET_MORE;

    int64_t min_ms = offset < o->min_ms ? offset : o->min_ms;
    int64_t max_ms = offset > o->max_ms ? offset : o->max_ms;
    if (code_ms < o->last_code_ms || max_ms - min_ms > QR_SPREAD_MAX_MS)
    {
        start(o, code_ms, cam_ms);
        return QR_OFFSET_MORE;
    }
    o->min_ms = min_ms;
    o->max_ms = max_ms;
    o->last_code_ms = code_ms;
    return ++o->n >= QR_SAMPLES_NEEDED ? QR_OFFSET_READY : QR_OFFSET_MORE;
}

void qr_next_frame(int wall_ms, int fps, int ntsc_nondrop, struct qr_frame *out)
{
    int64_t unit = ntsc_nondrop ? 1001 : 1000;      /* ms of clock time per fps frames */
    int64_t frames = ((int64_t) wall_ms * fps + unit - 1) / unit;
    int seconds = (int) (frames / fps);

    out->frame = (int) (frames % fps);
    out->second = seconds % 60;
    out->minute = seconds / 60 % 60;
    out->hour = seconds / 3600 % 24;
    out->wall_ms = (int) ((frames * unit + fps - 1) / fps);
}
