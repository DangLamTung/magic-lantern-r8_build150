#ifndef _crm_slot_math_h_
#define _crm_slot_math_h_

/** Pure slot-sizing helpers for .CRM recording (no ML dependencies, host-testable).
 *
 * Canon's codec 13 (lossy .CRM) compresses 12-bit RAW to ~1.0-4.4 bpp in real clips
 * (M24-1723: 1.05 bpp, M26-1449: 3.18 bpp, M29-0002 ISO 17842: 4.32 bpp). Using 85%
 * of the uncompressed size as max_frame_size wasted DRAM Ch3 ranges smaller than
 * 24.87 MiB, stranded up to 24.87 MiB at the end of every range, and delayed
 * free_slot() recycling on ~21 MiB write batches.
 */

#include <stdint.h>

static inline int crm_max_frame_size(int frame_size_padded, int prefix_bytes)
{
    int sz = ((int)((int64_t)frame_size_padded * 55 / 100) + prefix_bytes + 4095) & ~4095;
    if (sz < 4096) sz = 4096;
    int cap = frame_size_padded & ~4095;
    if (cap >= 4096 && sz > cap) sz = cap;
    return sz;
}

/* Reserved slots per full slot for .CRM so every resolution covers ~1,550 MiB of
 * DRAM Ch3 without exhausting MLV_MAX_SLOTS (2047) on small frames or running out of
 * slots on well-compressed 6K frames. */
static inline int crm_reserved_mult(int max_frame_size)
{
    if (max_frame_size >= 12 * 1024 * 1024) return 8;
    if (max_frame_size >= 6 * 1024 * 1024)  return 6;
    if (max_frame_size >= 4 * 1024 * 1024)  return 3;
    if (max_frame_size >= 2 * 1024 * 1024)  return 2;
    return 1;
}

/* Minimum frames in one .CRM write batch so free_slot() can actually recycle
 * at least one SLOT_FREE (>= max_frame_size bytes). */
static inline int crm_min_batch_frames(int max_frame_size, int group_size, int num_frames)
{
    if (num_frames <= 1 || group_size <= 0) return 1;
    int64_t avg = (int64_t)group_size / num_frames;
    if (avg <= 0) return 1;
    int min_f = (int)(((int64_t)max_frame_size + avg - 1) / avg);
    if (min_f < 1) min_f = 1;
    if (min_f > num_frames) min_f = num_frames;
    return min_f;
}

#endif /* _crm_slot_math_h_ */
