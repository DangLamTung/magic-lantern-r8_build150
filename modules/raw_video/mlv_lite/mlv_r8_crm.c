/* R8 .CRM file writers, audio integration & clip log helpers. */
#include "mlv_r8_internal.h"

/* ---- .CRM files, see crm_rec.h ---- */

#define CRM_SWITCH_LOG 8
static struct
{
    int ms, sound_ms, dram3_kb, sc;
} switch_log[CRM_SWITCH_LOG];
static int switch_count;

/* The clip itself: metadata from the MLV headers, which are filled in for every clip. */
REQUIRES(RawRecTask)
const char * crm_clip_init()
{
    memset(switch_log, 0, sizeof(switch_log));
    switch_count = 0;
    if (full_4k && !crx_size_fits) return f4k_why();
    if (full_4k && (full_4k_buffers < F4K_MIN_BUFFERS || !crm_mem))
    {
        static char reason[64];
        snprintf(reason, sizeof(reason), "memory: %d buffers, header %s, largest block %d MB",
                 full_4k_buffers, crm_mem ? "ok" : "none", full_4k_largest >> 20);
        return reason;
    }
    if (card_spanning) return "not with Card Spanning";
    if (pre_record || rec_trigger) return "not with Pre-record / Rec trigger";
    if (squeeze_factor != 1.0f) return "squeezed image, set Standby low res OFF";

    struct tm now;
    memset(&now, 0, sizeof(now));
    LoadCalendarFromRTC(&now);
    int full_year = now.tm_year >= 1900;        /* newer cameras: full year and month 1-12 */

    mlv_fill_expo(&expo_hdr, 0);
    mlv_fill_lens(&lens_hdr, 0);
    char lens_name[33];
    memcpy(lens_name, lens_hdr.lensName, 32);
    lens_name[32] = 0;

    struct crm_rec_info info = {
        .width = res_x,
        .height = res_y,
        .fps_x1000 = fps_get_current_x1000(),
        .expo = { expo_hdr.isoValue, (int) expo_hdr.shutterValue, lens_hdr.aperture },
        .focal_len = lens_hdr.focalLength,
        .lens_id = lens_hdr.lensID,
        .lens_name = lens_name,
        .year = now.tm_year + (full_year ? 0 : 1900),
        .month = now.tm_mon + (full_year ? 0 : 1),
        .day = now.tm_mday,
        .hour = now.tm_hour,
        .min = now.tm_min,
        .sec = now.tm_sec,
    };
    const char * err = crm_rec_init(crm_mem, &info);
    crm_rec_set_extra(dram3_carry_ibus, dram3_carry_size);
    return err;
}

/* Write the header and close the file. A file without frames is removed. */
REQUIRES(RawRecTask)
void crm_close_file(FILE **pf)
{
    if (*pf)
    {
        /* a failed write may have left something after the last frame */
        int64_t end = 0;
        if (clip_file_is_sc())
        {
            *pf = reopen_clip_for_header(*pf, chunk_filename[0]);
            if (*pf) end = FIO_SeekSkipFile(*pf, 0, SEEK_END);
        }
        else
        {
            end = FIO_SeekSkipFile(*pf, 0, SEEK_CUR);
        }
        if (*pf)
        {
            if (!crm_rec_finish(*pf, MAX(end, written_chunk[0])))
            {
                DBG_REASON("crm_rec_finish failed");
            }
            FIO_CloseFile(*pf);
        }
        else
        {
            DBG_REASON("file not opened again, no CRM header");
        }
    }
    else
    {
        DBG_REASON("file not opened again, no CRM header");
    }
    *pf = 0;

    if (!chunk_frame_count[0])
    {
        FIO_RemoveFile(chunk_filename[0]);
    }
    chunk_frame_count[0] = 0;
}

int crm_audio_write(FILE **pf, int *more, int which);
int64_t crm_write(FILE **pf, void *ptr, int dram_ch, int size, int is_sound);
static int crm_write_sound(FILE **pf, void *chunk, int bytes);
static int crm_sound_waits;         /* sound did not fit into the file any more */

/* This file is full: close it, continue in the next one. The clip keeps its name in
 * raw_movie_filename, for the log. */
REQUIRES(RawRecTask)
int crm_next_file(FILE **pf)
{
    int t_start = get_ms_clock();
    char first[RAW_MOVIE_FILENAME_SIZE];

    /* The sound of the last frames; the next file starts with the sound of its first frame.
     * Canon delivers it in blocks of half a second: wait for the block with the end. */
    int more;
    crm_sound_waits = 0;
    for (int ms = 0; ms < 1500 && audio_active && !crm_sound_waits && !crm_rec_sound_complete(); ms += more ? 0 : 20)
    {
        if (!crm_audio_write(pf, &more, CRM_SOUND_FILE)) break;
        if (!more) msleep(20);
    }

    crm_sound_waits = 0;
    crm_close_file(pf);

    /* Sound for the frames that are still in memory is in the old file. As much as fits is read
     * before the new file is created: that one is written in the card's speed class mode. */
    FILE * old = 0;
    if (crm_rec_carry_left() && (old = FIO_OpenFile(chunk_filename[0], O_RDONLY | O_SYNC)))
    {
        crm_rec_carry_load(old);
        if (crm_rec_carry_left()) crm_rec_carry_load_extra(old);
        /* More than fits in both areas (the card is far behind): the old file stays open, so the
         * new one is a normal one. */
        if (!crm_rec_carry_left())
        {
            FIO_CloseFile(old);
            old = 0;
        }
    }

    snprintf(first, sizeof(first), "%s", raw_movie_filename);
    snprintf(chunk_filename[0], sizeof(chunk_filename[0]), "%s", get_next_raw_movie_file_name());
    snprintf(raw_movie_filename, sizeof(first), "%s", first);       /* the same static buffer */

    FILE * f = old ? FIO_CreateFile(chunk_filename[0]) : create_clip_file(chunk_filename[0]);
    if (!f)
    {
        if (old) FIO_CloseFile(old);
        return 0;
    }
    int new_sc = clip_file_is_sc();

    written_chunk[0] = crm_rec_open(f);
    written_total[0] += written_chunk[0];
    if (!written_chunk[0])
    {
        drop_clip_file(f, chunk_filename[0]);
        if (old) FIO_CloseFile(old);
        return 0;
    }
    *pf = f;

    int bytes, ok = 1;
    int64_t offset;
    const void * sound;
    int carried = 0, dram3_bytes = 0;
    if (ok && (sound = crm_rec_carry(&bytes)))
    {
        offset = crm_write(pf, (void *) sound, 0, bytes, 1);
        ok = offset >= 0;
        if (ok)
        {
            crm_rec_carry_written(offset);
            carried += bytes;
        }
    }
    uint64_t ibus = 0;
    int extra = ok ? crm_rec_carry_extra(&ibus) : 0;
    if (ok && extra)
    {
        offset = crm_write(pf, (void *)(uint32_t) ibus, (int)(ibus >> 32), extra, 1);
        ok = offset >= 0;
        if (ok)
        {
            crm_rec_carry_written(offset);
            carried += extra;
            dram3_bytes += extra;
        }
    }
    if (ok && old) crm_rec_carry_load(old);
    while (ok && (sound = crm_rec_carry(&bytes)))
    {
        offset = crm_write(pf, (void *) sound, 0, bytes, 1);
        ok = offset >= 0;
        if (ok)
        {
            crm_rec_carry_written(offset);
            carried += bytes;
        }
        if (ok && old) crm_rec_carry_load(old);
    }
    if (old) FIO_CloseFile(old);

    /* no more sound will come: what could not be read becomes silence, so that the length is right */
    void * silence;
    while (ok && !audio_active && (silence = crm_rec_sound_chunk(&bytes, CRM_SOUND_ALL)))
    {
        ok = crm_write_sound(pf, silence, bytes) > 0;
    }

    if (switch_count < CRM_SWITCH_LOG)
    {
        switch_log[switch_count].ms = get_ms_clock() - t_start;
        switch_log[switch_count].sound_ms = carried / 192;
        switch_log[switch_count].dram3_kb = dram3_bytes / 1024;
        switch_log[switch_count].sc = new_sc;
        switch_count++;
    }
    return ok;
}

#define CRM_FAILED  (-1)
#define CRM_LATER   (-2)        /* sound: goes into the next file, which starts with a frame */

/* Returns the offset of the data in the file, or CRM_FAILED / CRM_LATER. */
REQUIRES(RawRecTask)
int64_t crm_write(FILE **pf, void *ptr, int dram_ch, int size, int is_sound)
{
    /* Canon's write stops at this size on the R8, with part of the data written (M24-1216,
     * M24-1341). So don't run into it, start the next file before. */
    const int64_t max_size = 0xFFFFFFFF;
    int64_t reserve = is_sound ? 0 : 1024 * 1024;       /* sound that comes before the next frames */

    if (!*pf) return CRM_FAILED;

    if (written_chunk[0] + size + reserve > max_size || (!is_sound && crm_rec_full()))
    {
        if (is_sound) return CRM_LATER;
        if (!crm_next_file(pf))
        {
            DBG_REASON("next file could not be started (card full?)");
            writing_queue_head = writing_queue_tail;
            return CRM_FAILED;
        }
    }

    int64_t offset = written_chunk[0];
    if (write_buffer(*pf, ptr, dram_ch, size, !is_sound) == size)
    {
        written_chunk[0] += size;
        written_total[0] += size;
        return offset;
    }
    DBG_REASON("write error (card full?)");

    writing_queue_head = writing_queue_tail;    /* give up on the remaining frames */
    return CRM_FAILED;
}

/* Save the slots from writing_queue[first] up to, not including, writing_queue[end]. */
static REQUIRES(RawRecTask)
int write_slots_now(FILE **pf, int first, int end, int group_size, int num_frames, int card_index)
{
    int slot = writing_queue[first];
    if (!crm_clip)
    {
        return write_frames(pf, slots[slot].ptr, slots[slot].dram_ch, group_size, num_frames, card_index);
    }

    int64_t offset = crm_write(pf, slots[slot].ptr, slots[slot].dram_ch, group_size, 0);
    if (offset < 0) return 0;

    int file_started = chunk_frame_count[0] > 0;
    for (int i = first; i != end; INC_MOD(i, COUNT(writing_queue)))
    {
        slot = writing_queue[i];
        if (slot < 0) continue;
        if (!slots[slot].is_meta)
        {
            if (!file_started) gyro_raw_file(chunk_filename[0], slots[slot].frame_number - 1);
            file_started = 1;
            crm_rec_add_frame(slots[slot].crm_number, offset, slot_crx_bytes[slot]);
        }
        offset += slots[slot].size;
    }
    dbg_frames_written += num_frames;
    chunk_frame_count[0] += num_frames;
    return 1;
}

REQUIRES(RawRecTask)
int write_slots(FILE **pf, int first, int end, int group_size, int num_frames, int card_index)
{
    int before = crx_status.rec;
    int dram3 = slots[writing_queue[first]].dram_ch;
    crx_status.write_kb = group_size / 1024;
    rec_step(REC_STEP_WRITE);
    int t0 = get_ms_clock();
    if (card_index == 0)
    {
        int queue = MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue));
        write_log_sample(&write_log, t0, queue, crx_stat.late);
    }
    int ok = write_slots_now(pf, first, end, group_size, num_frames, card_index);
    if (card_index == 0) write_log_add(&write_log, t0, get_ms_clock(), group_size / 1024, dram3);
    rec_step(before);
    return ok;
}

/* one line for the clip log */
REQUIRES(RawRecTask)
int write_log_text(char * buf, int size)
{
    const struct write_log * w = &write_log;
    int len = snprintf(buf, size, "write speed (0.1 MiB/s) per %d s:", WRITE_LOG_PERIOD_MS / 1000);
    int last = WRITE_LOG_PERIODS - 1;
    while (last > 0 && !w->ms[last]) last--;
    for (int i = 0; i <= last && len < size - 1; i++)
    {
        len += snprintf(buf + len, size - len, " %d", write_log_speed(w->kb[i], w->ms[i]));
    }
    len = MIN(len, size - 1);
    len += snprintf(buf + len, size - len,
        "; from normal memory %d MB at %d, DRAM Ch3 %d MB at %d; slowest write %d KB in %d ms, %d ms after the start\n",
        w->mem_kb[0] / 1024, write_log_speed(w->mem_kb[0], w->mem_ms[0]),
        w->mem_kb[1] / 1024, write_log_speed(w->mem_kb[1], w->mem_ms[1]),
        w->slowest_kb, w->slowest_ms, w->slowest_at);
    return MIN(len, size - 1);
}

static int log_len_add(int len, int n, int size)
{
    if (n < 0) n = 0;
    if (len > size - 1) len = size - 1;
    if (n > size - 1 - len) return size - 1;
    return len + n;
}

/* more lines for the clip log: sound writes, wait, queue and repeated frames per period */
REQUIRES(RawRecTask)
int write_log_detail(char * buf, int size)
{
    if (!buf || size <= 0) return 0;
    const struct write_log * w = &write_log;
    int len = 0;
    int n;

    n = snprintf(buf + len, (size_t)(size - len), "sound writes: %d, %d KB, %d ms, slowest %d ms\n",
                 w->sound_count, w->sound_total_kb, w->sound_total_ms, w->sound_slowest_ms);
    len = log_len_add(len, n, size);

    int last = WRITE_LOG_PERIODS - 1;
    while (last > 0 && !w->ms[last]) last--;

    n = snprintf(buf + len, (size_t)(size - len), "sound ms per %d s:", WRITE_LOG_PERIOD_MS / 1000);
    len = log_len_add(len, n, size);
    for (int i = 0; i <= last; i++)
    {
        n = snprintf(buf + len, (size_t)(size - len), " %d", w->sound_ms[i]);
        len = log_len_add(len, n, size);
    }
    n = snprintf(buf + len, (size_t)(size - len), "\n");
    len = log_len_add(len, n, size);

    n = snprintf(buf + len, (size_t)(size - len), "wait ms per %d s:", WRITE_LOG_PERIOD_MS / 1000);
    len = log_len_add(len, n, size);
    for (int i = 0; i <= last; i++)
    {
        n = snprintf(buf + len, (size_t)(size - len), " %d", w->wait_ms[i]);
        len = log_len_add(len, n, size);
    }
    n = snprintf(buf + len, (size_t)(size - len), "\n");
    len = log_len_add(len, n, size);

    n = snprintf(buf + len, (size_t)(size - len), "frames waiting per %d s (max):", WRITE_LOG_PERIOD_MS / 1000);
    len = log_len_add(len, n, size);
    for (int i = 0; i <= last; i++)
    {
        n = snprintf(buf + len, (size_t)(size - len), " %d", w->queue[i]);
        len = log_len_add(len, n, size);
    }
    n = snprintf(buf + len, (size_t)(size - len), "\n");
    len = log_len_add(len, n, size);

    n = snprintf(buf + len, (size_t)(size - len), "repeated per %d s:", WRITE_LOG_PERIOD_MS / 1000);
    len = log_len_add(len, n, size);
    int late = 0;
    for (int i = 0; i <= last; i++)
    {
        int now = (w->ms[i] || w->kb[i]) ? w->late[i] : late;
        n = snprintf(buf + len, (size_t)(size - len), " %d", now - late);
        len = log_len_add(len, n, size);
        late = now;
    }
    n = snprintf(buf + len, (size_t)(size - len), "\n");
    len = log_len_add(len, n, size);

    for (int i = 0; i < switch_count; i++)
    {
        n = snprintf(buf + len, (size_t)(size - len),
                     "file switch %d: %d ms, sound carried %d ms (%d KB in DRAM Ch3), card video mode %s\n",
                     i + 1, switch_log[i].ms, switch_log[i].sound_ms, switch_log[i].dram3_kb,
                     switch_log[i].sc ? "yes" : "no");
        len = log_len_add(len, n, size);
    }
    return len;
}

/* after REC: add to ML/LOGS/M23-1136.LOG, named after the clip. Append, as names repeat
 * every month. Clips that did not start have no name and are only in RAWREC.LOG. */
void log_append(const char * path, const char * text, int len)
{
    FILE * f = FIO_CreateFileOrAppend(path);
    if (f)
    {
        FIO_WriteFile(f, text, len);
        FIO_CloseFile(f);
    }
}

REQUIRES(RawRecTask)
const char * clip_name()
{
    static char name[16];
    const char * p = raw_movie_filename;
    if (!p || !p[0]) return "(no clip)";

    for (const char * q = p; *q; q++)
    {
        if (*q == '/') p = q + 1;
    }
    int len = 0;
    while (p[len] && p[len] != '.' && len < (int) sizeof(name) - 1)
    {
        name[len] = p[len];
        len++;
    }
    name[len] = 0;
    return name;
}

REQUIRES(RawRecTask)
void clip_log_write(const char * text, int len)
{
    char path[48];
    int has_clip = raw_movie_filename && raw_movie_filename[0];
    snprintf(path, sizeof(path), "ML/LOGS/%s.LOG", has_clip ? clip_name() : "RAWREC");
    log_append(path, text, len);
}

/* Canon's temperatures (TemperatureSvc, R8 1.5.0): the structure at *(0x61DC), in 1/16 degree C, read only.
 * 46: six sensors, 58: outside, 90 and 92: degrees left for the electronics and for the housing.
 * At 0 left Canon switches the camera off. */
static int heat_text(char * buf, int size)
{
    if (!crx_supported) return 0;
    uint32_t p = *(volatile uint32_t *) 0x61DC;
    if (p < 0x100000 || p >= 0x40000000 || (p & 3)) return 0;
    const volatile int16_t * now = (void *)(p + 0x46);
    const volatile int16_t * outside = (void *)(p + 0x58);
    const volatile int16_t * left = (void *)(p + 0x90);
    for (int i = 0; i < 6; i++)
    {
        if (now[i] < -30 * 16 || now[i] > 120 * 16) return 0;
    }
    return snprintf(buf, size, "; sensors %d %d %d %d %d %d C, outside %d C, left before power-off: electronics %d C, housing %d C",
                    now[0] / 16, now[1] / 16, now[2] / 16, now[3] / 16, now[4] / 16, now[5] / 16,
                    outside[0] / 16, left[0] / 16, left[1] / 16);
}

/* Written when REC ends, before the frames in memory are saved: the other lines come after that, and
 * are missing if the camera goes off before (M01-0126). */
REQUIRES(RawRecTask)
void stop_log(void)
{
    char buf[320];
    int n = snprintf(buf, sizeof(buf), "stopped after %d s: %s; %d frames waiting, live view %d, battery %d",
                     (get_ms_clock() - write_log.start_ms) / 1000, dbg_reason_txt,
                     MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue)), lv, battery_level_bars);
    n = MIN(n, (int) sizeof(buf) - 2);
    n += heat_text(buf + n, sizeof(buf) - 1 - n);
    n = MIN(n, (int) sizeof(buf) - 2);
    buf[n++] = '\n';
    clip_log_write(buf, n);
}

const char * audio_refused()
{
    if (!audio_supported) return "not available on this camera";
    if (use_h264_proxy() || RECORDING_H264) return "sound is in the H.264 file";
    if (card_spanning) return "not with Card Spanning";
    /* these leave out frames; the sound would go on */
    if (pre_record || rec_trigger) return "not with Pre-record / Rec trigger";
    return r8_audio_check();
}

/* After init_mlv_chunk_headers (time 0 is set there), before the headers are written.
 * If there is no sound, the video is recorded anyway. */
REQUIRES(RawRecTask)
void audio_start()
{
    audio_clip = 0;
    audio_active = 0;
    audio_first_vidf = 0;
    chunk_audio_count = 0;

    if (!mlv_audio)
        return;

    const char * why = audio_refused();
    if (!why) why = r8_audio_start(mlv_start_timestamp);
    if (why)
    {
        char msg[80];
        int len = snprintf(msg, sizeof(msg), "AUDIO off: %s\n", why);
        clip_log_write(msg, MIN(len, (int) sizeof(msg) - 1));
        NotifyBox(5000, "MLV without sound:\n%s", why);
        return;
    }
    audio_clip = audio_active = 1;

    memset(&wavi_hdr, 0, sizeof(wavi_hdr));
    mlv_set_type((mlv_hdr_t *)&wavi_hdr, "WAVI");
    mlv_set_timestamp((mlv_hdr_t *)&wavi_hdr, mlv_start_timestamp);
    wavi_hdr.blockSize = sizeof(mlv_wavi_hdr_t);
    wavi_hdr.format = 1;        /* PCM */
    wavi_hdr.channels = 2;
    wavi_hdr.samplingRate = 48000;
    wavi_hdr.bytesPerSecond = 48000 * 4;
    wavi_hdr.blockAlign = 4;
    wavi_hdr.bitsPerSample = 16;

    for (int i = 0; i < CARD_COUNT; i++)
        file_hdr[i].audioClass = 1;     /* WAV */
}

/* 1 = written, 0 = has to wait for the next file, -1 = writing failed */
REQUIRES(RawRecTask)
static int crm_write_sound(FILE **pf, void *chunk, int bytes)
{
    int t0 = get_ms_clock();
    int64_t offset = crm_write(pf, chunk, 0, bytes, 1);
    crm_sound_waits = offset == CRM_LATER;
    if (offset < 0) return offset == CRM_LATER ? 0 : -1;
    int t1 = get_ms_clock();
    write_log_add_sound(&write_log, t0, t1, bytes / 1024);
    writing_time[0] += t1 - t0;
    crm_rec_sound_written(offset);
    return 1;
}

/* audio_write for .CRM: chunks of sound between the frames.
 * which: CRM_SOUND_FULL during the clip, _FILE at the end of a file, _ALL at the end of the clip */
REQUIRES(RawRecTask)
int crm_audio_write(FILE **pf, int *more, int which)
{
    *more = 0;
    if (!audio_active || !crm_rec_sound_ready())
        return 1;

    while (1)
    {
        /* what is left of the last block, before r8_audio_block() reuses its memory */
        int bytes;
        void * chunk;
        while ((chunk = crm_rec_sound_chunk(&bytes, which == CRM_SOUND_FILE ? CRM_SOUND_FILE : CRM_SOUND_FULL)))
        {
            int rc = crm_write_sound(pf, chunk, bytes);
            if (rc <= 0) { *more = 0; return rc == 0; }
        }
        if (*more || (which == CRM_SOUND_FILE && crm_rec_sound_complete())) return 1;

        int size;
        mlv_audf_hdr_t * block = r8_audio_block(&size);
        if (!block)
        {
            if (which != CRM_SOUND_FULL)
            {
                int flushed = 0;
                while ((chunk = crm_rec_sound_chunk(&bytes, CRM_SOUND_ALL)))
                {
                    int rc = crm_write_sound(pf, chunk, bytes);
                    if (rc <= 0) return rc == 0;
                    flushed = 1;
                }
                if (flushed) { *more = 0; return 1; }
            }
            return 1;
        }

        int skip = sizeof(mlv_audf_hdr_t) + block->frameSpace;
        int us = (int)((int64_t) block->timestamp - (int64_t) audio_first_vidf);
        crm_rec_sound_put((void *) block + skip, size - skip, us);
        chunk_audio_count++;
        *more = 1;
    }
}

/* write one block of sound, if there is one. Returns 0 if writing failed. */
REQUIRES(RawRecTask)
int audio_write(FILE **pf, int *more, int end)
{
    if (crm_clip)
        return crm_audio_write(pf, more, end ? CRM_SOUND_ALL : CRM_SOUND_FULL);

    int size;
    void * block = audio_active ? r8_audio_block(&size) : 0;
    *more = block != 0;
    if (!block)
        return 1;

    int t0 = get_ms_clock();
    if (!write_frames(pf, block, 0, size, 0, 0))
        return 0;
    writing_time[0] += get_ms_clock() - t0;
    chunk_audio_count++;
    return 1;
}

/* Stop the sound and write what is left (f = NULL: throw it away). Can be called again.
 * Before PauseLiveView: Canon switches its level meter off there. */
REQUIRES(RawRecTask)
void audio_finish(FILE **pf)
{
    if (!audio_active)
        return;

    r8_audio_stop();
    int more = 1;
    while (pf && more)
    {
        if (!audio_write(pf, &more, 1))
            break;
        if (crm_clip && crm_sound_waits)
        {
            /* the file is full, and Canon's memory with the rest of the sound is gone soon */
            if (!crm_next_file(pf)) break;
            more = 1;
        }
    }
    r8_audio_end();
    audio_active = 0;
}
