/** Gyro log for RAW clips of mlv_lite (MLV and CRM). See docs/GYRO.md, "RAW video".
 *
 * Canon doesn't record here: there is no MP4, no timecode and no REC property. mlv_lite reports each
 * RAW frame instead (r8_gyro_raw.h), and gives us a few MB of its own frame memory, because it holds
 * all the rest. The IMU sampler and the sensor spy are the ones of the MP4 log; the other hooks are
 * not needed. Nothing is written to the card before the clip is closed. */

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <timer.h>
#include <fio-ml.h>
#include "gyro_hooks.h"
#include "gyro_raw.h"

#define GYRO_RAW_API(type) type
#include "../r8_common/r8_gyro_raw.h"

#define RAW_IMU_MAX     240000u     /* 4 min at 1 kHz */
#define RAW_FRAMES_MAX  8192u       /* 4.5 min at 30p */
#define RAW_TEXT_SIZE   65536u      /* gp_write_rows() needs this much */
#define RAW_FILES_MAX   8           /* a .CRM file ends at 4 GB */

/* The full picture of the 1:1 readout, measured in 4K25 MP4 clips against the picture (12-27): about
 * 16 ms for 3388 rows. The middle row is half of the timer gap (5,9) -> (5,10) after the start. */
#define FULL_ROWS       3388
#define FULL_ROWS_US    16000
#define GAP_MIN_US      13500
#define GAP_MAX_US      14500

#define DEFAULT_EXPOSURE_US 20000

struct raw_log
{
    struct gyro_raw_info info;
    uint32_t ev_n;
    int first, last;                /* frame numbers of the clip, -1 = none yet */
    uint32_t seq0;                  /* sensor frame of number 0 */
    int renumbered;                 /* frames where that changed */
    int files;
    struct { char path[48]; int first; } file[RAW_FILES_MAX];
    char line[640];
};

static struct raw_log *rl;          /* at the start of the block from mlv_lite */
static struct gyro_raw_ev *ev;
static char *text;
static struct sync_imu *imu;
static volatile int running;
static char result[96];

int gyro_raw_bytes(void)
{
    if (!gp_auto_rec) return 0;
    return sizeof(struct raw_log) + 64 + RAW_TEXT_SIZE +
           RAW_FRAMES_MAX * (sizeof(struct gyro_raw_vd) + sizeof(struct gyro_raw_ev)) +
           RAW_IMU_MAX * sizeof(struct sync_imu);
}

const char *gyro_raw_start(void *mem, int size, const struct gyro_raw_info *info)
{
    result[0] = 0;
    int fixed = gyro_raw_bytes() - (int)(RAW_IMU_MAX * sizeof(struct sync_imu));
    int cap = (size - fixed) / (int)sizeof(struct sync_imu);
    if (!mem || cap < 5000) return "no memory";

    const char *why = gp_raw_begin();
    if (why) return why;

    uint8_t *p = (uint8_t *)(((uintptr_t)mem + 7u) & ~(uintptr_t)7);
    rl = (struct raw_log *)p;
    p += (sizeof(struct raw_log) + 7u) & ~7u;
    gp_raw_vd = (struct gyro_raw_vd *)p;
    p += RAW_FRAMES_MAX * sizeof(struct gyro_raw_vd);
    ev = (struct gyro_raw_ev *)p;
    p += RAW_FRAMES_MAX * sizeof(struct gyro_raw_ev);
    text = (char *)p;
    p += RAW_TEXT_SIZE;
    imu = (struct sync_imu *)p;

    memset(rl, 0, sizeof(*rl));
    rl->info = *info;
    rl->first = rl->last = -1;
    gp_raw_vd_n = 0;
    gp_raw_vd_cap = RAW_FRAMES_MAX;

    if (!gp_raw_sample(imu, MIN((uint32_t)cap, RAW_IMU_MAX)))
    {
        gp_raw_end();
        rl = 0;
        return "sensor events or timer not available";
    }
    GP_DMB();
    running = 1;
    return 0;
}

void gyro_raw_event(uint32_t seq)
{
    uint32_t tv = GET_DIGIC_TIMER();
    if (!running) return;
    uint32_t n = rl->ev_n;
    if (n >= RAW_FRAMES_MAX) return;
    ev[n].seq = seq;
    ev[n].t_us = gp_sync_now_us(tv);
    GP_DMB();
    rl->ev_n = n + 1u;
}

void gyro_raw_saved(int number, uint32_t seq)
{
    if (!running) return;
    uint32_t seq0 = seq - (uint32_t)number;
    if (rl->first < 0)
    {
        rl->first = number;
        rl->seq0 = seq0;
    }
    else if (seq0 != rl->seq0) rl->renumbered++;
    rl->last = number;
}

void gyro_raw_file(const char *path, int number)
{
    if (!rl || rl->files >= RAW_FILES_MAX) return;
    snprintf(rl->file[rl->files].path, sizeof(rl->file[0].path), "%s", path);
    rl->file[rl->files].first = number;
    rl->files++;
}

void gyro_raw_stop(void)
{
    if (!running) return;
    running = 0;
    GP_DMB();
    gp_raw_sample_stop();
}

const char *gyro_raw_result(void)
{
    return result[0] ? result : 0;
}

/* "A:/DCIM/100CANON/M27-2330.CRM" -> name with extension, and its length without */
static const char *base_name(const char *path, int *len)
{
    const char *name = path;
    for (const char *q = path; *q; q++) if (*q == '/') name = q + 1;
    *len = 0;
    while (name[*len] && name[*len] != '.') (*len)++;
    return name;
}

/* Sensor and RAW events, to check the match against the picture on a computer */
static void write_events(const char *name, int len)
{
    char path[48];
    snprintf(path, sizeof(path), "ML/LOGS/%s", name);
    snprintf(path + 8 + len, sizeof(path) - 8 - len, ".SYNC");
    FILE *f = FIO_CreateFile(path);
    if (!f) return;
    int used = snprintf(text, 512, "# RAW clip. SENS,<start of readout us>,<5,10 us or 0>  RAWF,<sensor frame>,<us>\n"
                        "# source %d, frame %d = sensor frame %d\n",
                        rl->info.source, rl->first, (int)(rl->seq0 + (uint32_t)rl->first));
    for (uint32_t i = 0; i < gp_raw_vd_n + rl->ev_n; i++)
    {
        uint32_t k = i - gp_raw_vd_n;
        if (used > (int)RAW_TEXT_SIZE - 64)
        {
            FIO_WriteFile(f, text, used);
            used = 0;
        }
        if (i < gp_raw_vd_n)
            used += snprintf(text + used, 63, "SENS,%d,%d\n", (int)gp_raw_vd[i].t_us, (int)gp_raw_vd[i].done_us);
        else
            used += snprintf(text + used, 63, "RAWF,%d,%d\n", (int)ev[k].seq, (int)ev[k].t_us);
    }
    FIO_WriteFile(f, text, used);
    FIO_CloseFile(f);
}

/* One file of the clip. Returns the length of the text for the clip log. */
static int write_file(int i, char *out, int size)
{
    const char *path = rl->file[i].path;
    int first = rl->file[i].first;
    int last = i + 1 < rl->files ? rl->file[i + 1].first - 1 : rl->last;
    int frames = last - first + 1;
    int source = rl->info.source;
    int exact = source == GYRO_RAW_DMA;

    char why[96], ewhy[64];
    struct gyro_raw_match m;
    int ok = gyro_raw_find(gp_raw_vd, gp_raw_vd_n, ev, rl->ev_n, rl->seq0 + (uint32_t)first,
                           frames > 0 ? (uint32_t)frames : 0, exact, &m, why, sizeof(why));
    int len;
    const char *name = base_name(path, &len);

    if (i == 0) write_events(name, len);
    if (!m.vd0_us)
    {
        snprintf(result, sizeof(result), "Gyro: no file, %s", why);
        return snprintf(out, size, "GYRO %s: no file: %s\n", name, why);
    }

    int gap_ok = m.gap_us >= GAP_MIN_US && m.gap_us <= GAP_MAX_US;
    int middle = gyro_raw_middle((int)m.gap_us / 2, FULL_ROWS_US, FULL_ROWS, gap_ok ? rl->info.centre : 0);
    int readout = gap_ok ? rl->info.rows * FULL_ROWS_US / FULL_ROWS : (int)m.gap_us;
    uint32_t period = m.period_us ? m.period_us : 40000u;
    uint32_t exposure = gp_clip_exposure_us(ewhy, sizeof(ewhy));

    if (ok && rl->renumbered) { ok = 0; snprintf(why, sizeof(why), "frame numbers changed %d times", rl->renumbered); }
    if (ok && !gap_ok) { ok = 0; snprintf(why, sizeof(why), "sensor timer %d us, need ~14000", (int)m.gap_us); }
    if (ok && ewhy[0]) { ok = 0; snprintf(why, sizeof(why), "%s", ewhy); }
    if (!exposure) exposure = MIN(DEFAULT_EXPOSURE_US, period);

    uint32_t start = m.vd0_us + (uint32_t)(gp_raw_shift * (int)period + middle) - exposure / 2u;
    uint32_t end = start + (uint32_t)MAX(frames, 1) * period + (uint32_t)readout;
    uint32_t n = gp_sync_imu_n;
    int full = 0;
    if (n >= 2u && imu[n - 1u].t_us < end + 500u && n >= gp_raw_imu_cap)
    {
        full = 1;                   /* longer than the log: the file ends earlier */
        end = imu[n - 1u].t_us - 500u;
    }
    char iwhy[96];
    int covered = gyro_check_imu_ring(imu, gp_raw_imu_cap, 0, n, 0, start, end, 20000u, iwhy, sizeof(iwhy));
    if (!covered && ok) { ok = 0; snprintf(why, sizeof(why), "%s", iwhy); }

    static const char tmp[] = "ML/LOGS/GYRO_SYN.TMP";
    char dst[64];
    const char *rel = path[1] == ':' && path[2] == '/' ? path + 3 : path;
    snprintf(dst, sizeof(dst), "%s", rel);
    char *dot = strrchr(dst, '.');
    if (!dot) dot = dst + strlen(dst);
    snprintf(dot, sizeof(dst) - (dot - dst), ok ? ".GCSV" : "_RAW.GCSV");

    uint32_t rows = 0;
    int usable = n >= 2u && start > imu[0].t_us + 1000u && start < imu[n - 1u].t_us && start < end;
    FILE *f = usable ? FIO_CreateFile(tmp) : 0;
    if (f)
    {
        int h = snprintf(rl->line, sizeof(rl->line),
            "GYROFLOW IMU LOG\n"
            "version,1.3\n"
            "id,canon_eos_r8_gyro_probe\n"
            "orientation,yxz\n"
            "vendor,Canon\n"
            "videofilename,%s\n"
            "frame_readout_time,%d.%03d000\n"
            "frame_readout_direction,0\n"
            "tscale,0.000001\n"
            "gscale,0.000174532925\n"
            "ascale,0.00006103515625\n"
            "sync,%s\n"
            "exposure_us,%d\n"
            "frame_period_us,%d\n"
            "raw_event_delay_us,%d;%d\n"
            "t,gx,gy,gz,ax,ay,az,frame\n",
            name, readout / 1000, readout % 1000, ok ? "sensor" : why,
            (int)exposure, (int)period, m.delay_min, m.delay_max);
        h = MIN(h, (int)sizeof(rl->line) - 1);
        if (FIO_WriteFile(f, rl->line, h) == h)
            rows = gp_write_rows(f, text, gp_raw_imu_cap, n, start, end, period);
        FIO_CloseFile(f);
        if (rows)
        {
            FIO_RemoveFile(dst);
            if (FIO_RenameFile(tmp, dst) != 0) rows = 0;
        }
        if (!rows) FIO_RemoveFile(tmp);
    }

    if (!rows)
        snprintf(result, sizeof(result), "Gyro: file not written");
    else if (ok)
        snprintf(result, sizeof(result), "Gyro: %d s saved%s", (int)(rows / 1000u), full ? ", log was full" : "");
    else
        snprintf(result, sizeof(result), "Gyro NOT synced: %s", why);

    return snprintf(out, size,
        "GYRO %s: %s, %d rows%s; %s\n"
        " frames %d..%d, log has %d; sensor frame %d, start %d us, period %d, timer gap %d, RAW event %d..%d us after it; "
        "exposure %d, readout %d, middle %d (centre %d rows); t0 = %d us; source %d, shift %d\n",
        name, ok ? "synced" : "NOT synced", (int)rows, full ? " (log was full)" : "", ok ? "all checks passed" : why,
        first, last, (int)m.frames, (int)(rl->seq0 + (uint32_t)first), (int)m.vd0_us, (int)period, (int)m.gap_us,
        m.delay_min, m.delay_max, (int)exposure, readout, middle, rl->info.centre, (int)start, source, gp_raw_shift);
}

int gyro_raw_finish(const char *path, char *out, int size)
{
    int len = 0;
    if (!rl)
    {
        result[0] = 0;      /* this clip had no log: don't show the text of the one before */
        return 0;
    }
    gyro_raw_stop();

    if (path && path[0] && rl->first >= 0)
    {
        if (!rl->files) gyro_raw_file(path, rl->first);
        for (int i = 0; i < rl->files; i++)
            len = MIN(len + write_file(i, out + len, size - len), size - 1);
    }
    gp_raw_end();
    rl = 0;
    return len;
}
