/** gyroprb: gyro and accelerometer log for Gyroflow, EOS R8 1.5.0. See docs/GYRO.md.
 *
 * With "Auto log on REC" ON (default: OFF), gyroprb keeps its ring buffers armed in RAM
 * while the camera is in Movie LiveView (ZERO FIO during standby and active REC). They are
 * freed when the camera leaves Movie LiveView or the option is switched off.
 * An HPTimer interrupt reads the IMU block (0xD9005000) every 500 us and keeps the
 * samples that changed in a RAM ring (~90 s at 2 kHz). Hooks on Canon's own functions
 * capture frame timing into RAM ring buffers:
 *
 *   SensorDriverState transitions (*0x16030)   (5,9) start and (5,10) end of the readout timer
 *   EISSyncTimer0/1, their caller 0xE0A3A1A4   once per frame, with Canon's frame counter
 *   MP4W_AppendTimeCode, MVR_TimeCodeCountCBR  timecode of each recorded frame
 *
 * After REC stops and Canon finalizes the MP4, sync_compute_anchor() checks all gates.
 * If every check passes (4K or Open Gate at 25p, one REC, expected sensor timing, known
 * exposure), MVI_xxxx.GCSV is written atomically next to the MP4 with t = 0 at frame 0.
 * Otherwise MVI_xxxx_RAW.GCSV and ML/LOGS/MVI_xxxx.SYNC are written with the reason.
 *
 * RAW video (mlv_lite) has no MP4 and none of these hooks: see gyro_raw.c.
 *
 * Two clocks: SENS/EIS/CALLER/MP4TC/MVRTC/IMU rows use sync_now_us() (seqlock-protected
 * IMU clock); VSYNC/REC rows use get_us_clock()-sync_t0.
 * Hooks and interrupts only read registers and write to RAM; files are written by tasks
 * after REC finishes.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <stdio.h>
#include <string.h>
#include <timer.h>
#include <stdarg.h>
#include <fio-ml.h>
#include <propvalues.h>
#include <property.h>
#include <tasks.h>
#include <patch.h>
#include <fileprefix.h>
#include "gyro_sync_math.h"

/* Data memory barrier for ARMv5 module builds (no dmb mnemonic). */
#define GP_DMB() __asm__ __volatile__ ("mcr p15, 0, %0, c7, c10, 5" :: "r" (0) : "memory")

/* R8: CBR_VSYNC only ticks if ml_lv_tick_start() was called (raw_lv_enable or us).
 * Without raw LV (normal Canon MP4 recording) it does not run on its own. */
extern void ml_lv_tick_start(void);
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern WEAK_FUNC(ret_0) uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                                       void *entry, void *arg, void **stack_mem);

#define IS_BLOCK        0xD9005000u
#define OFF_ACCEL_X     0xAE
#define OFF_ACCEL_Y     0xB0
#define OFF_ACCEL_Z     0xB2
#define OFF_ACCEL_X_RAW 0xB4
#define OFF_ACCEL_Y_RAW 0xB6
#define OFF_ACCEL_Z_RAW 0xB8
#define OFF_GYRO_PITCH  0x44
#define OFF_GYRO_YAW    0x48
#define OFF_GYRO_ROLL   0x4C

#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_strbuf.h"
#include "../r8_common/r8_fio.h"

#define PROBE_LOG       "ML/LOGS/GYRO_PROBE.LOG"

CONFIG_INT("gyro_probe.sync_us", gp_sync_us, 500); /* HPTimer IMU sample period (us) */
CONFIG_INT("gyro_probe.sync_sensor", gp_sync_sensor, 1); /* 1 = SensorDriverState spy (true HW readout events); 0 = skip */
CONFIG_INT("gyro_probe.sync_eis", gp_sync_eis, 1);       /* 1 = capture EIS timer callbacks (EISSyncTimer0/1) */
CONFIG_INT("gyro_probe.auto_rec", gp_auto_rec, 0);       /* 1 = always armed in Movie LV; takes ~3.9 MB of shoot memory and the MMU pages of the hooks */
static CONFIG_INT("gyro_probe.save_sync", gp_save_sync, 0);     /* 0 = write .SYNC only on RAW fallback; 1 = always */
static CONFIG_INT("gyro_probe.anchor_shift", gp_anchor_shift, -1); /* frames added to MVRTC-derived vt0; -1 confirmed for Open Gate 25p */
static CONFIG_INT("gyro_probe.exposure_us", gp_exposure_us, 0); /* 0 = MP4 EXIF; >0 = explicit exposure for tests (20000 = 1/50) */
CONFIG_INT("gyro_probe.raw_shift", gp_raw_shift, 0);     /* RAW clips: frames added to the match, for tests */
static CONFIG_INT("gyro_probe.bias_x", gyro_bias_x, 0);
static CONFIG_INT("gyro_probe.bias_y", gyro_bias_y, 0);
static CONFIG_INT("gyro_probe.bias_z", gyro_bias_z, 0);

static int logf_append(const char *path, const char *text)
{
    FILE *f = FIO_CreateFileOrAppend(path);
    if (!f) return -1;
    FIO_WriteFile(f, text, strlen(text));
    FIO_CloseFile(f);
    return 0;
}

static void gp_logf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    buf[n] = '\0';
    logf_append(PROBE_LOG, buf);
}


#include "gyro_hooks.h"
#include "gyro_raw.h"
#include "mp4_meta.h"

struct sync_rec {
    uint32_t t_us;
    uint8_t  ok33, ok05, ok02;
    int32_t  v33, v05, v02, st;
};

/* Clip pairing state (all SD writes happen after REC stops). */
static char gcs_mp4_before[32];
static char gcs_clip_base[32];
static int gyro_accel_pose_n;
static struct sync_rec *sync_rec;
static volatile uint32_t sync_rec_n;
static volatile int sync_stop, sync_done, sync_manual, cal_busy;
static void *sync_task_id;
static void *sync_stack;

static void gyro_dcim_dir(char *out, size_t cap, int with_drive)
{
    struct card_info *card = get_shooting_card();
    const char *suffix = get_dcim_dir_suffix();
    /* Guard suffix[0]: get_dcim_dir_suffix() returns static "" before prop fires. */
    if (card && card->drive_letter[0] && card->folder_number > 0 && suffix && suffix[0])
    {
        if (with_drive)
            snprintf(out, cap, "%s:/DCIM/%03d%s", card->drive_letter, card->folder_number, suffix);
        else
            snprintf(out, cap, "DCIM/%03d%s", card->folder_number, suffix);
    }
    else
    {
        char full[64];
        r8_dcim_latest_dir(full, (int)sizeof(full));
        if (with_drive)
            snprintf(out, cap, "%s", full);
        else if (full[1] == ':' && full[2] == '/')
            snprintf(out, cap, "%s", full + 3);
        else
            snprintf(out, cap, "%s", full);
    }
}

static int gcs_find_latest_mp4(char *out, size_t cap)
{
    char dir[64];
    char best[64];
    gyro_dcim_dir(dir, sizeof(dir), 1);
    if (!r8_find_latest_dcim_file(dir, ".MP4", NULL, best, (int)sizeof(best), NULL))
        return -2;
    snprintf(out, cap, "%s", best);
    return 0;
}

/* Auto log only: a new recording has started, so nothing may be written to the card any more.
 * Checked before each write of a 64 KB block. */
static volatile int save_is_auto;
static int save_aborted;

static int save_must_stop(void)
{
    int v33 = 0;
    if (save_is_auto && !save_aborted && prop_read_int(PROP_MVR_REC_START, &v33) && v33 != 0)
        save_aborted = 1;
    return save_aborted;
}

static int canon_is_recording(void)
{
    int v33 = 0;
    return prop_read_int(PROP_MVR_REC_START, &v33) && v33 != 0;
}

/* Log time of the first REC start, 0 if none was seen. */
static uint32_t rec_start_us(void)
{
    for (uint32_t i = 0; i < sync_rec_n; i++)
        if (sync_rec[i].ok33 && sync_rec[i].v33) return sync_rec[i].t_us;
    return 0;
}

/* Rows from 1 s before REC to the end of the log. t = 0 is the moment REC started (+-50 ms);
 * add rec_start_us from the header to get the times used in the .SYNC file. */
static uint32_t gcs_write_raw(const char *base, char *buf)
{
    static const char tmp[] = "ML/LOGS/GYRO_RAW.TMP";
    if (!base[0] || !gp_sync_imu || !buf) return 0;
    uint32_t valid = gp_sync_imu_wrapped ? SYNC_IMU_MAX : gp_sync_imu_n;
    if (!valid) return 0;

    char dir[48], dst[96];
    gyro_dcim_dir(dir, sizeof(dir), 0);
    snprintf(dst, sizeof(dst), "%s/%s_RAW.GCSV", dir, base);
    FILE *f = FIO_CreateFile(tmp);
    if (!f) return 0;

    const char *hdr =
        "GYROFLOW IMU LOG\n"
        "version,1.3\n"
        "id,canon_eos_r8_gyro_probe\n"
        "orientation,yxz\n"
        "vendor,Canon\n"
        "videofilename,UNKNOWN\n"
        "frame_readout_time,0.000000\n"
        "frame_readout_direction,0\n"
        "tscale,0.000001\n"
        "gscale,0.000174532925\n"
        "ascale,0.00006103515625\n";
    uint32_t t0 = rec_start_us();
    uint32_t from = t0 > 1000000u ? t0 - 1000000u : 0u;
    size_t used = (size_t)snprintf(buf, 512, "%srec_start_us,%d\nt,gx,gy,gz,ax,ay,az\n", hdr, (int)t0);
    int ok = 1;
    uint32_t idx = gp_sync_imu_wrapped ? gp_sync_imu_head : 0u;
    uint32_t written = 0;
    for (uint32_t k = 0; ok && k < valid; k++)
    {
        const struct sync_imu *p = &gp_sync_imu[idx];
        if (++idx >= SYNC_IMU_MAX) idx = 0u;
        if (p->t_us < from) continue;
        char line[128];
        int n = snprintf(line, sizeof(line), "%d,%d,%d,%d,%d,%d,%d\n",
                         (int)(p->t_us - t0),
                         p->gp - gyro_bias_x, p->gy - gyro_bias_y, p->gr - gyro_bias_z,
                         p->ax, p->ay, p->az);
        if (n > 0 && n < (int)sizeof(line))
        {
            if (used + (size_t)n > 65536u)
            {
                ok = !save_must_stop() && FIO_WriteFile(f, buf, used) == (int)used;
                used = 0;
            }
            memcpy(buf + used, line, (size_t)n);
            used += (size_t)n;
            written++;
        }
    }
    if (ok && used) ok = FIO_WriteFile(f, buf, used) == (int)used;
    FIO_CloseFile(f);
    if (ok && written)
    {
        FIO_RemoveFile(dst);
        ok = FIO_RenameFile(tmp, dst) == 0;
    }
    if (!ok || !written)
    {
        FIO_RemoveFile(tmp);
        return 0;
    }
    return written;
}

/* ==================== synced-GCSV gates (25p only) ====================
 * SYNCED is written only if every gate below holds; anything else keeps the
 * raw stream and logs the reason.  There are no fallback guesses here. */
#define GATE_PERIOD_US      40000u
#define GATE_FPS            25u
#define GATE_WIDTH          3840u
#define GATE_HEIGHT         2160u
#define GATE_HEIGHT_OG      2560u           /* Open Gate */
#define FOURCC_AVC1         0x61766331u     /* H.264, 8-bit */
#define FOURCC_HVC1         0x68766331u     /* HEVC, 10-bit */
/* In Open Gate (5,9)->(5,10) is a timer interval of 27.16 ms, not the readout. Readout and
 * middle of the readout were measured by matching the gyro with the picture (MVI_7799, 7839). */
#define OG_TIMER_US         27160u
#define OG_READOUT_US       17600u
#define OG_MID_US           7200u           /* (5,9) -> middle of the readout */
#define GATE_TC_RATE_25P    0x9C4u          /* timecode object rate, fps * 100 */
#define TC_OBJ_GLOBAL       0x5928u         /* -> timecode object: +0x20 DF flag, +0x68 rate */
#define MP4_BUF_SIZE        65536u
#define EXPOSURE_MIN_US     100u
#define IMU_MAX_GAP_US      20000u


struct sync_anchor_info {
    int      ok;
    char     reason[96];        /* why the clip stays RAW */
    uint32_t vd0_us;            /* real SENS (5,9) of frame 0 */
    uint32_t anchor_us;         /* vd0 + mid - exposure/2 */
    uint32_t clip_end_us;
    uint32_t readout_us;
    uint32_t mid_us;            /* (5,9) -> middle of the readout */
    uint32_t exposure_us;
    uint32_t frame_period_us;
    uint32_t tmcd0;
    int32_t  vt0;
    int      eis_valid;
    uint32_t caller0_us;        /* CALLER of frame 0, same clock as anchor */
    uint32_t eis_phases_us[4];  /* measured per clip, relative to CALLER */
};

/* Collected by sync_rec_task while the log runs. */
static int rec_first, rec_last, rec_starts, rec_stops, rec_bad;
static int shut_n, shut_bad, shut_min, shut_max;
static int tc_obj_n, tc_obj_changed;
static uint32_t tc_obj_rate, tc_obj_flag, tc_obj_ptr;
static int is_n, is_on;                 /* Digital IS (0x527C) sampled during REC */
static int shauto_n, shauto_bad, shauto_min, shauto_max; /* PROP_SHUTTER_AUTO */
static int mode_n, mode_bad, mode_min, mode_max;        /* PROP_SHOOTING_MODE: M=3, Tv=1 */
static int sync_spy_ok;

static void gate_state_reset(void)
{
    rec_first = rec_last = -1;
    rec_starts = rec_stops = rec_bad = 0;
    shut_n = shut_bad = shut_min = shut_max = 0;
    tc_obj_n = tc_obj_changed = 0;
    tc_obj_rate = tc_obj_flag = tc_obj_ptr = 0;
    is_n = is_on = 0;
    shauto_n = shauto_bad = shauto_min = shauto_max = 0;
    mode_n = mode_bad = mode_min = mode_max = 0;
    sync_spy_ok = 0;
}

/* PROP_MVR_REC_START only: PROP_REC_TIME is the *remaining* time on R8 (1939 at
 * idle in MVI_7798), so it cannot tell idle from recording. */
static void gate_track_rec(int ok, int v)
{
    if (!ok) { rec_bad++; return; }
    int on = (v != 0);
    if (rec_first < 0) rec_first = on;
    else if (on && !rec_last) rec_starts++;
    else if (!on && rec_last) rec_stops++;
    rec_last = on;
}

/* Task context, while recording: shutter property and Canon's timecode object. */
static void gate_track_clip(void)
{
    int v = 0;
    if (prop_read_int(PROP_SHUTTER, &v))
    {
        if (!shut_n || v < shut_min) shut_min = v;
        if (!shut_n || v > shut_max) shut_max = v;
        shut_n++;
    }
    else shut_bad++;

    if (prop_read_int(PROP_SHOOTING_MODE, &v))
    {
        if (!mode_n || v < mode_min) mode_min = v;
        if (!mode_n || v > mode_max) mode_max = v;
        mode_n++;
    }
    else mode_bad++;

    /* Auto-shutter property: updated in Av/P/Auto even when PROP_SHUTTER is stale. */
    if (prop_read_int(PROP_SHUTTER_AUTO, &v))
    {
        if (!shauto_n || v < shauto_min) shauto_min = v;
        if (!shauto_n || v > shauto_max) shauto_max = v;
        shauto_n++;
    }
    else shauto_bad++;

    /* Movie Digital IS: 0 = off; nonzero means Canon already stabilises the image. */
    is_n++;
    if (*(volatile uint32_t *)(uintptr_t)0x527C) is_on++;

    uint32_t p = *(volatile uint32_t *)(uintptr_t)TC_OBJ_GLOBAL;
    tc_obj_ptr = p;
    if (p >= 0x1000u && p < 0x40000000u && !(p & 3u))
    {
        uint32_t flag = *(volatile uint32_t *)(uintptr_t)(p + 0x20u);
        uint32_t rate = *(volatile uint32_t *)(uintptr_t)(p + 0x68u);
        if (tc_obj_n && (flag != tc_obj_flag || rate != tc_obj_rate)) tc_obj_changed = 1;
        tc_obj_flag = flag;
        tc_obj_rate = rate;
        tc_obj_n++;
    }
}

/* Measured EIS callback offsets (phases 0..3) relative to the latest CALLER,
 * clipped to this clip only.  Median; all 4 phases must have one row per
 * frame, else mark invalid (informational only, never blocks the clip). */
static int eis_phase_offsets(uint32_t out[4], uint32_t caller0, uint32_t clip_end,
                             uint32_t nframes)
{
    memset(out, 0, 4 * sizeof(uint32_t));
    uint32_t eis_n = gyro_ring_count(gp_sync_eis_total, SYNC_EIS_MAX);
    uint32_t caller_n = gyro_ring_count(gp_sync_caller_total, SYNC_CALLER_MAX);
    if (!gp_sync_eis_buf || !gp_sync_caller || !caller_n || !nframes) return 0;
    uint32_t cap = nframes + 4u;
    uint16_t *vals = malloc(4u * cap * sizeof(uint16_t));
    if (!vals) return 0;
    uint32_t cnt[4] = {0, 0, 0, 0};
    uint32_t ci = 0;
    for (uint32_t i = 0; i < eis_n; i++)
    {
        const struct sync_eis *e = &gp_sync_eis_buf[gyro_ring_idx(gp_sync_eis_head, gp_sync_eis_total, SYNC_EIS_MAX, i)];
        if (e->phase >= 4u || e->id > 1u) continue;
        if (e->t_us < caller0 || e->t_us > clip_end) continue;
        while (ci + 1u < caller_n &&
               gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, ci + 1u)].t_us <= e->t_us)
            ci++;
        uint32_t ct = gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, ci)].t_us;
        if (ct > e->t_us) continue;
        uint32_t d = e->t_us - ct;
        if (d > 20000u) continue;                /* one frame period is 40 ms */
        if (cnt[e->phase] < cap) vals[e->phase * cap + cnt[e->phase]] = (uint16_t)d;
        cnt[e->phase]++;
    }
    int valid = 1;
    for (int p = 0; p < 4; p++)
        if (cnt[p] != nframes) valid = 0;
    if (valid)
    {
        for (int p = 0; p < 4; p++)
        {
            uint16_t *a = &vals[p * cap];
            for (uint32_t i = 1; i < nframes; i++)   /* insertion sort, small n */
            {
                uint16_t v = a[i];
                uint32_t j = i;
                while (j && a[j - 1u] > v) { a[j] = a[j - 1u]; j--; }
                a[j] = v;
            }
            out[p] = a[nframes / 2u];
        }
    }
    free(vals);
    return valid;
}

/* PROP_SHUTTER on R8: 0x300 units per stop, 0 = 1 s; same 1/3 and 1/2 stop grid
 * and +-0x40 tolerance as lens_dx_to_raw().  Returns us, 0 = invalid. */
static uint32_t shutter_prop_us(int v)
{
    static const uint32_t mant[5] = { 1000000u, 793701u, 707107u, 629961u, 500000u };
    static const int step[5] = { 0, 0x100, 0x180, 0x200, 0x300 };
    if (v <= 0 || v / 0x300 > 15) return 0;
    for (int i = 0; i < 5; i++)
    {
        int d = v % 0x300 - step[i];
        if (d > -0x40 && d < 0x40) return mant[i] >> (v / 0x300);
    }
    return 0;
}

/* Same nominal shutter?  1/3 stop is 26%; nominal-vs-APEX rounding is <= 7%. */
static int exposure_agrees(uint32_t a, uint32_t b)
{
    uint32_t hi = a > b ? a : b, lo = a > b ? b : a;
    return lo && (uint64_t)(hi - lo) * 100u <= (uint64_t)hi * 12u;
}

static int raw_because(struct sync_anchor_info *out, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out->reason, sizeof(out->reason) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(out->reason) - 1) n = (int)sizeof(out->reason) - 1;
    out->reason[n] = '\0';
    return 0;
}

static int gate_rec(struct sync_anchor_info *out)
{
    if (!sync_spy_ok) return raw_because(out, "no SENS spy");
    if (gp_eis_hook_rc != 1 || gp_mp4tc_hook_rc != 1)
        return raw_because(out, "hooks missing eis=%d mp4tc=%d", gp_eis_hook_rc, gp_mp4tc_hook_rc);
    if (rec_bad) return raw_because(out, "REC state unreadable x%d", rec_bad);
    if (rec_first != 0) return raw_because(out, "REC not idle at log start");
    if (rec_starts != 1) return raw_because(out, "REC starts=%d, need 1", rec_starts);
    if (rec_stops != 1 || rec_last != 0) return raw_because(out, "REC still running at log stop");
    if (!is_n) return raw_because(out, "Digital IS state unreadable");
    if (is_on) return raw_because(out, "Digital IS was ON (%d/%d samples)", is_on, is_n);
    if (mode_bad || !mode_n) return raw_because(out, "shooting mode unreadable x%d", mode_bad);
    if (mode_n != (int)gp_sync_mp4tc_n && mode_n < 2) return raw_because(out, "shooting mode samples=%d", mode_n);
    if (mode_min != mode_max || (mode_min != 3 && mode_min != 1))
        return raw_because(out, "shooting mode=%d..%d, need M(3) or Tv(1)", mode_min, mode_max);
    return 1;
}

static int gate_mode(struct sync_anchor_info *out, const struct gp_mp4_info *mi)
{
    if (!mi->moov_ok) return raw_because(out, "MP4 not readable");
    if (mi->codec != FOURCC_AVC1 && mi->codec != FOURCC_HVC1)
        return raw_because(out, "codec %08X, need avc1 or hvc1", (unsigned)mi->codec);
    if (mi->width != GATE_WIDTH || (mi->height != GATE_HEIGHT && mi->height != GATE_HEIGHT_OG))
        return raw_because(out, "size %dx%d, need 3840x2160 or 3840x2560", (int)mi->width, (int)mi->height);
    if (!mi->cfr25) return raw_because(out, "MP4 is not constant 25.000 fps");
    if (!tc_obj_n) return raw_because(out, "timecode object not found");
    if (tc_obj_changed) return raw_because(out, "timecode mode changed in clip");
    if (tc_obj_flag && (tc_obj_rate == 0xBB5u || tc_obj_rate == 0x176Au))
        return raw_because(out, "drop-frame timecode rate=%d", (int)tc_obj_rate);
    if (tc_obj_rate != GATE_TC_RATE_25P)
        return raw_because(out, "timecode rate=%d, need 2500", (int)tc_obj_rate);
    return 1;
}

static int gate_timecode(struct sync_anchor_info *out, const struct gp_mp4_info *mi)
{
    uint32_t n = gp_sync_mp4tc_n;
    if (!n) return raw_because(out, "no MP4TC rows");
    if (gp_sync_mp4tc_lost) return raw_because(out, "MP4TC overflow");
    if (n != mi->frames)
        return raw_because(out, "MP4TC=%d but MP4 has %d frames", (int)n, (int)mi->frames);
    uint32_t tc0 = gp_bswap32(gp_sync_mp4tc[0].tc_raw);
    if (tc0 >= 24u * 3600u * GATE_FPS) return raw_because(out, "bad tmcd0 %d", (int)tc0);
    for (uint32_t i = 1; i < n; i++)
        if (gp_bswap32(gp_sync_mp4tc[i].tc_raw) != tc0 + i || gp_sync_mp4tc[i].handle != gp_sync_mp4tc[0].handle)
            return raw_because(out, "MP4TC not consecutive at %d", (int)i);

    /* Whole-second rows of this clip only.  Rows before the clip and the stop
     * row (normally FF != 0) are not used; all used rows must agree. */
    int used = 0;
    int32_t off = 0;
    for (uint32_t i = 0; i < gp_sync_mvrtc_n; i++)
    {
        const struct sync_mvrtc *m = &gp_sync_mvrtc[i];
        if (m->t_us < gp_sync_mp4tc[0].t_us || m->t_us > gp_sync_mp4tc[n - 1].t_us) continue;
        uint32_t hh = (m->count >> 24) & 0xFFu, mm = (m->count >> 16) & 0xFFu;
        uint32_t ss = (m->count >> 8) & 0xFFu, ff = m->count & 0xFFu;
        if (hh > 23u || mm > 59u || ss > 59u || ff >= GATE_FPS)
            return raw_because(out, "bad MVRTC count %08X", m->count);
        if (ff) continue;
        uint32_t fc = ((hh * 60u + mm) * 60u + ss) * GATE_FPS;
        if (fc < tc0 || fc > tc0 + n)   /* fc == tc0+n is the stop row on a whole second */
            return raw_because(out, "MVRTC %d outside clip timecode", (int)fc);
        int32_t o = (int32_t)(fc - m->vtimer);
        if (used && o != off)
            return raw_because(out, "MVRTC offset moved %d -> %d", (int)off, (int)o);
        off = o;
        used++;
    }
    if (used < 2) return raw_because(out, "MVRTC usable rows=%d, need 2", used);
    if (gp_anchor_shift < -2 || gp_anchor_shift > 2)
        return raw_because(out, "anchor_shift=%d out of range", gp_anchor_shift);
    out->tmcd0 = tc0;
    /* -1 is confirmed by the picture for Open Gate, see docs/GYRO.md. */
    out->vt0 = (int32_t)tc0 - off + gp_anchor_shift;
    return 1;
}

/* Every clip frame needs its CALLER row and one real VD -> readout-done pair. */
static int gate_frames(struct sync_anchor_info *out, const struct gp_mp4_info *mi)
{
    uint32_t n = gp_sync_mp4tc_n, c0 = 0;
    uint32_t caller_n = gyro_ring_count(gp_sync_caller_total, SYNC_CALLER_MAX);
    uint32_t sens_n = gyro_ring_count(gp_sync_sens_total, SYNC_SENS_MAX);
    int hits = 0;
    for (uint32_t i = 0; i < caller_n; i++)
    {
        const struct sync_caller *ci = &gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, i)];
        if ((int32_t)ci->frame == out->vt0 && hits++ == 0) c0 = i;
    }
    if (hits != 1) return raw_because(out, "frame0 CALLER rows=%d, need 1", hits);
    if (n < 2u || c0 + n > caller_n) return raw_because(out, "CALLER does not cover the clip");
    const struct sync_caller *first_c = &gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, c0)];
    out->caller0_us = first_c->t_us;
    uint32_t prev_t = first_c->t_us;
    uint32_t first_frame = first_c->frame;
    for (uint32_t i = 1; i < n; i++)
    {
        const struct sync_caller *ci = &gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, c0 + i)];
        uint32_t dt = ci->t_us - prev_t;
        if (ci->frame != first_frame + i || dt < 39000u || dt > 41000u)
            return raw_because(out, "CALLER break at frame %d dt=%d", (int)i, (int)dt);
        prev_t = ci->t_us;
    }
    uint32_t period = (prev_t - out->caller0_us) / (n - 1u);
    if (period < GATE_PERIOD_US - 100u || period > GATE_PERIOD_US + 100u)
        return raw_because(out, "period %d us, need 40000", (int)period);
    out->frame_period_us = period;

    int og = mi->height == GATE_HEIGHT_OG;
    uint32_t ro_need = og ? OG_TIMER_US : 14000u;
    uint32_t k = 0, vd = 0, sum = 0;
    int have_vd = 0;
    for (uint32_t i = 0; i < sens_n && k < n; i++)
    {
        const struct sync_sens *s = &gp_sync_sens[gyro_ring_idx(gp_sync_sens_head, gp_sync_sens_total, SYNC_SENS_MAX, i)];
        uint32_t ct = gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, c0 + k)].t_us;
        if (s->t_us < out->caller0_us) continue;
        if (s->input == 9)
        {
            uint32_t lag = s->t_us - ct;
            uint32_t exif = mi->exif_exposure_us ? mi->exif_exposure_us : (uint32_t)gp_exposure_us;
            if (!exif) return raw_because(out, "no EXIF exposure for lag check");
            uint32_t expect = 3492u + exif / 2u;     /* T1 3.49 ms + exposure/2 */
            if (have_vd || s->t_us < ct || lag + 500u < expect || lag > expect + 500u)
                return raw_because(out, "no clean VD for frame %d lag=%d expect=%d", (int)k, (int)lag, (int)expect);
            vd = s->t_us;
            have_vd = 1;
        }
        else if (s->input == 10 && have_vd)
        {
            uint32_t ro = s->t_us - vd;             /* 4K25: 13.85..14.12 ms */
            if (ro + 1000u < ro_need || ro > ro_need + 1000u)
                return raw_because(out, "readout %d us at frame %d", (int)ro, (int)k);
            if (k == 0) out->vd0_us = vd;
            sum += ro;
            have_vd = 0;
            k++;
        }
    }
    if (k != n) return raw_because(out, "SENS covers %d of %d frames", (int)k, (int)n);
    out->readout_us = sum / n;
    if (out->readout_us + 500u < ro_need || out->readout_us > ro_need + 500u)
        return raw_because(out, "readout %d us, need ~%d", (int)out->readout_us, (int)ro_need);
    out->mid_us = out->readout_us / 2u;
    if (og)
    {
        out->readout_us = OG_READOUT_US;
        out->mid_us = OG_MID_US;
    }
    return 1;
}

static int gate_exposure(struct sync_anchor_info *out, const struct gp_mp4_info *mi)
{
    uint32_t exif = mi->exif_exposure_us;
    if (shut_n && shut_min != shut_max)
        return raw_because(out, "shutter changed in clip %d..%d", shut_min, shut_max);
    /* R8 movie mode often makes PROP_SHUTTER_AUTO unreadable (bad=88 on MVI_7799);
     * M/Tv fixed-shutter clips still have a valid PROP_SHUTTER.  Only use the auto
     * property when it was actually read; do not reject a valid fixed-shutter clip. */
    if (shauto_n && shauto_min != shauto_max)
        return raw_because(out, "auto shutter changed in clip %d..%d", shauto_min, shauto_max);
    if (shauto_min)
    {
        uint32_t ap = shutter_prop_us(shauto_min);
        uint32_t eff = exif ? exif : (uint32_t)gp_exposure_us;
        if (eff && !exposure_agrees(ap, eff))
            return raw_because(out, "auto shutter prop=%d us, EXIF=%d us", (int)ap, (int)eff);
    }
    if (gp_exposure_us)
    {
        /* Explicit test override.  Refused if it contradicts the clip's EXIF. */
        if (exif && !exposure_agrees(gp_exposure_us, exif))
            return raw_because(out, "exposure_us=%d but EXIF=%d", gp_exposure_us, (int)exif);
        out->exposure_us = (uint32_t)gp_exposure_us;
    }
    else
    {
        if (!exif) return raw_because(out, "no EXIF exposure in MP4");
        if (!shut_n) return raw_because(out, "shutter property unreadable");
        uint32_t prop = shutter_prop_us(shut_min);
        if (!exposure_agrees(prop, exif))
            return raw_because(out, "EXIF=%d us, shutter prop=%d us (auto?)", (int)exif, (int)prop);
        out->exposure_us = exif;
    }
    if (out->exposure_us < EXPOSURE_MIN_US || out->exposure_us > GATE_PERIOD_US)
        return raw_because(out, "exposure %d us out of range", (int)out->exposure_us);
    return 1;
}

/* RAM ring must hold [anchor_us - 1000, clip_end_us + 500] with no holes. */
static int gate_imu(struct sync_anchor_info *out)
{
    return gyro_check_imu_ring(gp_sync_imu, SYNC_IMU_MAX, gp_sync_imu_head, gp_sync_imu_n,
                               gp_sync_imu_wrapped, out->anchor_us, out->clip_end_us,
                               IMU_MAX_GAP_US, out->reason, sizeof(out->reason));
}

/* EIS phase timing is informational metadata; EISX stays in SYNC only. */
static void gate_eis(struct sync_anchor_info *out)
{
    out->eis_valid = eis_phase_offsets(out->eis_phases_us, out->caller0_us,
                                       out->caller0_us + gp_sync_mp4tc_n * out->frame_period_us - 1u,
                                       gp_sync_mp4tc_n);
}

static void sync_compute_anchor(struct sync_anchor_info *out, const struct gp_mp4_info *mi)
{
    memset(out, 0, sizeof(*out));
    if (!gcs_clip_base[0]) { raw_because(out, "no new MP4"); return; }
    if (!gate_rec(out) || !gate_mode(out, mi) || !gate_timecode(out, mi) ||
        !gate_frames(out, mi) || !gate_exposure(out, mi)) return;
    gate_eis(out);
    /* Gyroflow treats a frame timestamp as mid-readout, and GCSV has no exposure
     * field, so the centre-row mid-exposure instant is baked into t=0. */
    out->anchor_us = out->vd0_us + out->mid_us - out->exposure_us / 2u;
    out->clip_end_us = out->anchor_us + gp_sync_mp4tc_n * out->frame_period_us + out->readout_us;
    if (!gate_imu(out)) return;
    out->ok = 1;
}

static void gcs_wait_new_mp4(void)
{
    gcs_clip_base[0] = 0;
    /* Only pair with a NEW MP4 (not the previous clip).  Give Canon up to 2 s
     * to finalize MVI_xxxx.DAT -> MVI_xxxx.MP4 after REC stop. */
    char mp4[32] = "";
    int found = 0;
    for (int i = 0; i < 10; i++)
    {
        if (gcs_find_latest_mp4(mp4, sizeof(mp4)) == 0 && strcmp(mp4, gcs_mp4_before) != 0)
        {
            found = 1;
            break;
        }
        msleep(200);
    }
    if (!found)
    {
        gp_logf("GCSV: no new MP4 after REC stop\n");
        return;
    }
    size_t len = strlen(mp4);
    if (len > 4)
    {
        size_t blen = len - 4;
        if (blen >= sizeof(gcs_clip_base)) blen = sizeof(gcs_clip_base) - 1;
        memcpy(gcs_clip_base, mp4, blen);
        gcs_clip_base[blen] = 0;
    }
}

/* 1 kHz GCSV: evenly spaced rows, each the time-weighted average of the ring over (t-500, t+500].
 * t=0 is start_us, the frame-0 anchor; frame = (t - start) / period.  Gyroflow ignores the extra
 * frame column (8 columns; <10).  buf: 64 KB.  Returns the rows written, 0 on any failure. */
uint32_t gp_write_rows(FILE *f, char *buf, uint32_t cap, uint32_t valid, uint32_t start_us,
                       uint32_t end_us, uint32_t period_us)
{
    if (!gp_sync_imu || valid < 2u || !period_us) return 0;
    char line[96];
    size_t used = 0;
    uint32_t written = 0;
    struct gyro_cursor cursor;
    gyro_cursor_init(&cursor, gp_sync_imu, cap, gp_sync_imu_head, gp_sync_imu_wrapped);
    for (uint32_t out_t = start_us; out_t <= end_us; out_t += 1000u)
    {
        struct sync_imu avg;
        if (!gyro_resample_window(gp_sync_imu, cap, gp_sync_imu_head, valid,
                                  gp_sync_imu_wrapped, &cursor, out_t, &avg)) return 0;
        int n = snprintf(line, sizeof(line), "%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (int)(out_t - start_us),
                         (int)avg.gp - gyro_bias_x,
                         (int)avg.gy - gyro_bias_y,
                         (int)avg.gr - gyro_bias_z,
                         (int)avg.ax,
                         (int)avg.ay,
                         (int)avg.az,
                         (int)((out_t - start_us) / period_us));
        if (n <= 0 || n >= (int)sizeof(line)) return 0;
        if (used + (size_t)n > 65536u)
        {
            if (save_must_stop() || FIO_WriteFile(f, buf, used) != (int)used) return 0;
            used = 0;
        }
        memcpy(buf + used, line, (size_t)n);
        used += (size_t)n;
        written++;
    }
    if (used && FIO_WriteFile(f, buf, used) != (int)used) return 0;
    return written;
}

/* Returns rows written, 0 on any failure.  The file is built under ML/LOGS and
 * only renamed next to the MP4 when complete, so a failed write can never leave
 * a truncated MVI_xxxx.GCSV for Gyroflow to auto-load. */
static uint32_t gcs_write_synced(const char *base, const struct sync_anchor_info *ai, char *buf)
{
    static const char tmp[] = "ML/LOGS/GYRO_SYN.TMP";
    if (!base[0] || !ai->ok || !gp_sync_imu) return 0;

    char dir[48], dst[96];
    gyro_dcim_dir(dir, sizeof(dir), 0);
    snprintf(dst, sizeof(dst), "%s/%s.GCSV", dir, base);
    FILE *f = FIO_CreateFile(tmp);
    if (!f) return 0;

    char line[512];
    uint32_t ro_ms = ai->readout_us / 1000u;
    uint32_t ro_frac = ai->readout_us % 1000u;
    /* GCSV-only: bake the timing/EIS metadata into the header so the synced
     * GCSV is self-contained (Gyroflow ignores unknown header keys).  Canon's
     * vsnprintf has no %u, so every numeric header field must use %d. */
    uint32_t tc = ai->tmcd0;
    uint32_t tch = (tc / (GATE_FPS * 3600u)) % 24u;
    uint32_t tcm = (tc / (GATE_FPS * 60u)) % 60u;
    uint32_t tcs = (tc / GATE_FPS) % 60u;
    uint32_t tcf = tc % GATE_FPS;
    char eis_buf[64];
    if (ai->eis_valid)
        snprintf(eis_buf, sizeof(eis_buf), "%d;%d;%d;%d",
                 (int)ai->eis_phases_us[0], (int)ai->eis_phases_us[1],
                 (int)ai->eis_phases_us[2], (int)ai->eis_phases_us[3]);
    snprintf(line, sizeof(line),
             "GYROFLOW IMU LOG\n"
             "version,1.3\n"
             "id,canon_eos_r8_gyro_probe\n"
             "orientation,yxz\n"
             "vendor,Canon\n"
             "videofilename,%s.MP4\n"
             "frame_readout_time,%d.%03d000\n"
             "frame_readout_direction,0\n"
             "tscale,0.000001\n"
             "gscale,0.000174532925\n"
             "ascale,0.00006103515625\n"
             "timecode,%02d:%02d:%02d:%02d\n"
             "anchor_us,%d\n"
             "anchor_shift,%d\n"
             "vt0,%d\n"
             "tmcd0,%d\n"
             "exposure_us,%d\n"
             "frame_readout_us,%d\n"
             "frame_period_us,%d\n"
             "caller0_us,%d\n"
             "readout_source,%s\n"
             "eis_phases_us,%s\n"
             "t,gx,gy,gz,ax,ay,az,frame\n",
             base, (int)ro_ms, (int)ro_frac,
             (int)tch, (int)tcm, (int)tcs, (int)tcf,
             (int)ai->anchor_us, (int)gp_anchor_shift, (int)ai->vt0,
             (int)ai->tmcd0, (int)ai->exposure_us, (int)ai->readout_us,
             (int)ai->frame_period_us,
             (int)(ai->caller0_us - ai->anchor_us),
             ai->readout_us == OG_READOUT_US ? "picture" : "timer_gap",
             ai->eis_valid ? eis_buf : "NA");
    int hlen = (int)strlen(line);
    int ok = FIO_WriteFile(f, line, hlen) == hlen;

    uint32_t valid = gp_sync_imu_wrapped ? SYNC_IMU_MAX : gp_sync_imu_n;
    uint32_t written = ok ? gp_write_rows(f, buf, SYNC_IMU_MAX, valid, ai->anchor_us, ai->clip_end_us,
                                          ai->frame_period_us) : 0;
    if (!written) ok = 0;
    FIO_CloseFile(f);
    if (ok && written)
    {
        FIO_RemoveFile(dst);                    /* same as the old overwrite */
        ok = FIO_RenameFile(tmp, dst) == 0;
    }
    if (!ok || !written)
    {
        FIO_RemoveFile(tmp);
        gp_logf("GCSV synced write FAILED: %s\n", dst);
        return 0;
    }
    gp_logf("GCSV synced on-camera: %s (samples=%d vd0=%d anchor=%d readout=%d exposure=%d vt0=%d tmcd0=%d shift=%d)\n",
            dst, (int)written, (int)ai->vd0_us, (int)ai->anchor_us, (int)ai->readout_us,
            (int)ai->exposure_us, (int)ai->vt0, (int)ai->tmcd0, gp_anchor_shift);
    return written;
}

static void sync_rec_task(void *arg)
{
    (void)arg;
    int last_state = -1;
    uint32_t last_rec_t = 0;

    while (!sync_stop)
    {
        int v33 = 0, v05 = 0, v02 = 0, st = 0;
        struct sync_rec r;
        uint64_t t_start = get_us_clock();
        r.ok33 = (uint8_t)prop_read_int(PROP_MVR_REC_START, &v33);
        r.v33 = v33;
        r.ok05 = (uint8_t)prop_read_int(PROP_REC_TIME, &v05);
        r.v05 = v05;
        r.ok02 = (uint8_t)prop_read_int(PROP_MVR_REC, &v02);
        r.v02 = v02;
        st = 0;
        prop_read_int(PROP_SHOOTING_TYPE, &st);
        r.st = st;
        r.t_us = (uint32_t)(t_start - gp_sync_t0);
        gate_track_rec(r.ok33, v33);

        int state = -1;
        if (r.ok33) state = (v33 >= 2) ? 2 : (v33 == 1 ? 1 : 0);
        else if (r.ok05) state = (v05 > 0) ? 2 : 0;
        else if (r.ok02) state = (v02 != 0) ? 2 : 0;

        if (r.t_us - last_rec_t >= 100000u || state != last_state)
        {
            if (sync_rec_n < SYNC_REC_MAX) sync_rec[sync_rec_n++] = r;
            last_rec_t = r.t_us;
            last_state = state;
            if (r.ok33 && v33) gate_track_clip();
        }
        msleep(40);
    }
    sync_done = 1;
}

/* Guards sync_block: the auto task may free it while a manual log starts. */
static struct semaphore *sync_lock;
static volatile int sync_raw;       /* a RAW clip owns the sampler, see gyro_raw.c */
static uint8_t *sync_block;

/* Next part of sync_block, 8-byte aligned. With base = NULL it only counts. */
static void *sync_part(uint8_t *base, uint32_t *used, uint32_t size)
{
    void *p = base ? base + *used : NULL;
    *used += (size + 7u) & ~7u;
    return p;
}

static uint32_t sync_layout(uint8_t *base)
{
    uint32_t used = 0;
    gp_sync_imu     = sync_part(base, &used, SYNC_IMU_MAX * sizeof(struct sync_imu));
    sync_rec        = sync_part(base, &used, SYNC_REC_MAX * sizeof(struct sync_rec));
    gp_sync_vsync   = sync_part(base, &used, SYNC_VSYNC_MAX * sizeof(uint32_t));
    gp_sync_sens    = sync_part(base, &used, SYNC_SENS_MAX * sizeof(struct sync_sens));
    gp_sync_eis_buf = sync_part(base, &used, SYNC_EIS_MAX * sizeof(struct sync_eis));
    gp_sync_caller  = sync_part(base, &used, SYNC_CALLER_MAX * sizeof(struct sync_caller));
    gp_sync_mp4tc   = sync_part(base, &used, SYNC_MP4TC_MAX * sizeof(struct sync_mp4tc));
    gp_sync_mvrtc   = sync_part(base, &used, SYNC_MVRTC_MAX * sizeof(struct sync_mvrtc));
    return used;
}

/* tmp_malloc, not malloc: malloc() takes a block of this size from Canon's AllocateMemory heap
 * whenever that leaves 1.5 MB, and then Open Gate can't get its MMU pages. */
static int sync_alloc(void)
{
    if (sync_block) return 1;
    uint8_t *mem = tmp_malloc(sync_layout(NULL));
    if (!mem) return 0;
    sync_layout(mem);
    sync_block = mem;
    return 1;
}

/* Call only when gyro_disarm() has stopped the sampler and the hooks. */
static void sync_free(void)
{
    if (sync_block)
    {
        sync_layout(NULL);
        GP_DMB();
        tmp_free(sync_block);
        sync_block = NULL;
    }
    gp_sync_imu_head = gp_sync_imu_n = gp_sync_imu_wrapped = gp_sync_imu_lost = 0;
    gp_sync_vsync_n = sync_rec_n = 0;
    gp_sync_sens_head = gp_sync_sens_total = 0;
    gp_sync_eis_head = gp_sync_eis_total = gp_sync_eis_lost = 0;
    gp_sync_caller_head = gp_sync_caller_total = 0;
    gp_sync_mp4tc_n = gp_sync_mp4tc_lost = gp_sync_mvrtc_n = 0;
}

/* Empty the rings and start the sensor spy and the sampler. */
static int sampler_start(int is_auto)
{
    gp_sync_imu_n = gp_sync_vsync_n = sync_rec_n = gp_sync_imu_wrapped = gp_sync_overruns = 0;
    gp_sync_imu_head = 0;
    gp_sync_imu_lost = 0;
    gp_sync_sens_head = gp_sync_sens_total = 0;
    gp_sync_eis_head = gp_sync_eis_total = 0;
    gp_sync_eis_lost = 0;
    gp_sync_caller_head = gp_sync_caller_total = 0;
    gp_sync_mp4tc_n = 0;
    gp_sync_mp4tc_lost = 0;
    gp_sync_mvrtc_n = 0;
    gp_sync_have_prev = 0;
    gate_state_reset();
    sync_stop = 0;
    sync_done = 0;
    gp_sync_t0 = get_us_clock();
    gp_sync_imu_last_timer = GET_DIGIC_TIMER();
    gp_sync_imu_us_acc = 0;
    gp_sync_clock_seq = 0;
    gp_sync_imu_t0 = (uint32_t)(get_us_clock() - gp_sync_t0);
    GP_DMB();
    gp_sync_active = 1;

    int spi = gp_sensor_install();     /* true hardware (5,9)/(5,10) events if possible */
    sync_spy_ok = spi;
    if (!spi && !is_auto)
        ml_lv_tick_start();         /* fallback: R8 software CBR_VSYNC tick */
    int tid = SetHPTimerAfterNow(gp_sync_period_us(), gp_sync_imu_cbr, gp_sync_imu_overrun, 0);
    if (tid & 1)
    {
        gp_sync_active = 0;
        gp_sensor_restore();
        if (!is_auto) NotifyBox(3000, "gyroprb: HPTimer failed");
        return 0;
    }
    return 1;
}

/* Arm RAM ring buffers and HPTimer sampler. ZERO FIO. */
static int gyro_arm(int is_auto)
{
    if (gp_sync_active) return 0;
    if (!sync_alloc())
    {
        if (!is_auto) NotifyBox(3000, "gyroprb: sync alloc failed");
        return 0;
    }

    /* Install ROM/MMU hooks lazily here (idempotent) instead of MODULE_INIT:
     * on R8, LiveView is already streaming (lv == 1) when module_task runs. */
    gp_eis_hook_install();
    gp_mp4tc_hook_install();
    return sampler_start(is_auto);
}

/* Stop sampling and restore SensorDriverState pointer. ZERO FIO. */
static void gyro_disarm(void)
{
    if (!gp_sync_active) return;
    gp_sync_active = 0;
    GP_DMB();
    gp_sensor_restore();
    msleep(10);                     /* let any in-flight HPTimer tick finish */
}

static void sync_write_line(FILE *f, char *buf, size_t *used, size_t cap, const char *line)
{
    size_t n = strlen(line);
    if (save_aborted) return;
    if (*used + n > cap)
    {
        if (!save_must_stop()) FIO_WriteFile(f, buf, *used);
        *used = 0;
    }
    if (n <= cap)
    {
        memcpy(buf + *used, line, n);
        *used += n;
    }
}

/* Wait for Canon MP4 finalization, run gates, and write GCSV (plus .SYNC on failure
 * or when gp_save_sync is enabled). Runs strictly AFTER REC stops. */
static void gyro_save_clip(int is_auto)
{
    save_is_auto = is_auto;
    save_aborted = 0;
    gcs_wait_new_mp4();

    char line[256];
    char *buf = malloc(65536);
    if (!buf)
    {
        NotifyBox(3000, "gyroprb: dump alloc failed");
        return;
    }

    struct sync_anchor_info ai;
    struct gp_mp4_info mi;
    if (gcs_clip_base[0])
    {
        char mp4_dir[48], mp4_path[96];
        gyro_dcim_dir(mp4_dir, sizeof(mp4_dir), 0);
        snprintf(mp4_path, sizeof(mp4_path), "%s/%s.MP4", mp4_dir, gcs_clip_base);
        gp_mp4_probe_path(mp4_path, &mi);
    }
    else
    {
        memset(&mi, 0, sizeof(mi));
    }
    sync_compute_anchor(&ai, &mi);
    uint32_t synced_n = 0;
    uint32_t raw_n = 0;
    if (gcs_clip_base[0])
    {
        if (ai.ok)
        {
            synced_n = gcs_write_synced(gcs_clip_base, &ai, buf);
            if (!synced_n) raw_because(&ai, "synced file write failed");
        }
        if (!synced_n && !save_must_stop())
        {
            raw_n = gcs_write_raw(gcs_clip_base, buf);
            gp_logf("GCSV RAW (%s, %d rows): %s\n", gcs_clip_base, (int)raw_n, ai.reason);
        }
    }
    else
    {
        gp_logf("GCSV RAW (no new MP4): %s\n", ai.reason);
    }

    uint32_t sens_n = gyro_ring_count(gp_sync_sens_total, SYNC_SENS_MAX);
    uint32_t eis_n = gyro_ring_count(gp_sync_eis_total, SYNC_EIS_MAX);
    uint32_t caller_n = gyro_ring_count(gp_sync_caller_total, SYNC_CALLER_MAX);
    char sync_path[64];
    if (gcs_clip_base[0])
        snprintf(sync_path, sizeof(sync_path), "ML/LOGS/%s.SYNC", gcs_clip_base);
    else
        snprintf(sync_path, sizeof(sync_path), "ML/LOGS/SYNC.LOG");

    if ((!synced_n || gp_save_sync) && !save_must_stop())
    {
        FILE *s = FIO_CreateFile(sync_path);
        if (s)
        {
            size_t used = 0;
            sync_write_line(s, buf, &used, 65536,
                            "# gyroprb sync log v2\n"
                            "# SENS/EIS/CALLER/MP4TC/MVRTC t_us = gp_sync_now_us (seqlock IMU clock); VSYNC/REC t_us = get_us_clock()-gp_sync_t0\n"
                            "# VSYNC,<t_us>\n"
                            "# SENS,<t_us>,<old>,<input>,<new>,gx,gy,gz\n"
                            "# EIS,<t_us>,<timer>,<phase>,<slice>,<last_expiry>,gx,gy,gz\n"
                            "# EISX,<t_us>,<timer>,<phase>,<slice>,<last_expiry>,gx,gy,gz,hx,hy,hz,ox,oy,oz,ax,ay,az,axr,ayr,azr\n"
                            "# CALLER,<t_us>,<lr>,<frame>\n"
                            "# MP4TC,<t_us>,<tmcd_be>,<tmcd_raw_hex>,<vtimer_frame>,<handle_hex>\n"
                            "# MVRTC,<t_us>,<count_hex>,<arg_hex>,<vtimer_frame>\n"
                            "# REC,<t_us>,<ok33>,<v33>,<ok05>,<v05>,<ok02>,<v02>,<st>\n");
            snprintf(line, sizeof(line), "# STATE,gate=%d,5199=%d,5280=%d,5284=%d,506C=%d,51DC=%d,527C=%d\n",
                     (int)*(volatile uint32_t *)(uintptr_t)0x51D8,
                     (int)*(volatile uint8_t *)(uintptr_t)0x5199,
                     (int)*(volatile uint32_t *)(uintptr_t)0x5280,
                     (int)*(volatile uint32_t *)(uintptr_t)0x5284,
                     (int)*(volatile uint32_t *)(uintptr_t)(EIS_STATE_ADDR + 0x40),
                     (int)*(volatile uint32_t *)(uintptr_t)0x51DC,
                     (int)*(volatile uint32_t *)(uintptr_t)0x527C);
            sync_write_line(s, buf, &used, 65536, line);
            snprintf(line, sizeof(line), "# ANCHOR,synced=%d,vd0_us=%d,anchor_us=%d,readout_us=%d,exposure_us=%d,period_us=%d,vt0=%d,tmcd0=%d,shift=%d,caller0_us=%d,eis_valid=%d,eis=%d;%d;%d;%d\n",
                     (int)synced_n, (int)ai.vd0_us, (int)ai.anchor_us, (int)ai.readout_us,
                     (int)ai.exposure_us, (int)ai.frame_period_us, (int)ai.vt0, (int)ai.tmcd0,
                     gp_anchor_shift, (int)(ai.caller0_us - ai.anchor_us), ai.eis_valid,
                     (int)ai.eis_phases_us[0], (int)ai.eis_phases_us[1],
                     (int)ai.eis_phases_us[2], (int)ai.eis_phases_us[3]);
            sync_write_line(s, buf, &used, 65536, line);
            snprintf(line, sizeof(line), "# RAWREASON,%s\n", synced_n ? "none" : ai.reason);
            sync_write_line(s, buf, &used, 65536, line);
            snprintf(line, sizeof(line), "# GATE,rec=%d/%d/%d/%d,bad=%d,tcobj=%d,ptr=%08X,rate=%d,flag=%d,chg=%d,shut=%d..%d,n=%d,bad=%d,shauto=%d..%d,n=%d,bad=%d,mode=%d..%d,n=%d,bad=%d,is=%d/%d,cfg_exp=%d\n",
                     rec_first, rec_starts, rec_stops, rec_last, rec_bad,
                     tc_obj_n, (unsigned)tc_obj_ptr, (int)tc_obj_rate, (int)tc_obj_flag, tc_obj_changed,
                     shut_min, shut_max, shut_n, shut_bad,
                     shauto_min, shauto_max, shauto_n, shauto_bad,
                     mode_min, mode_max, mode_n, mode_bad, is_on, is_n, gp_exposure_us);
            sync_write_line(s, buf, &used, 65536, line);
            snprintf(line, sizeof(line), "# MP4,ok=%d,codec=%08X,size=%dx%d,frames=%d,timescale=%d,cfr25=%d,exif_exp_us=%d,mp4tc=%d\n",
                     mi.moov_ok, (unsigned)mi.codec, (int)mi.width, (int)mi.height, (int)mi.frames,
                     (int)mi.timescale, mi.cfr25, (int)mi.exif_exposure_us, (int)gp_sync_mp4tc_n);
            sync_write_line(s, buf, &used, 65536, line);
            for (uint32_t i = 0; i < gp_sync_vsync_n; i++)
            {
                snprintf(line, sizeof(line), "VSYNC,%d\n", (unsigned)gp_sync_vsync[i]);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < eis_n; i++)
            {
                const struct sync_eis *r = &gp_sync_eis_buf[gyro_ring_idx(gp_sync_eis_head, gp_sync_eis_total, SYNC_EIS_MAX, i)];
                snprintf(line, sizeof(line), "EIS,%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (unsigned)r->t_us, (unsigned)r->id, (unsigned)r->phase,
                         (unsigned)r->slice, (unsigned)r->last_expiry,
                         r->gx, r->gy, r->gz);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < eis_n; i++)
            {
                const struct sync_eis *r = &gp_sync_eis_buf[gyro_ring_idx(gp_sync_eis_head, gp_sync_eis_total, SYNC_EIS_MAX, i)];
                snprintf(line, sizeof(line), "EISX,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (unsigned)r->t_us, (unsigned)r->id, (unsigned)r->phase,
                         (unsigned)r->slice, (unsigned)r->last_expiry,
                         r->gx, r->gy, r->gz, (int)r->hx, (int)r->hy, (int)r->hz,
                         r->ox, r->oy, r->oz, r->ax, r->ay, r->az,
                         r->axr, r->ayr, r->azr);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < caller_n; i++)
            {
                const struct sync_caller *r = &gp_sync_caller[gyro_ring_idx(gp_sync_caller_head, gp_sync_caller_total, SYNC_CALLER_MAX, i)];
                snprintf(line, sizeof(line), "CALLER,%d,%08X,%d\n",
                         (unsigned)r->t_us, (unsigned)r->lr, (int)r->frame);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < gp_sync_mp4tc_n; i++)
            {
                struct sync_mp4tc *r = &gp_sync_mp4tc[i];
                uint32_t w = r->tc_raw;
                uint32_t be = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
                              ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
                snprintf(line, sizeof(line), "MP4TC,%d,%d,%08X,%d,%08X\n",
                         (unsigned)r->t_us, (unsigned)be, (unsigned)w,
                         (int)r->vtimer, (unsigned)r->handle);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < gp_sync_mvrtc_n; i++)
            {
                struct sync_mvrtc *r = &gp_sync_mvrtc[i];
                snprintf(line, sizeof(line), "MVRTC,%d,%08X,%08X,%d\n",
                         (unsigned)r->t_us, (unsigned)r->count, (unsigned)r->arg,
                         (int)r->vtimer);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < sens_n; i++)
            {
                const struct sync_sens *r = &gp_sync_sens[gyro_ring_idx(gp_sync_sens_head, gp_sync_sens_total, SYNC_SENS_MAX, i)];
                snprintf(line, sizeof(line), "SENS,%d,%d,%d,%d,%d,%d,%d\n",
                         (unsigned)r->t_us, (unsigned)r->old_state,
                         (unsigned)r->input, (unsigned)r->new_state,
                         r->gx, r->gy, r->gz);
                sync_write_line(s, buf, &used, 65536, line);
            }
            for (uint32_t i = 0; i < sync_rec_n; i++)
            {
                struct sync_rec *r = &sync_rec[i];
                snprintf(line, sizeof(line), "REC,%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (unsigned)r->t_us, (unsigned)r->ok33, (int)r->v33,
                         (unsigned)r->ok05, (int)r->v05,
                         (unsigned)r->ok02, (int)r->v02, (int)r->st);
                sync_write_line(s, buf, &used, 65536, line);
            }
            if (used && !save_must_stop()) FIO_WriteFile(s, buf, used);
            FIO_CloseFile(s);
            if (save_aborted) FIO_RemoveFile(sync_path);
        }
        gp_logf("SYNC saved: %s\n", sync_path);
    }
    free(buf);

    gp_logf("SYNC dump: clip=%s synced=%d raw=%d imu=%d wrapped=%d overruns=%d sens=%d eis=%d caller=%d mp4tc=%d mp4tc_lost=%d mvrtc=%d rec=%d sync_us=%d eis_hook=%d mp4tc_hook=%d\n",
            gcs_clip_base[0] ? gcs_clip_base : "none",
            (int)synced_n, (int)raw_n, (int)gp_sync_imu_n, (int)gp_sync_imu_wrapped, (int)gp_sync_overruns,
            (int)sens_n, (int)eis_n, (int)caller_n, (int)gp_sync_mp4tc_n, (int)gp_sync_mp4tc_lost, (int)gp_sync_mvrtc_n,
            (int)sync_rec_n, (int)gp_sync_us, (int)gp_eis_hook_rc, (int)gp_mp4tc_hook_rc);

    if (save_aborted && !synced_n)
    {
        NotifyBox(5000, "Gyro of the last clip not saved:\nREC was started again");
    }
    else if (synced_n)
    {
        const char *mode = ai.readout_us == OG_READOUT_US ? "OG25p" : "4K25";
        NotifyBox(3500, "Gyro %s: %s.GCSV\n%d samples, ro %d.%02dms",
                  mode, gcs_clip_base, (int)synced_n,
                  (int)(ai.readout_us / 1000u), (int)((ai.readout_us % 1000u) / 10u));
    }
    else if (gcs_clip_base[0])
    {
        NotifyBox(5000, "Gyro RAW (%s):\n%s", gcs_clip_base, ai.reason);
    }
    else
    {
        NotifyBox(5000, "Gyro RAW:\n%s", ai.reason);
    }

    /* Update baseline for the next clip. */
    (void)gcs_find_latest_mp4(gcs_mp4_before, sizeof(gcs_mp4_before));
}

static volatile int auto_stop;
static volatile int auto_running;
static volatile int auto_saving;
static volatile int auto_in_rec;    /* the auto log has a clip that is not saved yet */

/* For the menu actions that take the log over: not while Canon records (the clip would lose its
 * log, and saving writes to the card), and not before the auto log has saved the last clip. */
static int gyro_busy(void)
{
    if (sync_raw) { NotifyBox(2500, "Stop RAW recording first"); return 1; }
    if (canon_is_recording()) { NotifyBox(2500, "Stop REC first"); return 1; }
    for (int w = 0; w < 100 && (auto_in_rec || auto_saving); w++) msleep(50);
    if (auto_in_rec || auto_saving) { NotifyBox(2500, "Busy saving previous clip"); return 1; }
    return 0;
}

static void gyro_sync_start(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!lv) { NotifyBox(2500, "Go to LiveView first"); return; }
    if (sync_manual && gp_sync_active) { NotifyBox(2500, "Sync already active"); return; }
    if (gyro_busy()) return;
    /* Claim manual ownership BEFORE disarming so auto_rec_task cannot re-arm in between. */
    take_semaphore(sync_lock, 0);
    sync_manual = 1;
    if (gp_sync_active && !sync_raw) gyro_disarm();
    gcs_mp4_before[0] = 0;
    (void)gcs_find_latest_mp4(gcs_mp4_before, sizeof(gcs_mp4_before));
    int armed = sync_raw ? 0 : gyro_arm(0);
    if (!armed) sync_manual = 0;
    give_semaphore(sync_lock);
    if (!armed) return;
    if (sync_stack) { free(sync_stack); sync_stack = NULL; }
    sync_task_id = (void *)(uintptr_t)task_create_own_stack("gyrosync", 0x1e, 0x2000,
                                                             (void *)sync_rec_task, (void *)0, &sync_stack);
    if (!sync_task_id)
    {
        gyro_disarm();
        sync_manual = 0;
        NotifyBox(3000, "gyroprb: task_create failed");
        return;
    }
    NotifyBox(5000, "Sync ON: close menu, press REC, record,\nthen Gyro -> Gyro log: stop");
}

static void gyro_sync_stop(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!sync_manual || !gp_sync_active) { NotifyBox(2500, "Sync not active"); return; }
    if (canon_is_recording()) { NotifyBox(2500, "Stop REC first"); return; }
    gyro_disarm();
    sync_stop = 1;
    for (int i = 0; i < 300 && !sync_done; i++) msleep(10);
    msleep(20);
    sync_task_id = 0;
    if (sync_done && sync_stack) { free(sync_stack); sync_stack = NULL; }
    gyro_save_clip(0);
    take_semaphore(sync_lock, 0);
    if (sync_done && !gp_auto_rec) sync_free();
    sync_manual = 0;
    give_semaphore(sync_lock);
}

/* auto_rec_task: stop, and free the buffers, unless a manual log or a RAW clip owns the sampler. */
static void auto_release(void)
{
    take_semaphore(sync_lock, 0);
    if (!sync_manual && !sync_raw)
    {
        if (gp_sync_active) gyro_disarm();
        sync_free();
    }
    give_semaphore(sync_lock);
}

/* For gyro_raw.c. The rings belong to the caller, so nothing is allocated and no hooks are needed.
 * Returns 0, or who has the sampler. */
const char *gp_raw_begin(void)
{
    const char *why = 0;
    take_semaphore(sync_lock, 0);
    if (sync_manual || cal_busy) why = "manual log or calibration running";
    else if (auto_in_rec || auto_saving) why = "the last clip is being saved";
    else
    {
        if (gp_sync_active) gyro_disarm();
        sync_free();
        sync_raw = 1;
    }
    give_semaphore(sync_lock);
    return why;
}

int gp_raw_sample(struct sync_imu *ring, uint32_t cap)
{
    save_is_auto = 0;
    save_aborted = 0;
    gp_sync_imu = ring;
    gp_raw_imu_cap = cap;
    gp_raw_on = 1;
    GP_DMB();
    if (!sampler_start(1)) return 0;
    if (!sync_spy_ok) return 0;
    gate_track_clip();
    return 1;
}

void gp_raw_sample_stop(void)
{
    if (gp_sync_active) gate_track_clip();
    gyro_disarm();
}

void gp_raw_end(void)
{
    gyro_disarm();
    gp_raw_on = 0;
    gp_sync_imu = NULL;
    gp_sync_imu_head = gp_sync_imu_n = 0;
    GP_DMB();
    sync_raw = 0;
}

/* Exposure of the whole clip. why is set if it is not certain. */
uint32_t gp_clip_exposure_us(char *why, size_t cap)
{
    int fixed = mode_n && mode_min == mode_max && (mode_min == 3 || mode_min == 1);    /* M, Tv */
    uint32_t us = shauto_n && shauto_min ? shutter_prop_us(shauto_min) : 0;
    why[0] = 0;
    if (gp_exposure_us) return (uint32_t)gp_exposure_us;
    if (!us && shut_n) us = shutter_prop_us(shut_min);
    if (!us)
        snprintf(why, cap, "shutter unknown");
    else if (!fixed)
        snprintf(why, cap, "shooting mode %d, need M or Tv", mode_max);
    else if (shut_min != shut_max || shauto_min != shauto_max)
        snprintf(why, cap, "shutter changed in the clip");
    return us;
}

static int auto_arm(void)
{
    int ok = 1;
    take_semaphore(sync_lock, 0);
    if (!sync_manual && !sync_raw) ok = gyro_arm(1);
    give_semaphore(sync_lock);
    return ok;
}

/* from mlv_lite, if that module is loaded: RAW video is on (no MP4, and it needs the memory) */
extern WEAK_FUNC(ret_0) int raw_video_is_on(void);

/* Always-armed Auto-REC task: arms RAM ring buffers in Movie LiveView BEFORE REC
 * (zero FIO during standby and active REC), tracks REC start/stop via PROP_MVR_REC_START,
 * disarms ~250 ms after stop to keep the readout tail, saves MVI_xxxx.GCSV after Canon
 * finalizes the MP4, and immediately re-arms for the next clip. */
static void *auto_task_id;
static void *auto_stack;

static void auto_rec_task(void *arg)
{
    (void)arg;
    int lv_stable = 0;
    int rec_idle_ticks = 0;
    int missed = 0;             /* a clip is being recorded without a gyro log */
    int retry_at = 0;           /* after a failed start: not again before this time */
    int last_state = -1;
    uint32_t last_rec_t = 0;

    auto_running = 1;
    while (!auto_stop)
    {
        if (sync_raw)
        {
            if (gp_sync_active) gate_track_clip();
            lv_stable = 0;
            msleep(100);
            continue;
        }

        if (sync_manual || cal_busy)
        {
            if (auto_in_rec)
            {
                if (gp_sync_active) gyro_disarm();
                auto_saving = 1;
                gyro_save_clip(1);
                auto_saving = 0;
                auto_in_rec = 0;
            }
            lv_stable = 0;
            rec_idle_ticks = 0;
            msleep(100);
            continue;
        }

        if (!auto_in_rec)
        {
            if (!gp_auto_rec || !lv || !is_movie_mode() || raw_video_is_on())
            {
                if (sync_manual) continue;
                auto_release();
                lv_stable = 0;
                msleep(100);
                continue;
            }

            if (!gp_sync_active)
            {
                int rec = 0;
                if (prop_read_int(PROP_MVR_REC_START, &rec))
                {
                    if (rec) missed = 1;
                    else if (missed)
                    {
                        missed = 0;
                        gp_logf("REC without gyro log, now %d ms: %s\n", (int)get_ms_clock(),
                                retry_at ? "start failed (memory or timer)" : "not started yet");
                    }
                }
                if (get_ms_clock() < 10000 || get_ms_clock() < retry_at)
                {
                    lv_stable = 0;
                    msleep(200);
                    continue;
                }
                if (++lv_stable < 20)
                {
                    msleep(50);
                    continue;
                }
                int v33 = 0;
                int ok33 = prop_read_int(PROP_MVR_REC_START, &v33);
                if (!ok33 || v33 != 0)
                {
                    msleep(50);
                    continue;
                }
                if (!gcs_mp4_before[0])
                    (void)gcs_find_latest_mp4(gcs_mp4_before, sizeof(gcs_mp4_before));
                last_state = -1;
                last_rec_t = 0;
                retry_at = auto_arm() ? 0 : get_ms_clock() + 5000;
                msleep(50);
                continue;
            }

            int v33 = 0;
            int ok33 = prop_read_int(PROP_MVR_REC_START, &v33);
            if (ok33 && v33 != 0)
            {
                uint32_t t = (uint32_t)(get_us_clock() - gp_sync_t0);
                gate_track_rec(1, 0);
                gate_track_rec(1, v33);
                if (sync_rec_n < SYNC_REC_MAX)
                {
                    struct sync_rec r = { t, 1, 0, 0, v33, 0, 0, 0 };
                    sync_rec[sync_rec_n++] = r;
                }
                last_state = v33 >= 2 ? 2 : 1;
                last_rec_t = t;
                auto_in_rec = 1;
                rec_idle_ticks = 0;
                gate_track_clip();
            }
            else if (gp_sync_imu_us_acc > 1800000000u)
            {
                gyro_disarm();
                lv_stable = 20;
            }
            else if (ok33 && v33 == 0 && gp_sync_mvrtc_n > SYNC_MVRTC_MAX / 2u && gp_sync_mp4tc_n == 0)
            {
                /* Disarm cleanly to reset free-run MVRTC instead of racing mvrtc_hook_c. */
                gyro_disarm();
                lv_stable = 20;
            }
            msleep(50);
            continue;
        }

        if (!lv || !is_movie_mode())
        {
            if (gp_sync_active) gyro_disarm();
            auto_saving = 1;
            gyro_save_clip(1);
            auto_saving = 0;
            auto_in_rec = 0;
            rec_idle_ticks = 0;
            lv_stable = 0;
            msleep(100);
            continue;
        }

        int v33 = 0;
        int ok33 = prop_read_int(PROP_MVR_REC_START, &v33);
        uint32_t t = (uint32_t)(get_us_clock() - gp_sync_t0);
        if (gp_sync_active)
            gate_track_rec(ok33, v33);
        int state = ok33 ? (v33 >= 2 ? 2 : (v33 == 1 ? 1 : 0)) : last_state;
        if (gp_sync_active && (t - last_rec_t >= 100000u || state != last_state) && sync_rec_n < SYNC_REC_MAX)
        {
            struct sync_rec r = { t, (uint8_t)ok33, 0, 0, v33, 0, 0, 0 };
            sync_rec[sync_rec_n++] = r;
            last_rec_t = t;
            last_state = state;
        }

        if (ok33 && v33 != 0)
        {
            if (!gp_sync_active)
            {
                /* Back-to-back clip started during the post-REC window: save clip 1 and re-arm. */
                auto_saving = 1;
                gyro_save_clip(1);
                auto_saving = 0;
                rec_idle_ticks = 0;
                auto_arm();
                gate_track_rec(1, 0);
                gate_track_rec(1, v33);
            }
            else
            {
                rec_idle_ticks = 0;
                gate_track_clip();
            }
        }
        else if (ok33 && v33 == 0)
        {
            rec_idle_ticks++;
            if (rec_idle_ticks == 5 && gp_sync_active)
            {
                gyro_disarm();
            }
            if (rec_idle_ticks >= 25)
            {
                if (gp_sync_active) gyro_disarm();
                auto_saving = 1;
                gyro_save_clip(1);
                auto_saving = 0;
                auto_in_rec = 0;
                rec_idle_ticks = 0;
                lv_stable = 20;
            }
        }
        msleep(50);
    }
    auto_running = 0;
}

static unsigned int auto_rec_cbr(unsigned int ctx)
{
    (void)ctx;
    if (gp_auto_rec && lv && is_movie_mode() && get_ms_clock() >= 10000 && !auto_task_id && !auto_stop)
    {
        uint32_t fl = cli();
        if (!auto_task_id)
        {
            auto_running = 1;
            sei(fl);
            auto_task_id = (void *)(uintptr_t)task_create_own_stack("gyroauto", 0x1e, 0x4000,
                                                                     (void *)auto_rec_task, (void *)0, &auto_stack);
            if (!auto_task_id) auto_running = 0;
            return 0;
        }
        sei(fl);
    }
    return 0;
}

/* Calibration helpers. Gyro bias is persisted via CONFIG_INT (and mirrored to
 * ML/LOGS/GYRO_CAL.CFG). Accel pose capture appends one 2 s mean to
 * GYRO_ACCEL_CAL.CSV for the host 6-face fit. */
static void gyro_cal_bias(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (sync_manual && gp_sync_active) { NotifyBox(2500, "Stop Gyro log first"); return; }
    if (gyro_busy()) return;
    cal_busy = 1;
    if (gp_sync_active) gyro_disarm();
    NotifyBox(3000, "Keep camera still 10 s...");
    int32_t sx = 0, sy = 0, sz = 0;
    const int n = 2000;
    for (int i = 0; i < n; i++)
    {
        struct imu_sample s;
        gp_read_imu(&s);
        sx += s.gp; sy += s.gy; sz += s.gr;
        msleep(5);
    }
    gyro_bias_x = sx / n;
    gyro_bias_y = sy / n;
    gyro_bias_z = sz / n;
    FILE *f = FIO_CreateFile("ML/LOGS/GYRO_CAL.CFG");
    if (f)
    {
        char b[128];
        int l = snprintf(b, sizeof(b), "bias_x=%d\nbias_y=%d\nbias_z=%d\n",
                         gyro_bias_x, gyro_bias_y, gyro_bias_z);
        FIO_WriteFile(f, b, l);
        FIO_CloseFile(f);
    }
    cal_busy = 0;
    NotifyBox(4000, "Gyro bias: %d,%d,%d counts\nsaved (persisted)",
              gyro_bias_x, gyro_bias_y, gyro_bias_z);
}

static void gyro_cal_accel_pose(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (sync_manual && gp_sync_active) { NotifyBox(2500, "Stop Gyro log first"); return; }
    if (gyro_busy()) return;
    cal_busy = 1;
    if (gp_sync_active) gyro_disarm();
    const int n = 400;          /* 2 s at 5 ms */
    int32_t sx = 0, sy = 0, sz = 0;
    for (int i = 0; i < n; i++)
    {
        struct imu_sample s;
        gp_read_imu(&s);
        sx += s.ax; sy += s.ay; sz += s.az;
        msleep(5);
    }
    int pose = gyro_accel_pose_n++;
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/GYRO_ACCEL_CAL.CSV");
    if (f)
    {
        char b[128];
        if (pose == 0)
            FIO_WriteFile(f, "pose,ax,ay,az\n", 14);
        int l = snprintf(b, sizeof(b), "%d,%d,%d,%d\n", pose, sx/n, sy/n, sz/n);
        FIO_WriteFile(f, b, l);
        FIO_CloseFile(f);
    }
    cal_busy = 0;
    NotifyBox(3500, "Accel pose %d saved: %d,%d,%d", pose, sx/n, sy/n, sz/n);
}

/* ------------------------------------------------------------------- menu */

static struct menu_entry gyro_menu[] = {
    {
        .name = "Auto log on REC",
        .priv = &gp_auto_rec,
        .max = 1,
        .choices = CHOICES("OFF", "ON"),
        .help = "Log while recording, save .GCSV after stop. Also for RAW video (MLV, CRM).",
    },
    {
        .name = "Save .SYNC debug log",
        .priv = &gp_save_sync,
        .max = 1,
        .choices = CHOICES("On fail only", "Always"),
        .help = "Save ML/LOGS/MVI_xxxx.SYNC diagnostics. Always saved if a clip falls back to RAW.",
    },
    {
        .name = "Gyro log: start (GCSV)",
        .select = gyro_sync_start,
        .help = "Manual synced IMU log (overrides Auto log for this clip).",
    },
    {
        .name = "Gyro log: stop (save GCSV)",
        .select = gyro_sync_stop,
        .help = "4K/Open Gate 25p, fixed shutter, one REC per log: MVI_xxxx.GCSV. Else _RAW.GCSV + .SYNC.",
    },
    {
        .name = "Calibrate: gyro bias (still 10s)",
        .select = gyro_cal_bias,
        .help = "Keep the camera still for 10 s; saves and persists gyro bias in counts.",
    },
    {
        .name = "Calibrate: accel pose (2s)",
        .select = gyro_cal_accel_pose,
        .help = "Capture one still 2 s accel mean (6 faces) for host accel calibration.",
    },
    MENU_EOL,
};

static unsigned int gyro_init(void)
{
    sync_lock = create_named_semaphore("gyro_lock", SEM_CREATE_UNLOCKED);
    menu_add("Gyro", gyro_menu, COUNT(gyro_menu) - 1);
    /* No FIO and no ROM/MMU patching in MODULE_INIT: on R8, LiveView is
     * already running (lv == 1) at module load time, so the 5 EIS/MP4TC
     * patches are installed lazily inside gyro_arm() (once Movie LV has
     * settled past 10 s or when the user explicitly starts Sync). */
    return 0;
}


static unsigned int gyro_deinit(void)
{
    auto_stop = 1;
    sync_stop = 1;
    gyro_disarm();
    if (sync_raw) gp_raw_end();
    for (int i = 0; i < 60 && auto_running; i++) msleep(50);
    for (int i = 0; i < 60 && sync_task_id && !sync_done; i++) msleep(50);
    gp_hooks_uninstall();
    if (!auto_running)
    {
        if (auto_stack) { free(auto_stack); auto_stack = NULL; }
        if (sync_done && sync_stack) { free(sync_stack); sync_stack = NULL; }
        sync_free();
    }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(gyro_init)
    MODULE_DEINIT(gyro_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(gp_sync_us)
    MODULE_CONFIG(gp_sync_sensor)
    MODULE_CONFIG(gp_sync_eis)
    MODULE_CONFIG(gp_auto_rec)
    MODULE_CONFIG(gp_save_sync)
    MODULE_CONFIG(gp_anchor_shift)
    MODULE_CONFIG(gp_exposure_us)
    MODULE_CONFIG(gp_raw_shift)
    MODULE_CONFIG(gyro_bias_x)
    MODULE_CONFIG(gyro_bias_y)
    MODULE_CONFIG(gyro_bias_z)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_VSYNC, gp_sync_vsync_cbr, 0)
    MODULE_CBR(CBR_SECONDS_CLOCK, auto_rec_cbr, 0)
MODULE_CBRS_END()
