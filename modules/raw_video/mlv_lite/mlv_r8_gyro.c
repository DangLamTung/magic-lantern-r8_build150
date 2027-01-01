/* Gyro log of a RAW clip: gives gyroprb its memory, see r8_common/r8_gyro_raw.h. */
#include "mlv_r8_internal.h"

/* After setup_buffers() and crx_clip_start(), before the first frame. This module has all of the free
 * memory, so the log lives in a part that holds no frames, or in a frame slot. At 6016x3400 all slots
 * are in DRAM Ch3, which the CPU can't use. Both are freed with the buffers after the clip. */
REQUIRES(RawRecTask)
void gyro_clip_start()
{
    int bytes = gyro_raw_bytes();
    if (!bytes) return;

    const char * why = 0;
    if (pre_record || rec_trigger) why = "not with Pre-record / Rec trigger";
    else if (video_mode_fps > 30) why = "not at 50/60p";
    else if (use_h264_proxy() || card_spanning) why = "not with H.264 proxy / Card Spanning";

    void * mem = spare_mem;
    int size = spare_mem_size;
    int slot = why || size >= bytes ? -1 : mlv_rec_get_free_slot();
    if (slot >= 0)
    {
        /* the rest of a large slot goes to the next one */
        if (OUTPUT_VARSIZE && slots[slot].size > bytes + 4096) shrink_slot(slot, bytes);
        mem = slots[slot].ptr;
        size = slots[slot].size;
    }
    if (!why)
    {
        int raw_middle = (raw_info.active_area.y1 + raw_info.active_area.y2) / 2;
        struct gyro_raw_info info = {
            .source = f4k_on ? GYRO_RAW_JOB : crx_sync_on ? GYRO_RAW_DMA : GYRO_RAW_TIMER,
            .rows   = f4k_on ? F4K_HEIGHT * 3 / 2 : res_y,
            .centre = f4k_on ? 0 : crop_y() + res_y / 2 - raw_middle,
        };
        why = gyro_raw_start(mem ? UNCACHEABLE(mem) : 0, size, &info);
        if (why && slot >= 0) mlv_rec_release_slot(slot, 0);
    }
    if (why)
    {
        char msg[96];
        int len = snprintf(msg, sizeof(msg) - 1, "GYRO off: %s (%d KB free, %d KB needed)\n",
                           why, size >> 10, bytes >> 10);
        clip_log_write(msg, MIN(len, (int) sizeof(msg) - 2));
        NotifyBox(5000, "RAW without gyro log:\n%s", why);
    }
}

/* After the file is closed and before the memory is freed. */
REQUIRES(RawRecTask)
void gyro_clip_finish()
{
    static char text[3072];        /* up to 8 files */
    int has_clip = raw_movie_filename && raw_movie_filename[0] && dbg_frames_written;
    int len = gyro_raw_finish(has_clip ? raw_movie_filename : 0, text, sizeof(text) - 1);
    if (len > 0) clip_log_write(text, len);
}
