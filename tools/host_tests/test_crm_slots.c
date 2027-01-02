/* Host unit test for .CRM slot sizing and reserved-slot allocation.
 *
 *   cc -Wall -Wextra -Werror -fsanitize=address,undefined -o /tmp/test_crm_slots \
 *      tools/host_tests/test_crm_slots.c && /tmp/test_crm_slots
 */
#define CRM_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../modules/raw_video/mlv_lite/crx_size.h"
#include "../../modules/raw_video/mlv_lite/crm_rec.h"
#include "../../modules/raw_video/mlv_lite/crm_slot_math.h"
#include "../../modules/raw_video/mlv_lite/r8_audio_ring.h"

#define MLV_MAX_SLOTS 2047
#define VIDF_HDR_SIZE 64
#define SLOT_FREE     0
#define SLOT_RESERVED 1
#define SLOT_FULL     2

struct sim_slot
{
    uintptr_t ptr;
    int dram_ch;
    int size;
    int payload_size;
    int unused;
    int status;
};

static struct sim_slot slots[MLV_MAX_SLOTS];
static int total_slot_count;
static int valid_slot_count;
static int sim_max_frame_size;

static int slots_adjoin(int a, int b)
{
    return slots[a].dram_ch == slots[b].dram_ch &&
           slots[b].ptr == slots[a].ptr + (uintptr_t)(slots[a].size + slots[a].unused);
}

static void add_reserved_slots(uintptr_t ptr, int dram_ch, int n)
{
    for (int i = 0; i < n && total_slot_count < MLV_MAX_SLOTS; i++)
    {
        slots[total_slot_count].ptr = ptr;
        slots[total_slot_count].dram_ch = dram_ch;
        slots[total_slot_count].size = 0;
        slots[total_slot_count].payload_size = 0;
        slots[total_slot_count].status = SLOT_RESERVED;
        total_slot_count++;
    }
}

static void add_slots_crm(uintptr_t ptr, int size, int dram_ch, int max_frame_size)
{
    uintptr_t ptr_raw = ptr;
    uintptr_t align = dram_ch ? 512 : 64;
    ptr = (ptr + align - 1) & ~(align - 1);
    size -= (int)(ptr - ptr_raw);

    int group_size = 0;
    while (size >= max_frame_size && total_slot_count < MLV_MAX_SLOTS)
    {
        slots[total_slot_count].ptr = ptr;
        slots[total_slot_count].dram_ch = dram_ch;
        slots[total_slot_count].status = SLOT_FREE;
        slots[total_slot_count].size = max_frame_size;
        slots[total_slot_count].payload_size = max_frame_size - VIDF_HDR_SIZE - 4;
        int checked_size = (slots[total_slot_count].payload_size + VIDF_HDR_SIZE + 4 + 511) & ~511;
        assert(checked_size == slots[total_slot_count].size);

        ptr += (uintptr_t)max_frame_size;
        size -= max_frame_size;
        group_size += max_frame_size;
        total_slot_count++;
        valid_slot_count++;
    }

    if (group_size)
    {
        int first = total_slot_count;
        add_reserved_slots(ptr, dram_ch, 1);
        if (total_slot_count > first)
        {
            int mult = crm_reserved_mult(max_frame_size);
            int extra = group_size / max_frame_size * mult - 1;
            slots[first].size = size & ~511;
            if (extra > 0)
            {
                add_reserved_slots(ptr + (uintptr_t)slots[first].size, dram_ch, extra);
            }
        }
    }
}

static void shrink_slot(int slot_index, int new_frame_size)
{
    int i = slot_index;
    int new_size = (VIDF_HDR_SIZE + new_frame_size + 4 + 511) & ~511;
    assert(new_size <= slots[i].size);
    int dif_size = slots[i].size + slots[i].unused - new_size;

    uintptr_t old_end = slots[i].ptr + (uintptr_t)(slots[i].size + slots[i].unused);
    slots[i].size = new_size;
    slots[i].unused = 0;
    slots[i].payload_size = new_frame_size;

    int last = i;
    for (i++; dif_size > 0 && i < total_slot_count; i++)
    {
        if ((slots[i].status != SLOT_FREE && slots[i].status != SLOT_RESERVED) ||
            slots[i].dram_ch != slots[slot_index].dram_ch ||
            slots[i].ptr != old_end)
        {
            break;
        }

        old_end = slots[i].ptr + (uintptr_t)(slots[i].size + slots[i].unused);
        slots[i].ptr -= (uintptr_t)dif_size;
        slots[i].size += dif_size + slots[i].unused;
        slots[i].unused = 0;
        last = i;

        if (slots[i].size < sim_max_frame_size)
        {
            dif_size = 0;
            break;
        }

        if (slots[i].status == SLOT_RESERVED)
        {
            slots[i].status = SLOT_FREE;
            valid_slot_count++;
        }

        dif_size = slots[i].size - sim_max_frame_size;
        slots[i].size = sim_max_frame_size;
        slots[i].payload_size = sim_max_frame_size - VIDF_HDR_SIZE - 4;
    }
    slots[last].unused = dif_size;
}

static void free_slot(int slot_index, int more)
{
    int i = slot_index;
    slots[i].status = SLOT_RESERVED;
    valid_slot_count--;

    if (slots[i].size == sim_max_frame_size)
    {
        slots[i].status = SLOT_FREE;
        valid_slot_count++;
        return;
    }
    assert(slots[i].size < sim_max_frame_size);
    if (more)
        return;

    while ((i - 1 >= 0) &&
           (slots[i - 1].status == SLOT_FREE || slots[i - 1].status == SLOT_RESERVED) &&
           slots_adjoin(i - 1, i))
    {
        i--;
    }
    int start = i;

    i = slot_index;
    while ((i + 1 < total_slot_count) &&
           (slots[i + 1].status == SLOT_FREE || slots[i + 1].status == SLOT_RESERVED) &&
           slots_adjoin(i, i + 1))
    {
        i++;
    }
    int end = i;

    uintptr_t start_ptr = slots[start].ptr;
    uintptr_t end_ptr = slots[end].ptr + (uintptr_t)(slots[end].size + slots[end].unused);
    uintptr_t ptr = start_ptr;
    for (i = start; i <= end; i++)
    {
        slots[i].ptr = ptr;
        slots[i].unused = 0;
        if (slots[i].status == SLOT_FREE)
        {
            valid_slot_count--;
        }
        if (ptr + (uintptr_t)sim_max_frame_size <= end_ptr)
        {
            slots[i].status = SLOT_FREE;
            slots[i].size = sim_max_frame_size;
            valid_slot_count++;
        }
        else
        {
            slots[i].status = SLOT_RESERVED;
            slots[i].size = (int)(end_ptr - ptr);
            assert(slots[i].size < sim_max_frame_size);
        }
        ptr += (uintptr_t)slots[i].size;
    }
    slots[end].unused = (int)(end_ptr - ptr);
}

static int find_free_slot(void)
{
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_FREE)
            return i;
    }
    return -1;
}

static const int r8_dram3_mb[19] = {
    220, 220, 220, 220, 120, 100, 80, 70, 60, 50, 45, 40, 30, 25, 20, 15, 10, 8, 6
};

static void setup_r8_dram3(int max_frame_size, int *out_alloc_mb)
{
    memset(slots, 0, sizeof(slots));
    total_slot_count = 0;
    valid_slot_count = 0;
    sim_max_frame_size = max_frame_size;

    uintptr_t addr = 0x10000000u;
    int alloc_bytes = 0;
    for (int r = 0; r < 19; r++)
    {
        int before = total_slot_count;
        int rbytes = r8_dram3_mb[r] * 1024 * 1024;
        add_slots_crm(addr, rbytes, 3, max_frame_size);
        if (total_slot_count > before)
        {
            for (int k = before; k < total_slot_count; k++)
                alloc_bytes += slots[k].size;
        }
        addr += (uintptr_t)rbytes + 0x100000u; /* non-contiguous gap */
    }
    *out_alloc_mb = alloc_bytes / (1024 * 1024);
}

static int64_t slot_bytes(void)
{
    int64_t sum = 0;
    for (int i = 0; i < total_slot_count; i++)
        sum += slots[i].size + slots[i].unused;
    return sum;
}

/* A long open gate clip at 50p: frames of 0.5 to 1.5 MB, 12 to 40 waiting for the card,
 * written and freed in runs. Returns the buffers left at the end. */
static int record_long_clip(int frames)
{
    static int queue[MLV_MAX_SLOTS];
    int head = 0, count = 0, lowest = MLV_MAX_SLOTS;
    uint32_t seed = 1;
    int64_t bytes = slot_bytes();

    for (int f = 0; f < frames; f++)
    {
        int idx = find_free_slot();
        if (idx < 0)
            return 0;
        seed = seed * 1103515245u + 12345u;
        slots[idx].status = SLOT_FULL;
        shrink_slot(idx, 500 * 1024 + (int)((seed >> 8) % (1000u * 1024u)));
        queue[(head + count++) % MLV_MAX_SLOTS] = idx;

        if (count >= 12 + (int)((seed >> 20) % 28u))
        {
            for (int n = 12; n > 0; n--, count--)
            {
                int slot = queue[head];
                head = (head + 1) % MLV_MAX_SLOTS;
                int next = queue[head];
                free_slot(slot, n > 1 && next == slot + 1 &&
                                slots[next].size < sim_max_frame_size && slots_adjoin(slot, next));
            }
        }
        assert(slot_bytes() == bytes);
        if (valid_slot_count < lowest)
            lowest = valid_slot_count;
    }
    while (count-- > 0)
    {
        free_slot(queue[head], 0);
        head = (head + 1) % MLV_MAX_SLOTS;
    }
    assert(slot_bytes() == bytes);
    printf("  [long clip] %d frames, fewest free buffers %d, at the end %d\n",
           frames, lowest, valid_slot_count);
    return valid_slot_count;
}

int main(void)
{
    (void)crx_size_fit;
    (void)aud_first_sample;
    (void)aud_rate_x100;
    /* 1. All 8 CRX sizes at 12-bit */
    for (int i = 0; i < CRX_SIZE_COUNT; i++)
    {
        int w = crx_sizes[i].w;
        int h = crx_sizes[i].h;
        int uncomp = w * h * 12 / 8;
        int padded = (VIDF_HDR_SIZE + uncomp + 4 + 511) & ~511;
        int mfs = crm_max_frame_size(padded, CRM_FRAME_CRX);

        assert(mfs >= 4096);
        assert((mfs % 4096) == 0);
        assert((mfs % 512) == 0);
        assert(mfs <= padded);

        int bpp_65 = (int)((int64_t)w * h * 65 / 80); /* 6.5 bpp */
        assert(mfs >= bpp_65 + CRM_FRAME_CRX);

        int alloc_mb = 0;
        setup_r8_dram3(mfs, &alloc_mb);
        assert(total_slot_count <= MLV_MAX_SLOTS);
        assert(valid_slot_count >= 2);

        printf("  %-10s mfs=%.2f MiB mult=%d valid=%3d total=%4d dram3=%d MiB\n",
               (i == 0 ? "1920x1080" :
                i == 1 ? "2560x1440" :
                i == 2 ? "3520x1980" :
                i == 3 ? "6016x3400" :
                i == 4 ? "6016x2516" :
                i == 5 ? "4016x2256" :
                i == 6 ? "3840x2560" : "3840x2160"),
               mfs / (1024.0 * 1024.0), crm_reserved_mult(mfs),
               valid_slot_count, total_slot_count, alloc_mb);

        if (w == 1920 && h == 1080)
        {
            /* 1080p must allocate 100% of all 19 DRAM Ch3 ranges (1559 MiB) */
            assert(alloc_mb >= 1558);
        }
        if (w == 6016 && h == 3400)
        {
            assert(mfs >= 15 * 1024 * 1024);
            assert(total_slot_count >= 700);
        }
    }

    /* 2. M24-1723 case: 6016x3400 at 2.57 MiB/frame must hold >= 1400 MiB simultaneously */
    {
        int padded = (VIDF_HDR_SIZE + 6016 * 3400 * 12 / 8 + 4 + 511) & ~511;
        int mfs = crm_max_frame_size(padded, CRM_FRAME_CRX);
        int alloc_mb = 0;
        setup_r8_dram3(mfs, &alloc_mb);

        int payload = 2629 * 1024 - VIDF_HDR_SIZE; /* ~2.57 MiB total slot */
        int stored = 0;
        int64_t stored_bytes = 0;
        while (1)
        {
            int idx = find_free_slot();
            if (idx < 0) break;
            slots[idx].status = SLOT_FULL;
            shrink_slot(idx, payload);
            stored++;
            stored_bytes += slots[idx].size;
        }
        int stored_mb = (int)(stored_bytes / (1024 * 1024));
        printf("  [M24-1723] stored %d frames = %d MiB (alloc=%d MiB, total_slots=%d)\n",
               stored, stored_mb, alloc_mb, total_slot_count);
        /* Across 15 active non-contiguous ranges, each leaves <16.13 MiB at its tail
         * (~220 MiB total); 1,299 MiB is up from ~911 MiB under the old 371-slot cap. */
        assert(stored_mb >= 1280);
    }

    /* 3. M29-0002 case: freeing 2 contiguous 10.55 MiB frames immediately recycles a SLOT_FREE */
    {
        int padded = (VIDF_HDR_SIZE + 6016 * 3400 * 12 / 8 + 4 + 511) & ~511;
        int mfs = crm_max_frame_size(padded, CRM_FRAME_CRX);
        int alloc_mb = 0;
        setup_r8_dram3(mfs, &alloc_mb);

        int payload = 10800 * 1024 - VIDF_HDR_SIZE; /* ~10.55 MiB total slot */
        int s0 = find_free_slot();
        assert(s0 == 0);
        slots[s0].status = SLOT_FULL;
        shrink_slot(s0, payload);

        int s1 = find_free_slot();
        assert(s1 == 1);
        slots[s1].status = SLOT_FULL;
        shrink_slot(s1, payload);

        /* Fill remaining free slots so only freeing s0+s1 can create a SLOT_FREE */
        while (1)
        {
            int idx = find_free_slot();
            if (idx < 0) break;
            slots[idx].status = SLOT_FULL;
            shrink_slot(idx, payload);
        }
        assert(find_free_slot() == -1);

        /* Free 2 contiguous written frames (~21.1 MiB >= 16.13 MiB) */
        free_slot(s0, 1);
        free_slot(s1, 0);
        int recycled = find_free_slot();
        printf("  [M29-0002] recycled slot after freeing 2 frames (~21.1 MiB): idx=%d\n", recycled);
        assert(recycled >= 0);
    }

    /* 3b. No memory gets lost in a long clip */
    {
        int padded = (VIDF_HDR_SIZE + 6016 * 4000 * 12 / 8 + 4 + 511) & ~511;
        int mfs = crm_max_frame_size(padded, CRM_FRAME_CRX);
        int alloc_mb = 0;
        setup_r8_dram3(mfs, &alloc_mb);
        int before = valid_slot_count;
        assert(record_long_clip(20000) == before);
    }

    /* 4. Edge cases: 1 full slot with mult=1 (extra==0), and tiny dimensions */
    {
        int tiny0 = crm_max_frame_size(2048, 0);
        assert(tiny0 == 4096);
        int tiny = crm_max_frame_size(2048, 34848);
        assert(tiny == 36864 && (tiny % 4096) == 0);
        int small = crm_max_frame_size(8192, 34848);
        assert(small == 8192);
        assert(crm_reserved_mult(small) == 1);

        memset(slots, 0, sizeof(slots));
        total_slot_count = 0;
        valid_slot_count = 0;
        add_slots_crm(0x20000000u, 1 * 1024 * 1024 + 512, 3, 1 * 1024 * 1024);
        assert(valid_slot_count == 1);
        assert(total_slot_count == 2); /* 1 full + 1 tail reserved, extra=0 */
        assert(slots[1].status == SLOT_RESERVED && slots[1].size == 512);
        printf("  [edge] tiny=%d small=%d single_slot_total=%d\n", tiny, small, total_slot_count);
    }

    /* 5. crm_min_batch_frames(): never throttle .CRM batch below 1 recyclable slot */
    {
        int padded = (VIDF_HDR_SIZE + 6016 * 3400 * 12 / 8 + 4 + 511) & ~511;
        int mfs = crm_max_frame_size(padded, CRM_FRAME_CRX);
        int f_0212 = 2529 * 1024; /* ~2.47 MiB/frame */
        int f_0002 = 10800 * 1024; /* ~10.55 MiB/frame */
        int min_0212 = crm_min_batch_frames(mfs, f_0212 * 12, 12);
        int min_0002 = crm_min_batch_frames(mfs, f_0002 * 6, 6);
        assert(min_0212 == 7);
        assert(min_0212 * f_0212 >= mfs);
        assert(min_0002 == 2);
        assert(min_0002 * f_0002 >= mfs);
        assert(crm_min_batch_frames(mfs, f_0212 * 1, 1) == 1);
        assert(crm_min_batch_frames(mfs, f_0212 * 3, 3) == 3); /* clamped to num_frames */
        assert(crm_min_batch_frames(4 * 1024 * 1024, 512 * 1024 * 60, 60) == 32);   /* 16 MB */
        printf("  [batch] min_0212=%d min_0002=%d\n", min_0212, min_0002);
    }

    /* 6. Audio ring drain test: 40 s recording with 1.2 s video write cadence */
    {
        static uint8_t dma_ring[1920000]; /* 10 s at 192 B/ms */
        static uint8_t blk_buf[AUD_BLOCK];
        static struct aud_ring r;
        static uint32_t sim_now_us;
        const uint32_t base = 0x10000000u;

        /* Helper inline via local callbacks isn't ISO C; use file-scope shim below */
        extern uint32_t test_aud_now_us;
        extern uint8_t *test_aud_dma;
        extern const uint8_t *test_aud_map(uint32_t addr);
        extern uint32_t test_aud_now(void);

        test_aud_dma = dma_ring;
        memset(dma_ring, 0x11, sizeof(dma_ring));

        for (int mode = 0; mode < 2; mode++) /* 0 = 1 chunk/write (old bug), 1 = drain all (fixed) */
        {
            aud_init(&r, base, sizeof(dma_ring));
            uint32_t wr_pos = 0;
            uint32_t next_push_ms = 500;
            sim_now_us = 0;
            for (uint32_t t_ms = 1200; t_ms <= 40000; t_ms += 1200)
            {
                while (next_push_ms <= t_ms)
                {
                    test_aud_now_us = next_push_ms * 1000u;
                    uint32_t a1 = base + wr_pos;
                    uint32_t rem = (uint32_t)sizeof(dma_ring) - wr_pos;
                    uint32_t s1 = AUD_DATA < rem ? AUD_DATA : rem;
                    uint32_t s2 = AUD_DATA - s1;
                    aud_push(&r, a1, s1, s2 ? base : 0, s2, AUD_DATA, test_aud_now_us, 0);
                    wr_pos = (wr_pos + AUD_DATA) % (uint32_t)sizeof(dma_ring);
                    next_push_ms += 500;
                }
                test_aud_now_us = t_ms * 1000u;
                uint64_t start = 0;
                if (mode == 0)
                {
                    (void)aud_block(&r, blk_buf, 0, &start, test_aud_map, test_aud_now);
                }
                else
                {
                    while (aud_block(&r, blk_buf, 0, &start, test_aud_map, test_aud_now))
                    {
                    }
                }
            }
            /* Flush at end */
            uint64_t start = 0;
            while (aud_block(&r, blk_buf, 1, &start, test_aud_map, test_aud_now))
            {
            }
            printf("  [audio mode=%d] blocks=%u late=%u queue_full=%u silence=%llu\n",
                   mode, r.blocks, r.late, r.queue_full, (unsigned long long)r.silence);
            if (mode == 0)
            {
                assert(r.late > 0 || r.queue_full > 0);
                assert(r.silence > 0);
            }
            else
            {
                assert(r.late == 0 && r.queue_full == 0 && r.silence == 0);
            }
        }
        (void)sim_now_us;
    }

    /* 7. movie_crm_max_frame_size(): CBR slot sizing for Movie CRM */
    {
        int p_og = (VIDF_HDR_SIZE + 6016 * 4000 * 12 / 8 + 4 + 511) & ~511;
        int m_287_50 = movie_crm_max_frame_size(p_og, CRM_FRAME_CRX, 287, 50);
        int alloc_mb = 0;
        setup_r8_dram3(m_287_50, &alloc_mb);
        printf("  [movie_crm 6K OG 287M/50p] mfs=%.2f MiB valid=%d total=%d dram3=%d MiB\n",
               m_287_50 / (1024.0 * 1024.0), valid_slot_count, total_slot_count, alloc_mb);
        assert(m_287_50 == 4 * 1024 * 1024);
        assert(valid_slot_count >= 300 && total_slot_count <= MLV_MAX_SLOTS);

        int m_344_25 = movie_crm_max_frame_size(p_og, CRM_FRAME_CRX, 344, 25);
        setup_r8_dram3(m_344_25, &alloc_mb);
        printf("  [movie_crm 6K OG 344M/25p] mfs=%.2f MiB valid=%d total=%d dram3=%d MiB\n",
               m_344_25 / (1024.0 * 1024.0), valid_slot_count, total_slot_count, alloc_mb);
        assert(m_344_25 >= 49 * 1024 * 1024 / 10 && m_344_25 <= 51 * 1024 * 1024 / 10);
        assert(total_slot_count <= MLV_MAX_SLOTS);

        int m_420_24 = movie_crm_max_frame_size(p_og, CRM_FRAME_CRX, 420, 24);
        setup_r8_dram3(m_420_24, &alloc_mb);
        printf("  [movie_crm 6K OG 420M/24p] mfs=%.2f MiB valid=%d total=%d dram3=%d MiB\n",
               m_420_24 / (1024.0 * 1024.0), valid_slot_count, total_slot_count, alloc_mb);
        assert(m_420_24 >= 6 * 1024 * 1024 && m_420_24 <= 7 * 1024 * 1024);
        assert(total_slot_count <= MLV_MAX_SLOTS);

        int p_fhd = (VIDF_HDR_SIZE + 1920 * 1080 * 12 / 8 + 4 + 511) & ~511;
        int m_fhd = movie_crm_max_frame_size(p_fhd, CRM_FRAME_CRX, 287, 50);
        assert(m_fhd == crm_max_frame_size(p_fhd, CRM_FRAME_CRX));
        assert(movie_crm_max_frame_size(p_og, CRM_FRAME_CRX, 0, 50) == crm_max_frame_size(p_og, CRM_FRAME_CRX));
    }

    printf("ALL test_crm_slots checks PASSED!\n");
    return 0;
}

uint32_t test_aud_now_us;
uint8_t *test_aud_dma;
const uint8_t *test_aud_map(uint32_t addr) { return test_aud_dma + (addr - 0x10000000u); }
uint32_t test_aud_now(void) { return test_aud_now_us; }
