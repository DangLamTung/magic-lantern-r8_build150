#ifndef _crx_status_h_
#define _crx_status_h_

/** What is a CRX clip doing right now, and did it stop making progress?
 *
 * Both stages of a clip note their current step here: compress_task (encoder, EDMAC) and
 * the writer. A small task shows them on the LCD five times per second, so that a photo
 * tells where the camera stopped, and it ends the clip if compress_task hangs: the frames
 * already written then still get their header.
 *
 * Also collects the write speed over the clip: the average alone does not tell a slow
 * card from one that slowed down after some time.
 *
 * No camera calls in here.
 */

#include <stdint.h>

#define CRX_STUCK_MS        2500    /* longer than the encoder timeout (1 s) and all copies */

/* compress_task; from CRX_STEP_COPY on: piece number of the frame */
enum { CRX_STEP_IDLE, CRX_STEP_ENCODE, CRX_STEP_RELEASE, CRX_STEP_STORE, CRX_STEP_COPY };

/* writer */
enum { REC_STEP_WAIT, REC_STEP_WRITE, REC_STEP_END, REC_STEP_PAUSE_LV, REC_STEP_FLUSH, REC_STEP_HEADER, REC_STEP_LOG };
static const char * const rec_step_name[] = { "wait", "WRITE", "end", "pause LV", "flush", "header", "log" };

struct crx_status
{
    volatile int step, step_ms;     /* compress_task, and since when */
    volatile int rec, rec_ms;       /* writer */
    volatile int write_kb;          /* the write in progress, or the last one */
};

static inline void crx_step_text(int step, char * out)
{
    static const char name[] = "-ERS";
    int n = step - CRX_STEP_COPY;
    int i = 0;
    if (n < 0)
    {
        out[i++] = name[step];
    }
    else
    {
        out[i++] = 'C';
        if (n > 9) out[i++] = '0' + n / 10 % 10;
        out[i++] = '0' + n % 10;
    }
    out[i] = 0;
}

/* ---- is compress_task alive? ---- */

struct crx_watch
{
    int done, since;
};

/* done: number of frames that left compress_task, whatever the result */
static inline int crx_watch_stuck(struct crx_watch * w, int recording, int done, int now)
{
    if (!recording || done != w->done)
    {
        w->done = done;
        w->since = now;
        return 0;
    }
    return now - w->since > CRX_STUCK_MS;
}

/* ---- write speed ---- */

#define WRITE_LOG_PERIOD_MS 5000
#define WRITE_LOG_PERIODS   72

struct write_log
{
    int start_ms;
    int kb[WRITE_LOG_PERIODS], ms[WRITE_LOG_PERIODS];   /* the last one holds all the rest */
    int sound_kb[WRITE_LOG_PERIODS], sound_ms[WRITE_LOG_PERIODS];
    int wait_ms[WRITE_LOG_PERIODS];
    int queue[WRITE_LOG_PERIODS];                       /* largest number of frames waiting */
    int late[WRITE_LOG_PERIODS];                        /* crx_stat.late at the last sample */
    int sound_count, sound_total_kb, sound_total_ms, sound_slowest_ms;
    int mem_kb[2], mem_ms[2];                           /* normal memory, DRAM Ch3 */
    int slowest_ms, slowest_kb, slowest_at;
};

static inline int write_log_period(const struct write_log * w, int t)
{
    int i = (t - w->start_ms) / WRITE_LOG_PERIOD_MS;
    if (i < 0) i = 0;
    if (i >= WRITE_LOG_PERIODS) i = WRITE_LOG_PERIODS - 1;
    return i;
}

static inline void write_log_add(struct write_log * w, int t0, int t1, int kb, int dram3)
{
    int ms = t1 - t0;
    int i = write_log_period(w, t0);
    w->kb[i] += kb;
    w->ms[i] += ms;
    w->mem_kb[dram3 ? 1 : 0] += kb;
    w->mem_ms[dram3 ? 1 : 0] += ms;
    if (ms > w->slowest_ms)
    {
        w->slowest_ms = ms;
        w->slowest_kb = kb;
        w->slowest_at = t0 - w->start_ms;
    }
}

static inline void write_log_add_sound(struct write_log * w, int t0, int t1, int kb)
{
    int ms = t1 - t0;
    int i = write_log_period(w, t0);
    w->sound_kb[i] += kb;
    w->sound_ms[i] += ms;
    w->sound_count++;
    w->sound_total_kb += kb;
    w->sound_total_ms += ms;
    if (ms > w->sound_slowest_ms) w->sound_slowest_ms = ms;
}

static inline void write_log_add_wait(struct write_log * w, int t0, int t1)
{
    w->wait_ms[write_log_period(w, t0)] += t1 - t0;
}

static inline void write_log_sample(struct write_log * w, int t, int queue, int late)
{
    int i = write_log_period(w, t);
    if (queue > w->queue[i]) w->queue[i] = queue;
    w->late[i] = late;
}

/* MiB/s times 10 */
static inline int write_log_speed(int kb, int ms)
{
    return ms > 0 ? (int) ((int64_t) kb * 10000 / 1024 / ms) : 0;
}

#endif /* _crx_status_h_ */
