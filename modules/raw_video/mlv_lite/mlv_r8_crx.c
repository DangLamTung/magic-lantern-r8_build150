/* R8 CRX capture, stepping, DMA sync, status task & clip lifecycle. */
#include "mlv_r8_internal.h"

/* ---- CRX -----------------------------------------------------------------
 *
 * compress_task hands the captured frame to Canon's encoder and copies the
 * result, as one CRXV record, into the frame slot. From there it is a frame of
 * variable size like LJ92, so frames captured one after another are next to each
 * other in memory and the writer saves many of them with one large DMA.
 */

struct mlv_r8_crx_stat crx_stat;

static int crx_clip_active = 0;     /* craw_crx_start was called for this clip */
static const char * crx_error = "none";     /* last lost frame */
static char crx_error_text[48];             /* for reasons with numbers */
static char crx_copy_error[160];            /* first failed copy of the clip */
struct crx_status crx_status;
struct write_log write_log;
volatile int crx_done;               /* frames that left compress_task, good or bad */

void crx_step(int step)
{
    crx_status.step_ms = get_ms_clock();
    crx_status.step = step;
}

void rec_step(int step)
{
    crx_status.rec_ms = get_ms_clock();
    crx_status.rec = step;
}

#include "crx_sync.h"

#define CRX_AL64(x) (((x) + 63) & ~63)

/* Copy one encoder buffer to `offset` in the slot. The copy may run past the end,
 * by less than CRX_COPY_LINE bytes and never past `limit`: whatever comes next in
 * the slot is written later. Returns 0 on success. */
#define CRX_COPY_LINE 4096
static int crx_cpu_copy = 0;        /* EDMAC failed the test in crx_clip_start */
static int crx_verify_all = 0;      /* compare the whole buffer, not only its ends */
static int crx_copy(int slot_index, int offset, int limit, uint64_t src, int size)
{
    uint64_t dst = slot_ibus(slot_index, offset);
    if (!slots[slot_index].dram_ch)
    {
        dst = exmem_cpu_to_ibus(slots[slot_index].ptr + offset);
    }

    if (!dst || (src & 3))
    {
        return 1;
    }

    /* the "Sub" header is in CPU memory, maybe not at a multiple of 8;
     * never fall back to per-word CPU copy for large chunks on DRAM Ch3 */
    int use_cpu = (src & 7) || (crx_cpu_copy && !slots[slot_index].dram_ch);
    const volatile uint32_t *cpu = use_cpu ? craw_crx_cpu(src) : 0;
    if (!cpu && (src & 7))
    {
        return 1;
    }
    if (cpu)
    {
        for (int i = 0; i < (size + 3) / 4; i++)
        {
            slot_write32(slot_index, offset + i * 4, cpu[i]);
        }
        return 0;
    }

    int lines = size / CRX_COPY_LINE;
    if (offset + lines * CRX_COPY_LINE > limit)
    {
        return 1;
    }

    int done = lines * CRX_COPY_LINE;
    if (lines && edmac_copy_rectangle_ibus(dst, src, CRX_COPY_LINE, 0, 0,
                                           CRX_COPY_LINE, 0, 0, CRX_COPY_LINE, lines) != 0)
    {
        return 1;
    }
    if (done >= size)
    {
        return 0;
    }

    int rem = size - done;
    int rem64 = CRX_AL64(rem);
    if (offset + done + rem64 > limit) rem64 = rem & ~63;
    if (rem64 && edmac_copy_rectangle_ibus(dst + done, src + done, 64, 0, 0,
                                           64, 0, 0, 64, rem64 / 64) != 0)
    {
        return 1;
    }
    done += rem64;
    if (done >= size)
    {
        return 0;
    }

    /* no room for a whole EDMAC line: the last words with the CPU. slot_write32 also
     * reaches DRAM Ch3, where slots[].ptr is a bus address. */
    const volatile uint32_t *tail = craw_crx_cpu(src + done);
    if (!tail || offset + ((size + 3) & ~3) > limit)
    {
        return 1;
    }
    for (int i = 0; done < size; i++, done += 4)
    {
        slot_write32(slot_index, offset + done, tail[i]);
    }
    return 0;
}

/* first and last word of an encoder buffer arrived in the slot? */
static int crx_copy_verify(int slot_index, int offset, uint64_t src, int size)
{
    const volatile uint32_t *cpu = craw_crx_cpu(src);
    int last = (size - 1) & ~3;
    if (!cpu)
    {
        crx_stat.unverified++;
        return 1;
    }
    if (crx_verify_all)
    {
        /* 32768 words at most; an odd step reaches all positions in a line */
        int step = (size / 4 / 32768 + 1) | 1;
        for (int i = 0; i <= last / 4; i += step)
        {
            if (slot_read32(slot_index, offset + i * 4) != cpu[i]) return 0;
        }
    }
    return slot_read32(slot_index, offset) == cpu[0] &&
           slot_read32(slot_index, offset + last) == cpu[last / 4];
}

/* Copy and check, with a second attempt: the encoder keeps its buffer until we
 * release it, so a failed transfer does not have to cost the frame. */
static int crx_copy_checked(int slot_index, int offset, int limit, uint64_t src, int size)
{
    for (int attempt = 0; attempt < 2; attempt++)
    {
        int wrong_data = 0;
        if (crx_copy(slot_index, offset, limit, src, size) == 0)
        {
            if (crx_copy_verify(slot_index, offset, src, size))
            {
                crx_stat.copy_recovered += attempt;
                return 1;
            }
            wrong_data = 1;
        }

        crx_error = wrong_data ? "copy from encoder: wrong data" : "copy from encoder: EDMAC error";
        if (attempt == 0)
        {
            crx_stat.copy_failed[wrong_data]++;
            if (!crx_copy_error[0])
            {
                const char * edmac = wrong_data ? 0 : edmac_memcpy_dx_error();
                snprintf(crx_copy_error, sizeof(crx_copy_error), "first copy error: frame %d, %s\n",
                         slots[slot_index].frame_number - 1, edmac ? edmac : crx_error);
            }
        }
    }
    return 0;
}

static void crx_count_frame(int size, int copy_start_ms)
{
    int ms = get_ms_clock() - copy_start_ms;
    crx_stat.frames++;
    crx_stat.copy_ms_sum += ms;
    crx_stat.copy_ms_max = MAX(crx_stat.copy_ms_max, ms);
    crx_stat.size_sum += size;
    measured_compression_ratio = MAX(1, (size/128) * 100 / (frame_size_uncompressed/128));
}

static void crx_too_large(int size, int limit)
{
    snprintf(crx_error_text, sizeof(crx_error_text), "frame too large, %d of %d KB", size / 1024, limit / 1024);
    crx_error = crx_error_text;
    crx_stat.too_big++;
}

/* The rest of crx_compress_frame for .CRM: the slot gets the frame as it is in the file,
 * see crm_rec.h. The chunks follow each other without padding; they are multiples of 8
 * bytes, and so are all addresses. */
static int crm_store_frame(int slot_index, const struct craw_crx_frame *f, int limit)
{
    int end = CRM_FRAME_CRX;
    for (int i = 0; i < f->n; i++)
    {
        end += f->chunk_size[i];
        if (f->chunk_size[i] % 8 && i < f->n - 1)
        {
            snprintf(crx_error_text, sizeof(crx_error_text), "piece %d of %d has %d bytes", i, f->n, f->chunk_size[i]);
            crx_error = crx_error_text;
            return CRAW_CRX_BAD_FRAME;
        }
    }
    if (end > limit)
    {
        crx_too_large(end, limit);
        return CRAW_CRX_BAD_FRAME;
    }

    /* shutter, ISO and aperture may change during the clip */
    static mlv_expo_hdr_t e;
    mlv_fill_expo(&e, 0);
    struct crm_expo expo = { e.isoValue, (int) e.shutterValue, lens_info.aperture * 10 };
    struct crm_wb wb = crm_live_wb();
    const void * prefix = crm_rec_prefix(slots[slot_index].crm_number, &expo, &wb);
    int ok = crx_copy_checked(slot_index, 0, limit, exmem_cpu_to_ibus(prefix), CRM_FRAME_CRX);
    int offset = CRM_FRAME_CRX;
    for (int i = 0; ok && i < f->n; i++)
    {
        crx_step(CRX_STEP_COPY + i);
        ok = crx_copy_checked(slot_index, offset, limit, f->chunk_ibus[i], f->chunk_size[i]);
        offset += f->chunk_size[i];
    }
    if (!ok) return CRAW_CRX_BAD_FRAME;

    slot_crx_bytes[slot_index] = end - CRM_FRAME_CRX;
    return end - VIDF_HDR_SIZE;     /* what shrink_slot expects */
}

/* Compress the frame from a full-size buffer into a slot.
 * Returns the size of the CRXV record, or CRAW_CRX_BAD_FRAME / CRAW_CRX_DEAD. */
int crx_compress_frame(int slot_index, uint64_t src, int timeout_ms)
{
    /* static: too big for the stack of compress_task. The other caller is crx_clip_start,
     * before the clip, when compress_task has nothing to do. */
    static struct craw_crx_frame f;
    int limit = slots[slot_index].size - 4;     /* room for the EDMAC check */

    if (!src)
    {
        crx_error = "raw buffer address";
        return CRAW_CRX_DEAD;
    }
    src += crop_y() * raw_info.pitch + crop_x() * BPP / 8;

    crx_step(CRX_STEP_ENCODE);
    int rc = craw_crx_encode(src, &f, timeout_ms);
    crx_step(CRX_STEP_RELEASE);
    if (rc != CRAW_CRX_OK)
    {
        crx_error = craw_crx_error();
        crx_stat.bad++;
        return rc;
    }

    int t1 = get_ms_clock();

    const volatile uint32_t *cmp1 = craw_crx_cpu(f.hdr_ibus);
    uint32_t main_header[CRAW_CRX_MAX_CMP1 / 4] = {0};
    for (int i = 0; cmp1 && i < (int) f.hs / 4; i++)
    {
        main_header[i] = cmp1[i];
    }
    int ok = cmp1 && craw_crx_check_cmp1((const uint8_t *) main_header, f.hs);
    if (!ok)
    {
        snprintf(crx_error_text, sizeof(crx_error_text), "CMP1 header %d bytes, starts %08x", f.hs, main_header[0]);
        crx_error = crx_error_text;
    }

    if (crm_clip)
    {
        if (ok && crx_verify_all && !crm_rec_set_cmp1(cmp1, f.hs))
        {
            snprintf(crx_error_text, sizeof(crx_error_text), "CMP1 header not for CRM, %d bytes", f.hs);
            crx_error = crx_error_text;
            ok = 0;
        }
        int size = ok ? crm_store_frame(slot_index, &f, limit) : CRAW_CRX_BAD_FRAME;
        crx_step(CRX_STEP_RELEASE);
        craw_crx_release();
        if (size < 0)
        {
            crx_stat.bad++;
            return size;
        }
        crx_count_frame(size, t1);
        return size;
    }

    if (f.n > CRAW_CRX_HDR_CHUNKS)
    {
        craw_crx_release();
        crx_error = "too many chunks";
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    int offset = VIDF_HDR_SIZE + CRAW_CRX_HDR_SIZE;
    int end = offset + CRX_AL64(f.hs);
    for (int i = 0; i < f.n; i++)
    {
        end += CRX_AL64(f.chunk_size[i]);
    }

    if (end > limit)
    {
        craw_crx_release();
        crx_too_large(end, limit);
        return CRAW_CRX_BAD_FRAME;
    }

    /* fixed header and CMP1 header with the CPU */
    uint32_t header[CRAW_CRX_HDR_SIZE / 4];
    craw_crx_pack_header(&f, header);
    for (int i = 0; i < (int) COUNT(header); i++)
    {
        slot_write32(slot_index, VIDF_HDR_SIZE + i * 4, header[i]);
    }

    for (int i = 0; ok && i < (int) CRX_AL64(f.hs) / 4; i++)
    {
        slot_write32(slot_index, offset + i * 4, i * 4 < (int) f.hs ? cmp1[i] : 0);
    }
    offset += CRX_AL64(f.hs);

    /* the bitstream with EDMAC */
    for (int i = 0; ok && i < f.n; i++)
    {
        crx_step(CRX_STEP_COPY + i);
        ok = crx_copy_checked(slot_index, offset, limit, f.chunk_ibus[i], f.chunk_size[i]);
        offset += CRX_AL64(f.chunk_size[i]);
    }

    craw_crx_release();

    if (!ok)
    {
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    int size = end - VIDF_HDR_SIZE;
    crx_count_frame(size, t1);
    return size;
}

/* ---- RAW frames from the interrupt at the end of the sensor DMA, see crx_sync.h ----
 *
 * Canon's Mem1WritePath.c calls the function at state+0x70 at the end of each frame of
 * the RAW DMA (0xE0366D24) with the word at +0x3C as argument, normally the imager's
 * imagerMem1PathWrDmacCompleteCBR (0xE034DF8E). In its VD interrupt it programs the DMA
 * for the next frame from the address at +0x80 (0xE0366F4E, 0xE03671F8). The chunk of
 * memory behind that address belongs to Mem1WritePath alone and is larger than a frame.
 */
#define RAWP_STATE          0x16078
#define RAWP_ACTIVE         0x04    /* DMA set up */
#define RAWP_RING           0x44    /* Canon's own multi-frame mode */
#define RAWP_CHUNK_SIZE     0x38
#define RAWP_WIDTH          0x58
#define RAWP_DONE_CBR       0x70
#define RAWP_BASE           0x80    /* u64 IBus */
#define RAWP(ofs)           (*(volatile uint32_t *)(RAWP_STATE + (ofs)))
#define RAWP_BASE64         (*(volatile uint64_t *)(RAWP_STATE + RAWP_BASE))


static struct crx_sync crx_sync;
volatile int crx_sync_on;            /* frames come from the interrupt, not from vsync */
static volatile int crx_sync_hooked;
static volatile int crx_sync_accept;        /* give Canon our buffers */
static volatile int crx_sync_lost;          /* Canon has set up another buffer */
static uint64_t crx_sync_ibus[CRX_SYNC_MAX];
static volatile uint64_t crx_sync_base;     /* what we wrote last */
static void (*crx_sync_next_cbr)(void *);
static uint32_t crx_sync_seen;              /* seq of the last frame that was processed */
static uint32_t crx_sync_check_seq;         /* for crx_sync_check */
static int crx_sync_check_ms;
static struct crx_pace crx_pace;
static int crx_pace_on;                     /* the clip has a frame */
static uint32_t crx_frame_us;               /* when the frame in work was complete */
const char * crx_sync_why = "not used";

/* FULL_4K: the same as crx_sync_on, but the frames come from f4k.c, which has its own buffers */
int f4k_on;

/* from Canon's task */
void f4k_frame_ready(int buffer)
{
    msg_queue_post(compress_mq, CRX_MSG_FRAME | buffer);
}

static uint64_t crx_source_buffer(int i)    { return f4k_on ? exmem_cpu_to_ibus(f4k_buffer(i)) : crx_sync_ibus[i]; }
static uint32_t crx_source_frames()         { return f4k_on ? f4k_frames() : crx_sync.seq; }
static uint32_t crx_source_number(int i)    { return f4k_on ? f4k_number(i) : crx_sync.busy_seq; }
static uint32_t crx_source_us(int i)        { return f4k_on ? f4k_time_us(i) : crx_sync.done_us[i]; }

void crx_source_release(int i)
{
    if (f4k_on)
    {
        f4k_release(i);
        return;
    }
    uint32_t old_int = cli();
    int next = crx_sync_release(&crx_sync);
    sei(old_int);
    if (next >= 0) msg_queue_post(compress_mq, CRX_MSG_FRAME | next);
}

/* interrupt context */
void crx_frame_done_cbr(void * arg)
{
    if (crx_sync_hooked && !crx_sync_lost)
    {
        if (RAWP_BASE64 != crx_sync_base)
        {
            crx_sync_lost = 1;
        }
        else if (crx_sync_accept)
        {
            int done = crx_sync_frame_done(&crx_sync, crx_sync_on && RAW_IS_RECORDING && !buffer_full, GET_DIGIC_TIMER());
            crx_sync_base = crx_sync_ibus[crx_sync.target];
            RAWP_BASE64 = crx_sync_base;
            gyro_raw_event(crx_sync.seq);
            if (done >= 0)
            {
                msg_queue_post(compress_mq, CRX_MSG_FRAME | done);
            }
        }
        else
        {
            crx_sync.seq++;
        }
    }

    if (crx_sync_next_cbr) crx_sync_next_cbr(arg);
}

static void crx_sync_wait(uint32_t frames, int timeout_ms)
{
    uint32_t seq = crx_sync.seq;
    for (int t = 0; t < timeout_ms && crx_sync.seq - seq < frames && !crx_sync_lost; t += 10)
    {
        msleep(10);
    }
}

/* Canon gets the old buffer back, and nothing is written to ours any more. */
void crx_sync_stop()
{
    crx_sync_on = 0;
    if (f4k_on)
    {
        f4k_stop();
        f4k_on = 0;
    }
    if (!crx_sync_hooked)
    {
        return;
    }

    crx_sync_accept = 0;
    uint32_t old_int = cli();
    if (!crx_sync_lost && RAWP_BASE64 == crx_sync_base)
    {
        crx_sync_base = crx_sync_ibus[1];
        RAWP_BASE64 = crx_sync_base;
    }
    sei(old_int);

    /* two frames may still go to the old addresses */
    crx_sync_wait(3, 250);

    if (RAWP(RAWP_DONE_CBR) == (uint32_t) crx_frame_done_cbr)
    {
        RAWP(RAWP_DONE_CBR) = (uint32_t) crx_sync_next_cbr;
    }
    crx_sync_hooked = 0;
}

/* Returns 1 if the frames come from the interrupt now; else crx_sync_why has the reason. */
REQUIRES(settings_sem)
static int crx_sync_start()
{
    uint8_t * canon = fullsize_buffers[1];
    int frame_size = raw_info.pitch * raw_info.height;
    int n = 2;

    crx_sync_on = crx_sync_accept = crx_sync_lost = 0;
    crx_sync_seen = 0;
    crx_sync_check_ms = 0;
    fullsize_buffers[2] = fullsize_buffers[3] = 0;
    crx_sync_init(&crx_sync, n, 1);

    if (fullsize_buffers[0] == fullsize_buffers[1])
    {
        crx_sync_why = "no second buffer";
        return 0;
    }
    crx_sync_ibus[0] = exmem_cpu_to_ibus(fullsize_buffers[0]);
    crx_sync_ibus[1] = exmem_cpu_to_ibus(canon);
    if (RAWP(RAWP_ACTIVE) != 1 || RAWP(RAWP_RING) != 0 || (int) RAWP(RAWP_WIDTH) != raw_info.width ||
        !crx_sync_ibus[0] || !crx_sync_ibus[1] || RAWP_BASE64 != crx_sync_ibus[1])
    {
        crx_sync_why = "unexpected RAW DMA state";
        return 0;
    }

    /* the rest of Canon's memory, if there is room for another frame */
    int offset = (frame_size + 2 * raw_info.pitch + 63) & ~63;
    uint64_t third = exmem_cpu_to_ibus(canon + offset);
    if (raw_hfr_placed)
    {
        for (int i = 1; i < COUNT(raw_hfr_ring) && raw_hfr_ring[i]; i++)
        {
            fullsize_buffers[n] = raw_hfr_ring[i];
            crx_sync_ibus[n++] = exmem_cpu_to_ibus(raw_hfr_ring[i]);
        }
    }
    else if (offset + frame_size <= (int) RAWP(RAWP_CHUNK_SIZE) &&
        third == crx_sync_ibus[1] + offset &&
        exmem_cpu_to_ibus(canon + offset + frame_size - 1) == third + frame_size - 1)
    {
        fullsize_buffers[2] = canon + offset;
        crx_sync_ibus[2] = third;
        n = 3;
    }

    crx_sync_init(&crx_sync, n, 1);
    for (int i = 0; i < n; i++)
    {
        /* near the last line, in the black border on the left: outside of any crop */
        crx_sync.mark[i] = (volatile uint32_t *) (((uint32_t) UNCACHEABLE(fullsize_buffers[i]) +
            (raw_info.height - 4) * raw_info.pitch + 16) & ~3);
    }

    crx_sync_next_cbr = (void *) RAWP(RAWP_DONE_CBR);
    crx_sync_base = crx_sync_ibus[1];
    crx_sync_hooked = 1;
    RAWP(RAWP_DONE_CBR) = (uint32_t) crx_frame_done_cbr;

    /* no interrupt, no change of the buffers */
    crx_sync_wait(2, 300);
    if (crx_sync.seq < 2)
    {
        crx_sync_why = "no interrupt";
        crx_sync_stop();
        return 0;
    }

    crx_sync_accept = 1;
    crx_sync_wait(8, 500);
    if (crx_sync_lost || crx_sync.now + crx_sync.next < 4)
    {
        crx_sync_why = crx_sync_lost ? "buffer changed by Canon" : "buffers not used";
        crx_sync_stop();
        return 0;
    }

    crx_sync_why = "ok";
    crx_sync_on = 1;
    return 1;
}

/* from compress_task: a complete frame, choose a slot for it */
void crx_sync_process(int fullsize_index)
{
    if (crx_sync_on && RAW_IS_RECORDING && !buffer_full)
    {
        /* Lost frames leave a gap in the numbers. Pre-recorded frames have to be
         * numbered without gaps. */
        uint32_t number = crx_source_number(fullsize_index);
        int lost = crx_sync_seen ? number - crx_sync_seen - 1 : 0;
        crx_sync_seen = number;
        if (frame_count > 0 && raw_recording_state != RAW_PRE_RECORDING)
        {
            frame_count += lost;
            crx_stat.late += lost;
        }
        if (crm_clip)
        {
            uint32_t us = crx_source_us(fullsize_index);
            if (crx_pace_on) crx_pace_frame(&crx_pace, us, lost, crm_rec_period_us());
            else crx_pace_start(&crx_pace, us);
            crx_stat.slow = crx_pace.extra;
        }

        crx_frame_us = get_us_clock();
        process_frame(fullsize_index);
        if (edmac_active)
        {
            crx_pace_on = 1;
            gyro_raw_saved(frame_count - 2, number);    /* frameNumber in the file, from 0 */
            return;     /* the slot follows as the next message */
        }
    }
    crx_source_release(fullsize_index);
}

/* from vsync, during recording: do the frames still arrive? */
void crx_sync_check()
{
    int now = get_ms_clock();

    /* f4k: frames that were written; LiveView alone goes on without them */
    uint32_t seq = f4k_on ? crx_sync_seen : crx_sync.seq;

    if (seq != crx_sync_check_seq || !crx_sync_check_ms)
    {
        crx_sync_check_seq = seq;
        crx_sync_check_ms = now;
    }
    else if (now - crx_sync_check_ms > 1000)
    {
        DBG_REASON(crx_sync_lost && !f4k_on ? "RAW buffer changed by Canon" : "no more RAW frames");
        crx_no_frames = 1;
        raw_recording_state = RAW_FINISHING;
    }
}

/* from compress_task: one frame, already in a slot marked as SLOT_CAPTURING */
void crx_process_slot(int slot_index, int fullsize_index)
{
    int size = crx_compress_frame(slot_index, crx_source_buffer(fullsize_index), 1000);

    if (!f4k_on && crx_sync.torn && size > 0)
    {
        crx_error = "overwritten by the next frame";
        crx_stat.bad++;
        size = CRAW_CRX_BAD_FRAME;
    }

    /* all frames, also the lost ones */
    int ms = ((uint32_t) get_us_clock() - crx_frame_us) / 1000;
    crx_stat.total_ms_max = MAX(crx_stat.total_ms_max, ms);

    crx_step(CRX_STEP_STORE);
    if (size > 0)
    {
        shrink_slot(slot_index, size);
        if (crm_clip) slot_write32(slot_index, 4, 0);   /* no VIDF header: undo blockSize */
        frame_fake_edmac_check(slot_index);
        return;
    }

    if (!crx_stat.bad_reason)
    {
        crx_stat.bad_frame = slots[slot_index].frame_number - 1;
        crx_stat.bad_reason = crx_error;
    }

    /* no image data: leave a small empty block, to be skipped by all MLV readers */
    uint32_t null_tag;
    memcpy(&null_tag, "NULL", 4);
    slots[slot_index].is_meta = 1;
    slot_write32(slot_index, 0, null_tag);
    shrink_slot(slot_index, 512 - VIDF_HDR_SIZE - 4);

    if (size == CRAW_CRX_DEAD)
    {
        NotifyBox(5000, "CRX: %s", crx_error);
        DBG_REASON(crx_error);
        buffer_full = 1;
    }
}

/* Canon's auto power off during a clip. ML's powersave_prohibit() does nothing on the R8:
 * the property is not in the port's write list. Canon's GUI sends the same values to the same
 * property (0xE08272AC): 2 prohibit, 1 permit, counted by MainFrame (0xE01433FE), which passes
 * the first and the last one on as 0x80030009. So each prohibit needs exactly one permit. */
static int r8_awake = 0;

void r8_keep_awake(int on)
{
    if (!crx_supported || on == r8_awake) return;
    int value = on ? 2 : 1;
    prop_request_change_unfiltered(PROP_ICU_AUTO_POWEROFF, &value, 4);
    r8_awake = on;
}

/* Shows the state of a CRX clip on the LCD, and ends it if compress_task hangs. Below the
 * priority of both other tasks. It only reads their notes and never waits for them. */
void crx_status_task(void * unused)
{
    static char stopped[96];
    struct crx_watch watch = { 0, 0 };
    int last_clip = 0;

    TASK_LOOP
    {
        msleep(200);
        int now = get_ms_clock();
        int clip = crx_clip_active && !RAW_IS_IDLE;
        if (clip && !last_clip) stopped[0] = 0;
        last_clip = clip;

        char step[8];
        int s = crx_status.step, r = crx_status.rec;
        crx_step_text(s, step);
        if (crx_watch_stuck(&watch, clip && RAW_IS_RECORDING && !buffer_full, crx_done, now))
        {
            snprintf(stopped, sizeof(stopped), "no frames for %d ms, step %s since %d ms, RAW DMA frame %d",
                     now - watch.since, step, now - crx_status.step_ms, crx_source_frames());
            DBG_REASON(stopped);
            crx_no_frames = 1;
            crx_stuck = edmac_active;
            raw_recording_state = RAW_FINISHING;
        }
        if (clip && RAW_IS_FINISHING && !gui_menu_shown())
        {
            int left = (writing_queue_tail - writing_queue_head + (MLV_MAX_SLOTS + 1)) % (MLV_MAX_SLOTS + 1);
            bmp_printf(FONT_MED, 30, 110,
                       "SAVING... %d frames left (%d written) - WAIT   ",
                       left, dbg_frames_written);
        }
        else if (clip && RAW_IS_RECORDING && video_mode_fps > 30 && !crx_status_lcd && !gui_menu_shown())
        {
            bmp_printf(FONT_MED, 30, 60,
                       "REC %ds | %d fr | free %d | late %d   ",
                       (now - write_log.start_ms) / 1000, crx_stat.frames,
                       count_free_slots(), crx_stat.late);
        }
        if (!clip || gui_menu_shown() || !crx_status_lcd) continue;

        bmp_printf(FONT_MED, 30, 60, "%ds DMA %d enc %d written %d free %d late %d bad %d  ",
                   (now - write_log.start_ms) / 1000, crx_source_frames(), crx_stat.frames, dbg_frames_written,
                   count_free_slots(), crx_stat.late, crx_stat.bad);
        bmp_printf(FONT_MED, 30, 80, "%s%s %d ms | %s %d KB %d ms | copy err %d  ",
                   stopped[0] ? "STOPPED " : "", step, s ? now - crx_status.step_ms : 0,
                   rec_step_name[r], crx_status.write_kb, r ? now - crx_status.rec_ms : 0,
                   crx_stat.copy_failed[0] + crx_stat.copy_failed[1]);
    }
}

int crx_refuse(const char * reason)
{
    static char msg[64];
    snprintf(msg, sizeof(msg), "CRX refused: %s", reason);
    DBG_REASON(msg);
    NotifyBox(6000, "%s", msg);
    return 0;
}

/* Before the clip, with all buffers allocated and the bit depth set: take the encoder and
 * compress one LiveView frame into the first slot, to be sure that everything works. This
 * also gets the slow first encode and the compression ratio out of the way. */
REQUIRES(settings_sem)
int crx_clip_start()
{
    static const uint32_t pack_ctrl[] = { 0x01, 0x11, 0x21 };   /* 10, 12, 14 bits */

    memset(&crx_stat, 0, sizeof(crx_stat));
    crx_error = "none";
    crx_copy_error[0] = 0;

    if (!crx_supported)
        return crx_refuse("camera not supported");
    if (crx_stuck)
        return crx_refuse("restart the camera");
    if (movie_crm_stuck())
        return crx_refuse("encoder stuck, remove the battery");
    if (full_4k && ogate_is_active())
        return crx_refuse("4K full width: turn Open Gate off first");
    if (full_4k && !crx_size_fits)
        return crx_refuse(BPP != 12 ? "4K full width needs a 12-bit format" : f4k_why());
    if (!crx_size_fits)
    {
        static char reason[40];
        int i = crx_size_valid(crx_size_index);
        snprintf(reason, sizeof(reason), "%dx%d, sensor gives %dx%d",
                 crx_sizes[i].w, crx_sizes[i].h, max_res_x, max_res_y);
        return crx_refuse(reason);
    }
    if (valid_slot_count < 2)
        return crx_refuse("no memory");

    /* did the sensor DMA really switch to this bit depth? */
    int hw_pitch = raw_lv_hw_stride() & 0x3FFFE;
    if (raw_lv_hw_pack_ctrl() != pack_ctrl[(BPP - 10) / 2] || hw_pitch != (int) raw_info.pitch)
        return crx_refuse("sensor data has another bit depth");

    crx_clip_active = 1;
    int line_px = full_4k ? F4K_WIDTH : raw_info.width;
    int period = crm_rec_period_us();       /* the exact one, set by crm_clip_init() */
    if ((OUTPUT_MOVIE_CRM
         ? craw_crx_start_movie(res_x, res_y, BPP, line_px, crm_bitrates[crm_bitrate_idx], (100000000 + period / 2) / period)
         : craw_crx_start(res_x, res_y, BPP, line_px, OUTPUT_CRM, crm_quality)) != 0)
        return crx_refuse(craw_crx_error());

    uint64_t first = exmem_cpu_to_ibus(fullsize_buffers[1]);    /* the frame for the test */
    if (full_4k)
    {
        f4k_on = 1;
        int buffer = f4k_start(full_4k_buffer, full_4k_buffers);
        if (buffer < 0) return crx_refuse(f4k_why());
        first = exmem_cpu_to_ibus(f4k_buffer(buffer));
    }

    /* .CRM frames are copied to addresses that are only multiples of 8: does EDMAC do that? */
    crx_cpu_copy = 0;
    crx_verify_all = crm_clip;
    slots[0].frame_number = 1;
    slots[0].crm_number = 0;
    int size = crx_compress_frame(0, first, 5000);
    /* Too large, although slots hold 55% for .CRM (85% for lossless) of an uncompressed frame:
     * seen once, a minute after a failed try to start Open Gate. Perhaps the buffer held no picture yet. */
    for (int i = 0; size == CRAW_CRX_BAD_FRAME && crx_stat.too_big > i && i < 3 && !full_4k; i++)
    {
        wait_lv_frames(2);
        size = crx_compress_frame(0, first, 5000);
    }
    if (crm_clip && size == CRAW_CRX_BAD_FRAME && !slots[0].dram_ch &&
        crx_stat.copy_failed[0] + crx_stat.copy_failed[1])
    {
        crx_cpu_copy = 1;
        size = crx_compress_frame(0, first, 5000);
    }
    /* the same for the slots on DRAM Ch3 (never fall back to per-word CPU copy: too slow) */
    for (int i = 1; crm_clip && size > 0 && !crx_cpu_copy && i < total_slot_count; i++)
    {
        if (slots[i].dram_ch && slots[i].status == SLOT_FREE)
        {
            slots[i].frame_number = 1;
            slots[i].crm_number = 0;
            size = crx_compress_frame(i, first, 5000);
            break;
        }
    }
    crx_verify_all = 0;
    if (size < 0)
        return crx_refuse(crx_error);

    crx_pace_on = 0;
    /* statistics are for the recorded frames */
    memset(&crx_stat, 0, sizeof(crx_stat));
    if (full_4k)
    {
        crx_sync_seen = 0;
        crx_sync_check_ms = 0;
        f4k_run(f4k_frame_ready);
        crx_sync_on = 1;
        return 1;
    }
    if (!crx_sync_start())
        return crx_refuse(crx_sync_why);
    return 1;
}

/* after the clip, also if it did not start */
REQUIRES(RawRecTask)
void crx_clip_stop()
{
    if (!crx_clip_active)
    {
        return;
    }
    crx_clip_active = 0;

    /* compress_task may still be waiting for the encoder (1 second at most) */
    for (int i = 0; i < 20 && edmac_active; i++)
    {
        msleep(100);
    }
    crx_stuck = edmac_active;
    int synced = crx_sync_on;
    int f4k_used = f4k_on;
    crx_sync_stop();
    if (!crx_stuck)
    {
        craw_crx_stop();
    }

    static char log[2048];
    int frames = MAX(crx_stat.frames, 1);
    int avg = crx_stat.size_sum / frames;
    int bpp100 = (int64_t) avg * 800 / (res_x * res_y);
    int len = snprintf(log, sizeof(log),
        "CRX %dx%d %d-bit, raw %dx%d, crop %d,%d; %d KB/frame, %d.%02d bits/pixel\n"
        "frames %d, bad %d, too big %d, late %d, slow shutter: %d periods without a frame; first bad: %d %s; last error: %s\n"
        "copy errors: EDMAC %d, wrong data %d, repaired %d, not verified %d\n%s"
        "ms: frame complete to stored max %d of %d, copy avg %d max %d, ",
        res_x, res_y, BPP, f4k_used ? F4K_WIDTH : raw_info.width, f4k_used ? F4K_HEIGHT : raw_info.height, crop_x(), crop_y(),
        avg / 1024, bpp100 / 100, bpp100 % 100,
        crx_stat.frames, crx_stat.bad, crx_stat.too_big, crx_stat.late, crx_stat.slow,
        crx_stat.bad_frame, crx_stat.bad_reason ? crx_stat.bad_reason : "none", crx_error,
        crx_stat.copy_failed[0], crx_stat.copy_failed[1], crx_stat.copy_recovered, crx_stat.unverified, crx_copy_error,
        crx_stat.total_ms_max, 1000000 / MAX(fps_get_current_x1000(), 1),
        crx_stat.copy_ms_sum / frames, crx_stat.copy_ms_max);
    struct r8_strbuf sb;
    r8_sb_init(&sb, log, (int)sizeof(log));
    sb.len = MIN(MAX(len, 0), (int)sizeof(log) - 1);
    sb.buf[sb.len] = '\0';
    if (f4k_used)
    {
        r8_sb_append_str(&sb, "\n");
        if (sb.cap - sb.len > 2)
        {
            int n = f4k_report(sb.buf + sb.len, sb.cap - sb.len);
            if (n > 0) sb.len += n;
        }
    }
    else
    {
        r8_sb_printf(&sb,
            "\nRAW DMA interrupt: %s; %d buffers, %d frames, address used at once %d, one frame later %d, not written %d, dropped %d, waited %d; "
            "Canon memory %d KB, state %d %d\n",
            synced ? "used" : crx_sync_why, crx_sync.n, crx_sync.seq, crx_sync.now, crx_sync.next,
            crx_sync.missed, crx_sync.dropped, crx_sync.waited, RAWP(RAWP_CHUNK_SIZE) >> 10, RAWP(RAWP_ACTIVE), RAWP(RAWP_RING));
    }
    if (sb.cap - sb.len > 2)
    {
        int n = craw_crx_report(sb.buf + sb.len, sb.cap - sb.len);
        if (n > 0) sb.len += n;
    }
    if (crx_cpu_copy)
    {
        r8_sb_append_str(&sb, "EDMAC test failed, frames copied by the CPU\n");
    }
    len = sb.len;

    clip_log_write(log, len);

    if (crx_stat.frames + crx_stat.bad)
    {
        NotifyBox(8000, "%dx%d: %d frames, %d bad, %d late\n%s: %s",
            res_x, res_y, crx_stat.frames, crx_stat.bad, crx_stat.late,
            f4k_used ? "4K full width" : "RAW DMA interrupt", synced ? "used" : f4k_used ? f4k_why() : crx_sync_why);
    }
}
