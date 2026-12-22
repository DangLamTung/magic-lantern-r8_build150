/** gyroprb — LSM6DSR gyro/accelerometer probe for Canon EOS R8 1.5.0
 *
 * Read-only sensor probe + optional trigger of Canon's hidden GyroRec CSV logger.
 *
 * Sensor data (shared IS block, 0xD9005000):
 *   accel  X/Y/Z : 0xD90050AE / B0 / B2   (int16, raw LSM6DSR)
 *   gyro   Pitch : 0xD9005044             (int32, clamped to int16 by Canon getter)
 *          Yaw   : 0xD9005048
 *          Roll  : 0xD900504C
 *   Getters: GetAccelDataX/Y/Z 0xE0475ADF/E7/EF
 *            GetGyroDataPitch/Yaw/Roll 0xE0475F43/57/6B -> 0xE04FB488/49A/4AC
 *   (0xE04C5216 clamps the int32 to [-32767,32767]; raw LSM6DSR is int16 anyway.)
 *
 * Canon's own logger (ISManager command table 0xE2319C00):
 *   StartGyroRec     0xE0476C0D  (RAM)
 *   StartGyroCardRec 0xE0476C41  (CSV to B:/GyroRec_<n>.csv)
 *   payload = { mode(1=Gyro,2=Accel), dumpnum, freqdiv(default 2), sh_flag }
 *   CSV headers: Num,Pitch,Yaw,Roll,SH1,SH2 | Num,X,Y,Z,SH1,SH2
 *   The call is EXPERIMENTAL and must be tested on the body; it auto-stops after
 *   dumpnum samples. Run from LiveView; file appears on the SD card as
 *   GyroRec_<n>.csv (canonical path B:/GyroRec_%ld.csv).
 *
 * The probe writes:
 *   ML/LOGS/GYRO_PROBE.CSV  us,gx,gy,gz,ax,ay,az,axr,ayr,azr  (raw counts)
 *       gx = Pitch (+0x44), gy = Yaw (+0x48), gz = Roll (+0x4C)
 *       ax/ay/az = +0xAE/B0/B2, axr/ayr/azr = AccelRaw +0xB4/B6/B8
 *   ML/LOGS/GYRO_PROBE.LOG  summary + change-rate analysis
 *   ML/LOGS/ISBLK.BIN       0xD9005000..+0x600 raw snapshot
 *
 * Sync mode (menu: Sync start/stop) — for Gyroflow ms-level alignment:
 *   - BEST source: minimal SensorDriverState spy (global *0x16030 -> state_object;
 *     events (5,9)=srdvLvCvobVD [readout start] and (5,10)=readout done, measured
 *     13.9 ms at 24/25/30p, 12.2 ms at 50/60p, 3.1 ms at 120p, 2.6 ms at 180p).
 *     Runs in INT-10h; only raw timer + ring, then calls the original transition;
 *     no cli/sti, no FIO, no vsync_func().  Logged as SENS,<t>,<old>,<input>,<new>.
 *     Disable with gyro_probe.sync_sensor=0 if the body asserts.
 *   - fallback: CBR_VSYNC (R8 software tick, needs ml_lv_tick_start; see below).
 *   - an HPTimer ISR at 125 us stores IMU change samples
 *     (SENS/EIS/IMU use sync_now_us; VSYNC/REC keep independent get_us_clock());
 *   - fallback CBR_VSYNC tick timestamps every LiveView frame tick (same clock).
 *     NOTE: on R8 CBR_VSYNC is a SOFTWARE tick (state-object.c ml_lv_tick_task:
 *     msleep(2) + fps accumulator), not hardware VSYNC; it only starts if
 *     ml_lv_tick_start() ran (raw LV or us).  Diagnostic only.
 *   - the real hardware frame events come from the SensorDriverState spy above;
 *     see analysis/SENSOR_STATE_SYNC.md and GYRO_VIDEO_SYNC.md.
 *   - the task also reads REC state every few ms via prop_read_int():
 *       PROP_MVR_REC_START 0x80030033 (0/1/2), PROP_REC_TIME 0x80030005,
 *       PROP_MVR_REC 0x80030002, PROP_SHOOTING_TYPE 0x80040004.
 *     (R8 ML's RECORDING is shooting_type==4 = Movie mode, NOT recording;
 *      see propvalues.c:338-345, so it cannot be used as a REC anchor.)
 *   - stop writes MVI_xxxx.GCSV only if every gate in sync_compute_anchor()
 *     holds (4K25, one REC, real VD/readout, exposure); otherwise it keeps
 *     MVI_xxxx_RAW.GCSV and logs the reason.  ML/LOGS/MVI_xxxx.SYNC always.
 *   No FIO in CBR/task; all logging is RAM-only until the menu dump.
 *   SYNC.LOG format: VSYNC,<t_us> and REC,<t_us>,<ok33>,<v33>,<ok05>,<v05>,<ok02>,<v02>,<st>
 *   (t_us relative to sync start; VSYNC/REC use get_us_clock(), while
 *   GYRO_SYNC.CSV/EIS/SENS use sync_now_us() -- two clocks by design).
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

/* R8: CBR_VSYNC only ticks if ml_lv_tick_start() was called (raw_lv_enable or us).
 * Without raw LV (normal Canon MP4 recording) it does not run on its own. */
extern void ml_lv_tick_start(void);
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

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

#define PROBE_LOG       "ML/LOGS/GYRO_PROBE.LOG"

static CONFIG_INT("gyro_probe.sync_us", gp_sync_us, 125); /* HPTimer IMU sample period (us) */
static CONFIG_INT("gyro_probe.sync_sensor", gp_sync_sensor, 1); /* 1 = SensorDriverState spy (true HW readout events); 0 = skip */
static CONFIG_INT("gyro_probe.sync_eis", gp_sync_eis, 1);       /* 1 = capture EIS timer callbacks (EISSyncTimer0/1) */
static CONFIG_INT("gyro_probe.auto_rec", gp_auto_rec, 0);
static CONFIG_INT("gyro_probe.anchor_shift", gp_anchor_shift, -1); /* frames added to MVRTC-derived vt0; -1 provisional, 4K25 only */
static CONFIG_INT("gyro_probe.exposure_us", gp_exposure_us, 0); /* 0 = MP4 EXIF; >0 = explicit exposure for tests (20000 = 1/50) */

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
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logf_append(PROBE_LOG, buf);
}

static inline int16_t rd_i16(uint32_t addr)
{
    return *(volatile int16_t *)addr;
}

static inline int32_t rd_i32(uint32_t addr)
{
    return *(volatile int32_t *)addr;
}

static inline int16_t clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (int16_t)v;
}

struct imu_sample {
    int16_t ax, ay, az;
    int16_t axr, ayr, azr;   /* AccelRaw (+0xB4/B6/B8) */
    int16_t gp, gy, gr;
};

static void read_imu(struct imu_sample *s)
{
    /* Accel registers are unsigned offset-binary: 0x8000 = 0 g, ±16384 LSB = ±2 g. */
    /* Offset-binary decode, then Canon accel frame (-X,+Y,-Z) -> gyro chip frame. */
    s->ax = -(int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_X) ^ 0x8000u);
    s->ay =  (int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_Y) ^ 0x8000u);
    s->az = -(int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_Z) ^ 0x8000u);
    s->axr = -(int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_X_RAW) ^ 0x8000u);
    s->ayr =  (int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_Y_RAW) ^ 0x8000u);
    s->azr = -(int16_t)((uint16_t)rd_i16(IS_BLOCK + OFF_ACCEL_Z_RAW) ^ 0x8000u);
    s->gp = clamp16(rd_i32(IS_BLOCK + OFF_GYRO_PITCH));
    s->gy = clamp16(rd_i32(IS_BLOCK + OFF_GYRO_YAW));
    s->gr = clamp16(rd_i32(IS_BLOCK + OFF_GYRO_ROLL));
}

/* =============================== sync mode =============================== */
#define SYNC_IMU_MAX     120000u   /* change samples; 16 B each = 1.92 MB */
#define SYNC_VSYNC_MAX   6000u     /* 2 min at 50 fps */
#define SYNC_REC_MAX     4096u
#define SYNC_SENS_MAX    32768u

/* R8 SensorDriverState: global at 0x16030 -> struct state_object (see
 * platform/R8.150/include/platform/state-object.h).  Every sensor frame was
 * measured to pass (5,9)=srdvLvCvobVD -> (5,13) -> (5,14) -> (5,10)=readout
 * done -> (6,11); (5,10)-(5,9) is the real readout time.  ML's state-object
 * spy is disabled in core because its heavy vsync_func() ran inside INT-10h;
 * this spy is minimal: raw timer + ring only, then call the original transition. */
#define R8_SENSOR_DRIVER_STATE_GLOBAL 0x16030u
struct r8_state_object {
    const char *type;
    const char *name;
    uint32_t auto_sequence;
    void *state_transition;   /* +0x0c */
    void *state_matrix;       /* +0x10 */
    uint32_t max_inputs;      /* +0x14 */
    uint32_t max_states;      /* +0x18 */
    uint32_t current_state;   /* +0x1c */
};
typedef int (*r8_state_transition_fn)(void *self, void *x, uint32_t input, void *z, void *t);

struct sync_sens {
    uint32_t t_us;
    uint16_t old_state;
    uint16_t input;
    uint16_t new_state;
    int16_t  gx, gy, gz;      /* gyro snapshot at this readout event (Pitch/Yaw/Roll) */
};

static struct r8_state_object *sensor_obj;
static r8_state_transition_fn sensor_orig;
static volatile int sensor_installed;
static struct sync_sens *sync_sens;
static volatile uint32_t sync_sens_n;

/* EIS timer hook: EISSyncTimer0CBR 0xE0A0E2F6 / EISSyncTimer1CBR 0xE0A0E4B8.
 * Both prologues are 8 bytes: push.w {r1-r8,sb,lr}; mov r8,r1; mov r7,r0.
 * We replace them with ldr.w pc,[pc,#0] + &ARM trampoline (MMU page patch,
 * installed once at MODULE_INIT while LV is off), replay the prologue, log
 * {t_us, id, phase (0x502c+0x74), slice (0xD9005068), last_expiry, gyro}, then
 * resume the original body.  No cli/sti/FIO in the callback. */
#define EIS0_HOOK_ADDR 0xE0A0E2F6u
#define EIS1_HOOK_ADDR 0xE0A0E4B8u
#define EIS_HOOK_W0_OLD 0x43FEE92Du   /* push.w {r1-r8,sb,lr} */
#define EIS_HOOK_W1_OLD 0x46074688u   /* mov r8,r1 ; mov r7,r0 at +4 */
/* EIS0 is 2 mod 4: ldr.w pc,[pc,#2] reads the literal at EIS0+4 (same
 * placement as EIS1's ldr.w pc,[pc,#0]).  ML's patch_mmu.c uses the same
 * +2 trick for 2-mod-4 hook sites (patch_mmu.c:891-914). */
#define EIS0_HOOK_W0_NEW 0xF002F8DFu  /* ldr.w pc,[pc,#2] */
#define EIS1_HOOK_W0_NEW 0xF000F8DFu  /* ldr.w pc,[pc,#0] */
#define EIS_STATE_ADDR  0x0000502Cu
#define EIS_CALLER_HOOK_ADDR 0xE0A3A1A4u
#define EIS_CALLER_HOOK_W0_OLD 0x4C90B510u
#define EIS_CALLER_HOOK_W1_OLD 0x2A0069E2u
#define EIS_CALLER_HOOK_W0_NEW 0xF000F8DFu
#define SYNC_CALLER_MAX 4096u
#define MP4TC_HOOK_ADDR   0xE06CA5A8u /* MP4W_AppendTimeCode (0 mod 4) */
#define MP4TC_HOOK_W0_OLD 0x43FEE92Du /* stmdb sp!, {r1-r9, lr} */
#define MP4TC_HOOK_W1_OLD 0x0800F04Fu /* mov.w r8, #0 */
#define MP4TC_HOOK_W0_NEW 0xF000F8DFu /* ldr.w pc, [pc, #0] */
#define SYNC_MP4TC_MAX    4096u
#define MVRTC_HOOK_ADDR   0xE040A418u /* MVR_TimeCodeCountCBR (0 mod 4) */
#define MVRTC_HOOK_W0_OLD 0x4615B570u /* push {r4,r5,r6,lr}; mov r5, r2 */
#define MVRTC_HOOK_W1_OLD 0x460C680Bu /* ldr r3, [r1, #0]; mov r4, r1 */
#define MVRTC_HOOK_W0_NEW 0xF000F8DFu /* ldr.w pc, [pc, #0] */
#define SYNC_MVRTC_MAX    1024u
#define EIS_PHASE0_OFF  0x74u
#define EIS_PHASE1_OFF  0x70u
#define EIS_SLICE0_ADDR 0xD9005068u
#define EIS_SLICE1_ADDR 0xD900506Au
#define SYNC_EIS_MAX    32768u

struct sync_caller {
    uint32_t t_us;
    uint32_t lr;        /* caller of EIS sync invoker 0xE0A3A1A4 */
    uint32_t frame;     /* [0x92D0+0x14] frame counter */
};

struct sync_mp4tc {
    uint32_t t_us;
    uint32_t tc_raw;    /* 4-byte tmcd value pointed to by r1 */
    uint32_t vtimer;    /* [0x92D0+0x14] VtimerSig1 frame counter */
    uint32_t handle;    /* r0 MP4W handle */
};

struct sync_mvrtc {
    uint32_t t_us;
    uint32_t count;     /* *(uint32_t *)r1 timecode count */
    uint32_t arg;       /* r2 */
    uint32_t vtimer;    /* [0x92D0+0x14] VtimerSig1 frame counter */
};

struct sync_eis {
    uint32_t t_us;
    uint32_t last_expiry;
    uint8_t  id;
    uint8_t  phase;
    uint16_t slice;
    int16_t  gx, gy, gz;
    /* Canon processed gyro (HPFIN) and offsets; accel processed/raw. */
    int32_t  hx, hy, hz;          /* HPFIN +0x1C/20/24 */
    int16_t  ox, oy, oz;          /* HPFIN offset +0x50/52/54 */
    int16_t  ax, ay, az;          /* Accel +0xAE/B0/B2 */
    int16_t  axr, ayr, azr;       /* AccelRaw +0xB4/B6/B8 */
};

static struct sync_eis *sync_eis;
static volatile uint32_t sync_eis_n;
static struct sync_caller *sync_caller;
static volatile uint32_t sync_caller_n;
static volatile uint32_t sync_eis_lost;
static struct sync_mp4tc *sync_mp4tc;
static volatile uint32_t sync_mp4tc_n;
static volatile uint32_t sync_mp4tc_lost;
static struct sync_mvrtc *sync_mvrtc;
static volatile uint32_t sync_mvrtc_n;
static volatile int eis_hook_rc = -99;    /* 1 installed, <0 failure, -99 not tried */
static volatile int mp4tc_hook_rc = -99;  /* 1 installed, <0 failure, -99 not tried */

struct sync_imu {
    uint32_t t_us;
    int16_t ax, ay, az;          /* processed accel (+0xAE/B0/B2), offset-binary decoded */
    int16_t gp, gy, gr;
};

struct sync_rec {
    uint32_t t_us;
    uint8_t  ok33, ok05, ok02;
    int32_t  v33, v05, v02, st;
};

static struct sync_imu *sync_imu;
static volatile uint32_t sync_imu_head;
static volatile uint32_t sync_imu_lost;

/* v1 GCSV streaming: written directly to SD while REC runs; renamed to the
 * latest MVI_*.GCSV at stop so Gyroflow auto-pairs it with the MP4. */
static FILE *gcs_f;
static char *gcs_buf;
static size_t gcs_used;
static volatile uint32_t gcs_written;
static int gcs_ok;
static char gcs_mp4_before[32];
static char gcs_clip_base[32];
static int gyro_bias_x, gyro_bias_y, gyro_bias_z;
static int gyro_accel_pose_n;
static struct sync_rec *sync_rec;
static volatile uint32_t *sync_vsync;
static volatile uint32_t sync_imu_n, sync_vsync_n, sync_rec_n, sync_imu_wrapped;
static volatile int sync_active, sync_stop, sync_done, sync_auto;
static volatile uint64_t sync_t0;
/* Single timebase: the 8 kHz IMU HPTimer ISR owns the 20-bit timer extension
 * (sync_imu_last_timer + sync_imu_us_acc).  EIS and sensor ISRs timestamp
 * from that same clock, so they cannot drift/wrap if their own timer pauses
 * for more than 1.048 s.  VSYNC and REC deliberately keep the independent
 * get_us_clock()-sync_t0 clock (frame/record timing must not depend on the
 * gyro HPTimer); only EIS/SENS/IMU share sync_now_us(). */
static volatile uint32_t sync_imu_t0;
static volatile uint32_t sync_overruns;
static void *sync_task_id;
static struct imu_sample sync_prev;
static int sync_have_prev;
static volatile uint32_t sync_imu_last_timer; /* GET_DIGIC_TIMER() 20-bit */
static volatile uint32_t sync_imu_us_acc;     /* relative us, extended in ISR */

static inline uint32_t sync_now_us(uint32_t tv)
{
    uint32_t last = sync_imu_last_timer;
    uint32_t acc = sync_imu_us_acc;
    /* Mask first so a legitimate 20-bit timer wrap stays a small positive
     * delta.  If the ISR advanced `last` past our pre-read `tv`, the masked
     * delta is ~1.048 s (> half range) and is clamped to 0. */
    uint32_t delta = (tv - last) & (DIGIC_TIMER_MAX - 1);
    if (delta > DIGIC_TIMER_MAX / 2) delta = 0;
    return sync_imu_t0 + acc + delta;
}

/* EIS timer capture: ARM C, minimal.  Called from the ARM trampolines with
 * original r0 (last_expiry) and r1 (arg) saved.  Runs in HPTimer ISR context:
 * raw timer extension + phase/slice/gyro reads + ring write only. */
static void __attribute__((used, noinline, target("arm")))
eis_timer_capture_c(int id, uint32_t last_expiry, uint32_t arg, uint32_t lr)
{
    (void)arg;
    uint32_t tv = GET_DIGIC_TIMER();
    if (!sync_active || !sync_eis || !gp_sync_eis) return;
    if (sync_eis_n >= SYNC_EIS_MAX) { sync_eis_lost++; return; }

    struct sync_eis *r = &sync_eis[sync_eis_n++];
    struct imu_sample s;
    read_imu(&s);
    r->t_us = sync_now_us(tv);
    r->last_expiry = last_expiry;
    r->id = (uint8_t)id;
    r->phase = (uint8_t)*(volatile uint32_t *)(uintptr_t)(EIS_STATE_ADDR +
                (id ? EIS_PHASE1_OFF : EIS_PHASE0_OFF));
    r->slice = (uint16_t)*(volatile uint16_t *)(uintptr_t)(id ? EIS_SLICE1_ADDR : EIS_SLICE0_ADDR);
    r->gx = s.gp; r->gy = s.gy; r->gz = s.gr;
    r->hx = rd_i32(IS_BLOCK + 0x1C);
    r->hy = rd_i32(IS_BLOCK + 0x20);
    r->hz = rd_i32(IS_BLOCK + 0x24);
    r->ox = rd_i16(IS_BLOCK + 0x50);
    r->oy = rd_i16(IS_BLOCK + 0x52);
    r->oz = rd_i16(IS_BLOCK + 0x54);
    r->ax = s.ax; r->ay = s.ay; r->az = s.az;
    r->axr = s.axr; r->ayr = s.ayr; r->azr = s.azr;
    (void)lr;
}

/* Called from the 0xE0A3A1A4 hook with original caller LR (r0, loaded from
 * [sp,#4] after push {r4,lr}).  Reads frame counter 0x92D0+0x14; no FIO. */
static void __attribute__((used, noinline)) eis_sync_caller_c(uint32_t lr)
{
    if (!sync_active || !sync_caller) return;
    if (sync_caller_n >= SYNC_CALLER_MAX) return;
    struct sync_caller *r = &sync_caller[sync_caller_n++];
    r->t_us = sync_now_us(GET_DIGIC_TIMER());
    r->lr = lr;
    r->frame = *(volatile uint32_t *)(uintptr_t)(0x92D0u + 0x14u);
}

/* Hook entry 0xE0A3A1A4: replay `push {r4,lr}`, log LR, reload r4=0x92D0,
 * r2=[r4,#0x1c] and `cmp r2,#0`, resume at 0xE0A3A1AC.  The original words at
 * 0xE0A3A1A8 (`ldr r2,[r4,#28]`) and 0xE0A3A1AA (`cmp r2,#0`) are overwritten
 * by the trampoline literal; the following `beq` at A1AC depends on N/Z flags. */
static void __attribute__((naked, target("arm"))) eis_sync_caller_hook_arm(void)
{
    __asm__ volatile(
        "push {r4, lr}\n"
        "ldr r0, [sp, #4]\n"          /* original caller LR ([sp]=r4) */
        "bl eis_sync_caller_c\n"
        "mov r4, #0x00009000\n"
        "orr r4, r4, #0x00000200\n"
        "orr r4, r4, #0x000000D0\n"   /* 0x92D0 */
        "ldr r2, [r4, #28]\n"
        "cmp r2, #0\n"                 /* A1AA: beq at A1AC needs N/Z */
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00A00000\n"
        "orr r12, r12, #0x0003A000\n"
        "orr r12, r12, #0x00000100\n"
        "orr r12, r12, #0x000000A0\n"
        "orr r12, r12, #0x0000000C\n"
        "orr r12, r12, #1\n"          /* 0xE0A3A1AC | Thumb */
        "bx r12\n"
    );
}

static uint32_t rd_u32_safe(uint32_t addr)
{
    if (addr < 0x1000u) return 0xFFFFFFFFu;
    if ((addr & 3u) == 0u) return *(volatile uint32_t *)(uintptr_t)addr;
    if ((addr & 1u) == 0u)
    {
        uint32_t lo = *(volatile uint16_t *)(uintptr_t)addr;
        uint32_t hi = *(volatile uint16_t *)(uintptr_t)(addr + 2u);
        return lo | (hi << 16);
    }
    return 0xFFFFFFFFu;
}

static void __attribute__((used, noinline)) mp4tc_hook_c(uint32_t h, uint32_t p_tc)
{
    uint32_t tv = GET_DIGIC_TIMER();
    if (!sync_active || !sync_mp4tc) return;
    if (sync_mp4tc_n >= SYNC_MP4TC_MAX) { sync_mp4tc_lost++; return; }
    struct sync_mp4tc *r = &sync_mp4tc[sync_mp4tc_n++];
    r->t_us = sync_now_us(tv);
    r->tc_raw = rd_u32_safe(p_tc);
    r->vtimer = *(volatile uint32_t *)(uintptr_t)(0x92D0u + 0x14u);
    r->handle = h;
}

static void __attribute__((used, noinline)) mvrtc_hook_c(uint32_t p_cnt, uint32_t arg)
{
    uint32_t tv = GET_DIGIC_TIMER();
    if (!sync_active || !sync_mvrtc) return;
    if (sync_mvrtc_n >= SYNC_MVRTC_MAX) return;
    struct sync_mvrtc *r = &sync_mvrtc[sync_mvrtc_n++];
    r->t_us = sync_now_us(tv);
    r->count = rd_u32_safe(p_cnt);
    r->arg = arg;
    r->vtimer = *(volatile uint32_t *)(uintptr_t)(0x92D0u + 0x14u);
}

/* Hook MP4W_AppendTimeCode (0xE06CA5A8): replay stmdb sp!,{r1-r9,lr} + mov r8,#0 */
static void __attribute__((naked, target("arm"))) mp4tc_hook_arm(void)
{
    __asm__ volatile(
        "push {r1-r9, lr}\n"
        "push {r0-r3}\n"
        "bl mp4tc_hook_c\n"
        "pop {r0-r3}\n"
        "mov r8, #0\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x006C0000\n"
        "orr r12, r12, #0x0000A500\n"
        "orr r12, r12, #0x000000B0\n"
        "orr r12, r12, #1\n"          /* 0xE06CA5B0 | Thumb */
        "bx r12\n"
    );
}

/* Hook MVR_TimeCodeCountCBR (0xE040A418): replay push {r4-r6,lr}; mov r5,r2; ldr r3,[r1]; mov r4,r1 */
static void __attribute__((naked, target("arm"))) mvrtc_hook_arm(void)
{
    __asm__ volatile(
        "push {r4, r5, r6, lr}\n"
        "push {r0-r3}\n"
        "mov r0, r1\n"
        "mov r1, r2\n"
        "bl mvrtc_hook_c\n"
        "pop {r0-r3}\n"
        "mov r5, r2\n"
        "ldr r3, [r1, #0]\n"
        "mov r4, r1\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00400000\n"
        "orr r12, r12, #0x0000A400\n"
        "orr r12, r12, #0x00000020\n"
        "orr r12, r12, #1\n"          /* 0xE040A420 | Thumb */
        "bx r12\n"
    );
}

/* ARM trampolines: replay push {r1-r8,sb,lr}; save r0-r3; call C; restore
 * original r0/r1 into r7/r8; resume original body at +8 in Thumb state. */
static void __attribute__((naked, target("arm"))) eis_timer0_hook_arm(void)
{
    __asm__ volatile(
        "push {r1-r8, r9, lr}\n"
        "push {r0-r3}\n"
        "ldr r1, [sp]\n"              /* original last_expiry */
        "ldr r2, [sp, #4]\n"          /* original arg */
        "mov r3, lr\n"                /* caller return */
        "mov r0, #0\n"                /* id 0 */
        "bl eis_timer_capture_c\n"
        "pop {r0-r3}\n"
        "mov r8, r1\n"
        "mov r7, r0\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00A00000\n"
        "orr r12, r12, #0x0000E200\n"
        "orr r12, r12, #0x000000FE\n"
        "orr r12, r12, #1\n"          /* 0xE0A0E2FE | Thumb */
        "bx r12\n"
    );
}

static void __attribute__((naked, target("arm"))) eis_timer1_hook_arm(void)
{
    __asm__ volatile(
        "push {r1-r8, r9, lr}\n"
        "push {r0-r3}\n"
        "ldr r1, [sp]\n"
        "ldr r2, [sp, #4]\n"
        "mov r3, lr\n"
        "mov r0, #1\n"
        "bl eis_timer_capture_c\n"
        "pop {r0-r3}\n"
        "mov r8, r1\n"
        "mov r7, r0\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00A00000\n"
        "orr r12, r12, #0x0000E400\n"
        "orr r12, r12, #0x000000C0\n"
        "orr r12, r12, #1\n"          /* 0xE0A0E4C0 | Thumb */
        "bx r12\n"
    );
}

static int eis_hook_install(void)
{
    if (!gp_sync_eis) { eis_hook_rc = -1; return -1; }
    if (eis_hook_rc != -99) return eis_hook_rc;
    uint32_t a0 = *(volatile uint32_t *)(uintptr_t)EIS0_HOOK_ADDR;
    uint32_t a1 = *(volatile uint32_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4);
    uint32_t b0 = *(volatile uint32_t *)(uintptr_t)EIS1_HOOK_ADDR;
    uint32_t b1 = *(volatile uint32_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4);
    uint32_t c0 = *(volatile uint32_t *)(uintptr_t)EIS_CALLER_HOOK_ADDR;
    uint32_t c1 = *(volatile uint32_t *)(uintptr_t)(EIS_CALLER_HOOK_ADDR + 4);
    if (a0 != EIS_HOOK_W0_OLD || a1 != EIS_HOOK_W1_OLD ||
        b0 != EIS_HOOK_W0_OLD || b1 != EIS_HOOK_W1_OLD ||
        c0 != EIS_CALLER_HOOK_W0_OLD || c1 != EIS_CALLER_HOOK_W1_OLD)
    {
        eis_hook_rc = -4;
        return -4;
    }
    struct patch ps[6];
    memset(ps, 0, sizeof(ps));
    ps[0].addr = (uint8_t *)(uintptr_t)EIS0_HOOK_ADDR;
    ps[0].old_value = EIS_HOOK_W0_OLD; ps[0].new_value = EIS0_HOOK_W0_NEW;
    ps[0].size = 4; ps[0].is_instruction = 1; ps[0].keep_rom_memtype = 1;
    ps[0].description = "gyroprb: EIS timer0 ldr.w pc,#2";
    ps[1].addr = (uint8_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4);
    ps[1].old_value = EIS_HOOK_W1_OLD; ps[1].new_value = (uint32_t)(uintptr_t)&eis_timer0_hook_arm;
    ps[1].size = 4; ps[1].is_instruction = 0; ps[1].keep_rom_memtype = 1;
    ps[1].description = "gyroprb: EIS timer0 target";
    ps[2].addr = (uint8_t *)(uintptr_t)EIS1_HOOK_ADDR;
    ps[2].old_value = EIS_HOOK_W0_OLD; ps[2].new_value = EIS1_HOOK_W0_NEW;
    ps[2].size = 4; ps[2].is_instruction = 1; ps[2].keep_rom_memtype = 1;
    ps[2].description = "gyroprb: EIS timer1 ldr.w pc,#0";
    ps[3].addr = (uint8_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4);
    ps[3].old_value = EIS_HOOK_W1_OLD; ps[3].new_value = (uint32_t)(uintptr_t)&eis_timer1_hook_arm;
    ps[3].size = 4; ps[3].is_instruction = 0; ps[3].keep_rom_memtype = 1;
    ps[3].description = "gyroprb: EIS timer1 target";
    ps[4].addr = (uint8_t *)(uintptr_t)EIS_CALLER_HOOK_ADDR;
    ps[4].old_value = EIS_CALLER_HOOK_W0_OLD; ps[4].new_value = EIS_CALLER_HOOK_W0_NEW;
    ps[4].size = 4; ps[4].is_instruction = 1; ps[4].keep_rom_memtype = 1;
    ps[4].description = "gyroprb: EIS sync invoker ldr.w pc,#0";
    ps[5].addr = (uint8_t *)(uintptr_t)(EIS_CALLER_HOOK_ADDR + 4);
    ps[5].old_value = EIS_CALLER_HOOK_W1_OLD; ps[5].new_value = (uint32_t)(uintptr_t)&eis_sync_caller_hook_arm;
    ps[5].size = 4; ps[5].is_instruction = 0; ps[5].keep_rom_memtype = 1;
    ps[5].description = "gyroprb: EIS sync invoker target";

    if (mmu_reserve_pages_for_patches(ps, 6) != 0)
    {
        eis_hook_rc = -20;   /* no pages/heap: leave the ROM untouched */
        return eis_hook_rc;
    }
    int rc = apply_patches(ps, 6);
    if (rc != 0)
    {
        eis_hook_rc = -10 - rc;
        return eis_hook_rc;
    }
    if (*(volatile uint32_t *)(uintptr_t)EIS0_HOOK_ADDR != EIS0_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_timer0_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)EIS1_HOOK_ADDR != EIS1_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_timer1_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)EIS_CALLER_HOOK_ADDR != EIS_CALLER_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS_CALLER_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_sync_caller_hook_arm)
    {
        eis_hook_rc = -5;
        return -5;
    }
    eis_hook_rc = 1;
    return 1;
}

static int mp4tc_hook_install(void)
{
    if (mp4tc_hook_rc != -99) return mp4tc_hook_rc;
    uint32_t m0 = *(volatile uint32_t *)(uintptr_t)MP4TC_HOOK_ADDR;
    uint32_t m1 = *(volatile uint32_t *)(uintptr_t)(MP4TC_HOOK_ADDR + 4);
    uint32_t v0 = *(volatile uint32_t *)(uintptr_t)MVRTC_HOOK_ADDR;
    uint32_t v1 = *(volatile uint32_t *)(uintptr_t)(MVRTC_HOOK_ADDR + 4);
    if (m0 != MP4TC_HOOK_W0_OLD || m1 != MP4TC_HOOK_W1_OLD ||
        v0 != MVRTC_HOOK_W0_OLD || v1 != MVRTC_HOOK_W1_OLD)
    {
        mp4tc_hook_rc = -4;
        return -4;
    }
    struct patch ps[4];
    memset(ps, 0, sizeof(ps));
    ps[0].addr = (uint8_t *)(uintptr_t)MP4TC_HOOK_ADDR;
    ps[0].old_value = MP4TC_HOOK_W0_OLD; ps[0].new_value = MP4TC_HOOK_W0_NEW;
    ps[0].size = 4; ps[0].is_instruction = 1; ps[0].keep_rom_memtype = 1;
    ps[0].description = "gyroprb: MP4W_AppendTimeCode ldr.w pc,#0";
    ps[1].addr = (uint8_t *)(uintptr_t)(MP4TC_HOOK_ADDR + 4);
    ps[1].old_value = MP4TC_HOOK_W1_OLD; ps[1].new_value = (uint32_t)(uintptr_t)&mp4tc_hook_arm;
    ps[1].size = 4; ps[1].is_instruction = 0; ps[1].keep_rom_memtype = 1;
    ps[1].description = "gyroprb: MP4W_AppendTimeCode target";
    ps[2].addr = (uint8_t *)(uintptr_t)MVRTC_HOOK_ADDR;
    ps[2].old_value = MVRTC_HOOK_W0_OLD; ps[2].new_value = MVRTC_HOOK_W0_NEW;
    ps[2].size = 4; ps[2].is_instruction = 1; ps[2].keep_rom_memtype = 1;
    ps[2].description = "gyroprb: MVR_TimeCodeCountCBR ldr.w pc,#0";
    ps[3].addr = (uint8_t *)(uintptr_t)(MVRTC_HOOK_ADDR + 4);
    ps[3].old_value = MVRTC_HOOK_W1_OLD; ps[3].new_value = (uint32_t)(uintptr_t)&mvrtc_hook_arm;
    ps[3].size = 4; ps[3].is_instruction = 0; ps[3].keep_rom_memtype = 1;
    ps[3].description = "gyroprb: MVR_TimeCodeCountCBR target";

    if (mmu_reserve_pages_for_patches(ps, 4) != 0)
    {
        mp4tc_hook_rc = -20;   /* no pages/heap: leave the ROM untouched */
        return mp4tc_hook_rc;
    }
    int rc = apply_patches(ps, 4);
    if (rc != 0)
    {
        mp4tc_hook_rc = -10 - rc;
        return mp4tc_hook_rc;
    }
    if (*(volatile uint32_t *)(uintptr_t)MP4TC_HOOK_ADDR != MP4TC_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(MP4TC_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&mp4tc_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)MVRTC_HOOK_ADDR != MVRTC_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(MVRTC_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&mvrtc_hook_arm)
    {
        mp4tc_hook_rc = -5;
        return -5;
    }
    mp4tc_hook_rc = 1;
    return 1;
}

/* Minimal read-only SensorDriverState spy: runs in Canon's INT-10h state
 * transition context.  ONLY reads the 20-bit timer + ring; no cli/sti, no FIO,
 * no logging, no vsync_func()/CBR calls.  old_state/readout events are
 * (5,9)=srdvLvCvobVD and (5,10)=LV readout done.  */
static int FAST sensor_spy(void *self, void *x, uint32_t input, void *z, void *t)
{
    uint32_t tv = GET_DIGIC_TIMER();

    uint32_t old = sensor_obj ? (uint32_t)*(volatile uint32_t *)((uint8_t *)sensor_obj + 0x1c) : 0;
    int ret = sensor_orig ? sensor_orig(self, x, input, z, t) : 0;

    if (sync_active && sensor_installed && self == (void *)sensor_obj && old == 5 &&
        (input == 9 || input == 10 || input == 13 || input == 14))
    {
        if (sync_sens_n < SYNC_SENS_MAX)
        {
            struct sync_sens *r = &sync_sens[sync_sens_n++];
            struct imu_sample s;
            read_imu(&s);
            r->t_us = sync_now_us(tv);
            r->old_state = (uint16_t)old;
            r->input = (uint16_t)input;
            r->new_state = (uint16_t)*(volatile uint32_t *)((uint8_t *)sensor_obj + 0x1c);
            r->gx = s.gp; r->gy = s.gy; r->gz = s.gr;
        }
    }
    return ret;
}

static int sensor_install(void)
{
    if (!gp_sync_sensor) return 0;
    if (sensor_installed) return 1;
    uint32_t p = *(volatile uint32_t *)(uintptr_t)R8_SENSOR_DRIVER_STATE_GLOBAL;
    if (p < 0x01000000u || p >= 0x80000000u) return 0;
    struct r8_state_object *o = (struct r8_state_object *)(uintptr_t)p;
    const char *type = *(const char **)(uintptr_t)o;
    if (!type || strcmp(type, "StateObject") != 0) return 0;
    void *orig = *(void **)((uint8_t *)o + 0x0c);
    if (!orig || orig == (void *)sensor_spy) return 0;
    sensor_obj = o;
    sensor_orig = (r8_state_transition_fn)orig;
    sensor_installed = 1;
    *(void **)((uint8_t *)o + 0x0c) = (void *)sensor_spy;
    gp_logf("SYNC sensor spy installed: obj=%08X orig=%08X state=%d inputs=%d states=%d\n",
            (unsigned)p, (unsigned)(uintptr_t)orig,
            (unsigned)*(volatile uint32_t *)((uint8_t *)o + 0x1c),
            (unsigned)*(volatile uint32_t *)((uint8_t *)o + 0x14),
            (unsigned)*(volatile uint32_t *)((uint8_t *)o + 0x18));
    return 1;
}

static void sensor_restore(void)
{
    if (!sensor_installed || !sensor_obj || !sensor_orig) return;
    /* Never overwrite a transition pointer Canon replaced while we were
     * active; only restore if our spy is still installed. */
    if (*(void **)((uint8_t *)sensor_obj + 0x0c) == (void *)sensor_spy)
        *(void **)((uint8_t *)sensor_obj + 0x0c) = (void *)sensor_orig;
    else
        gp_logf("SYNC sensor spy: transition ptr changed, not overwriting\n");
    sensor_installed = 0;
    gp_logf("SYNC sensor spy restored: obj=%08X orig=%08X\n",
            (unsigned)(uintptr_t)sensor_obj, (unsigned)(uintptr_t)sensor_orig);
}

/* CBR_VSYNC: timestamp each LiveView frame.  RAM only; no FIO/locks. */
static unsigned int gyro_sync_vsync_cbr(unsigned int ctx)
{
    (void)ctx;
    if (sync_active && sync_vsync && sync_vsync_n < SYNC_VSYNC_MAX)
    {
        uint32_t t = (uint32_t)(get_us_clock() - sync_t0);
        sync_vsync[sync_vsync_n++] = t;
    }
    return 0;
}

/* High-rate IMU sampler: HPTimer ISR at gyro_probe.sync_us (default 125 us = 8 kHz).
 * ISR context: only raw timer + shmem reads + ring write; never FIO/prop.
 * Store a sample only when any gyro/accel value changes (so the CSV is the
 * change stream, timestamped by the poll where the new value was first seen;
 * timestamp error is within one sample period). */
static int sync_period_us(void)
{
    int period = gp_sync_us;
    if (period < 50) period = 50;
    if (period > 1000) period = 1000;
    return period;
}

static void FAST sync_imu_overrun(int last_expiry, void *unused);

static void FAST sync_imu_cbr(int last_expiry, void *unused)
{
    (void)unused;
    if (!sync_active) return;
    int period = sync_period_us();
    SetHPTimerNextTick(last_expiry, period, sync_imu_cbr, sync_imu_overrun, 0);

    /* Do NOT call get_us_clock() here: it uses cli()/sti() (shoot.c:398-413)
     * and this is HPTimer interrupt context.  Extend the same 20-bit 1 us
     * DIGIC timer (0xC0242014) manually instead. */
    uint32_t tv = GET_DIGIC_TIMER();
    uint32_t delta = (tv - sync_imu_last_timer) & (DIGIC_TIMER_MAX - 1);
    sync_imu_last_timer = tv;
    sync_imu_us_acc += delta;

    struct imu_sample cur;
    read_imu(&cur);
    if (!sync_have_prev ||
        cur.ax != sync_prev.ax || cur.ay != sync_prev.ay || cur.az != sync_prev.az ||
        cur.gp != sync_prev.gp || cur.gy != sync_prev.gy || cur.gr != sync_prev.gr)
    {
        {
            uint32_t idx = sync_imu_head;
            if (sync_imu_n >= SYNC_IMU_MAX && idx == gcs_written)
                sync_imu_lost++;
            struct sync_imu *p = &sync_imu[idx];
            p->t_us = sync_imu_t0 + sync_imu_us_acc;
            p->ax = cur.ax; p->ay = cur.ay; p->az = cur.az;
            p->gp = cur.gp; p->gy = cur.gy; p->gr = cur.gr;
            idx++;
            if (idx >= SYNC_IMU_MAX) idx = 0;
            sync_imu_head = idx;
            if (sync_imu_n < SYNC_IMU_MAX) sync_imu_n++;
            else sync_imu_wrapped++;
        }
        sync_prev = cur;
        sync_have_prev = 1;
    }
}

static void FAST sync_imu_overrun(int last_expiry, void *unused)
{
    (void)unused;
    sync_overruns++;
    if (sync_active)
        SetHPTimerAfterNow(sync_period_us(), sync_imu_cbr, sync_imu_overrun, 0);
}

/* REC-state poller.  Runs in a normal task (prop_read_int is a synchronous
 * PropMgr message and may block for ms); it does NOT sample IMU, so its
 * blocking never creates IMU gaps.  Every row is timestamped before the reads. */
static int gcs_find_latest_mp4(char *out, size_t cap)
{
    struct fio_file *file = alloc_fio_file();
    char best[32] = "";
    if (!file) return -1;
    struct fio_dirent *dirent = FIO_FindFirstEx("B:/DCIM/100CANON", file);
    if (!IS_ERROR(dirent))
    {
        do
        {
            struct file_info fi = convert_fio_file_info(file);
            if (fi.mode & ATTR_DIRECTORY) continue;
            const char *n = fi.name;
            size_t len = strlen(n);
            if (len >= 8 && len < sizeof(best) &&
                n[0]=='M' && n[1]=='V' && n[2]=='I' &&
                n[len-4]=='.' && (n[len-3]=='M'||n[len-3]=='m') &&
                (n[len-2]=='P'||n[len-2]=='p') && (n[len-1]=='4'))
            {
                if (strcmp(n, best) > 0)
                {
                    strncpy(best, n, sizeof(best)-1);
                    best[sizeof(best)-1] = 0;
                }
            }
        }
        while (FIO_FindNextEx(dirent, file) == 0);
        FIO_FindClose(dirent);
    }
    free(file);
    if (!best[0]) return -2;
    strncpy(out, best, cap-1);
    out[cap-1] = 0;
    return 0;
}

static int gcs_open(void)
{
    gcs_ok = 0;
    gcs_clip_base[0] = 0;       /* never pair with the previous clip */
    if (!gcs_buf) gcs_buf = malloc(65536);
    if (!gcs_buf) return 0;
    gcs_mp4_before[0] = 0;
    (void)gcs_find_latest_mp4(gcs_mp4_before, sizeof(gcs_mp4_before));
    gcs_f = FIO_CreateFile("ML/LOGS/GYRO_SYNC.GCSV");
    if (!gcs_f) return 0;
    gcs_used = 0;
    gcs_written = 0;
    const char *hdr =
        "GYROFLOW IMU LOG\n"
        "version,1.3\n"
        "id,canon_eos_r8_gyro_probe\n"
        "orientation,XYZ\n"
        "vendor,Canon\n"
        "videofilename,UNKNOWN\n"
        "frame_readout_time,0.000000\n"
        "frame_readout_direction,0\n"
        "tscale,0.000001\n"
        "gscale,0.000174532925\n"
        "ascale,0.00006103515625\n"
        "t,gx,gy,gz,ax,ay,az\n";
    FIO_WriteFile(gcs_f, hdr, strlen(hdr));
    return 1;
}

static void gcs_drain(void)
{
    if (!gcs_f || !gcs_buf) return;
    while (gcs_written != sync_imu_head)
    {
        struct sync_imu *p = &sync_imu[gcs_written];
        gcs_written++;
        if (gcs_written >= SYNC_IMU_MAX) gcs_written = 0;
        char line[256];
        int n = snprintf(line, sizeof(line),
                         "%d,%d,%d,%d,%d,%d,%d\n",
                         p->t_us,
                         p->gp - gyro_bias_x, p->gy - gyro_bias_y, p->gr - gyro_bias_z,
                         p->ax, p->ay, p->az);
        if (n <= 0 || n >= (int)sizeof(line)) continue;
        if (gcs_used + (size_t)n > 65536)
        {
            FIO_WriteFile(gcs_f, gcs_buf, gcs_used);
            gcs_used = 0;
        }
        memcpy(gcs_buf + gcs_used, line, n);
        gcs_used += n;
    }
    if (gcs_used >= 32768)
    {
        FIO_WriteFile(gcs_f, gcs_buf, gcs_used);
        gcs_used = 0;
    }
}

static void gcs_abort(void)
{
    if (!gcs_f) return;
    if (gcs_used) FIO_WriteFile(gcs_f, gcs_buf, gcs_used);
    gcs_used = 0;
    FIO_CloseFile(gcs_f);
    gcs_f = 0;
    gcs_ok = 0;
}

/* ==================== synced-GCSV gates (4K25 only) ====================
 * SYNCED is written only if every gate below holds; anything else keeps the
 * raw stream and logs the reason.  There are no fallback guesses here. */
#define GATE_PERIOD_US      40000u
#define GATE_FPS            25u
#define GATE_WIDTH          3840u
#define GATE_HEIGHT         2160u
#define GATE_TC_RATE_25P    0x9C4u          /* timecode object rate, fps * 100 */
#define TC_OBJ_GLOBAL       0x5928u         /* -> timecode object: +0x20 DF flag, +0x68 rate */
#define MP4_BUF_SIZE        65536u
#define EXPOSURE_MIN_US     100u
#define IMU_MAX_GAP_US      20000u

struct mp4_info {
    int      moov_ok;           /* video track parsed completely */
    uint32_t codec;             /* sample entry fourcc */
    uint32_t width, height;
    uint32_t frames;            /* stsz sample count */
    uint32_t timescale;
    int      cfr25;             /* every stts delta is exactly timescale/25 */
    uint32_t exif_exposure_us;  /* 0 = missing, invalid or ambiguous */
};

struct sync_anchor_info {
    int      ok;
    char     reason[96];        /* why the clip stays RAW */
    uint32_t vd0_us;            /* real SENS (5,9) of frame 0 */
    uint32_t anchor_us;         /* vd0 + readout/2 - exposure/2 */
    uint32_t clip_end_us;
    uint32_t readout_us;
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
    if (!sync_eis || !sync_caller || !sync_caller_n || !nframes) return 0;
    uint32_t cap = nframes + 4u;
    uint16_t *vals = malloc(4u * cap * sizeof(uint16_t));
    if (!vals) return 0;
    uint32_t cnt[4] = {0, 0, 0, 0};
    uint32_t ci = 0;
    for (uint32_t i = 0; i < sync_eis_n; i++)
    {
        const struct sync_eis *e = &sync_eis[i];
        if (e->phase >= 4u || e->id > 1u) continue;
        if (e->t_us < caller0 || e->t_us > clip_end) continue;
        while (ci + 1u < sync_caller_n && sync_caller[ci + 1u].t_us <= e->t_us) ci++;
        if (sync_caller[ci].t_us > e->t_us) continue;
        uint32_t d = e->t_us - sync_caller[ci].t_us;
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

static uint32_t bswap32(uint32_t w)
{
    return ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
           ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static uint32_t le16(const uint8_t *p)
{
    return ((uint32_t)p[1] << 8) | p[0];
}

/* ExposureTime (0x829A) of one little-endian TIFF block, us; 0 = none. */
static uint32_t tiff_exposure_us(const uint8_t *t, uint32_t len)
{
    uint32_t ifd = 8;
    for (int depth = 0; depth < 2; depth++)
    {
        if (ifd > len || len - ifd < 2u) return 0;
        uint32_t n = le16(t + ifd);
        uint32_t exif = 0;
        if (n > 512u || (len - ifd - 2u) / 12u < n) return 0;
        for (uint32_t i = 0; i < n; i++)
        {
            const uint8_t *e = t + ifd + 2u + i * 12u;
            uint32_t tag = le16(e), type = le16(e + 2), cnt = le32(e + 4), val = le32(e + 8);
            if (tag == 0x829Au && type == 5u && cnt == 1u)
            {
                if (val > len || len - val < 8u) return 0;
                uint32_t num = le32(t + val), den = le32(t + val + 4u);
                if (!num || !den) return 0;
                uint64_t us = ((uint64_t)num * 1000000u + den / 2u) / den;
                return us > 60000000u ? 0 : (uint32_t)us;
            }
            if (tag == 0x8769u) exif = val;
        }
        if (!exif) return 0;
        ifd = exif;
    }
    return 0;
}

/* Canon stores its EXIF as plain TIFF blocks near the start of the MP4.  Use
 * the value only if every block that has one agrees. */
static uint32_t mp4_exif_exposure_us(const uint8_t *b, uint32_t len)
{
    static const uint8_t magic[8] = { 'I', 'I', 0x2A, 0, 8, 0, 0, 0 };
    uint32_t found = 0;
    for (uint32_t i = 0; i + 16u <= len; i++)
    {
        if (b[i] != 'I' || memcmp(b + i, magic, sizeof(magic)) != 0) continue;
        uint32_t us = tiff_exposure_us(b + i, len - i);
        if (!us) continue;
        if (found && found != us) return 0;
        found = us;
    }
    return found;
}

static int mp4_read(FILE *f, uint8_t *buf, uint64_t off, uint32_t len)
{
    if (FIO_SeekSkipFile(f, (int64_t)off, SEEK_SET) != (int64_t)off) return 0;
    return FIO_ReadFile(f, buf, len) == (int)len;
}

/* Find the first `type` box in [pos,end); returns its payload range. */
static int mp4_find(FILE *f, uint8_t *buf, uint64_t pos, uint64_t end, const char *type,
                    uint64_t *data, uint64_t *data_end)
{
    for (int i = 0; i < 64 && pos + 8u <= end; i++)
    {
        uint32_t hdr = 8;
        if (!mp4_read(f, buf, pos, 8)) return 0;
        uint64_t size = be32(buf);
        int match = memcmp(buf + 4, type, 4) == 0;
        if (size == 1u)
        {
            hdr = 16;
            if (pos + 16u > end || !mp4_read(f, buf, pos + 8u, 8)) return 0;
            size = ((uint64_t)be32(buf) << 32) | be32(buf + 4);
        }
        else if (size == 0u) size = end - pos;
        if (size < hdr || size > end - pos) return 0;
        if (match)
        {
            *data = pos + hdr;
            *data_end = pos + size;
            return 1;
        }
        pos += size;
    }
    return 0;
}

static int mp4_parse_video(FILE *f, uint8_t *buf, uint64_t fsize, struct mp4_info *mi)
{
    uint64_t moov, moov_e, trak, trak_e, mdia, mdia_e, d, e, stbl, stbl_e;
    if (!mp4_find(f, buf, 0, fsize, "moov", &moov, &moov_e)) return 0;
    for (int i = 0; ; i++)
    {
        if (i >= 8 || !mp4_find(f, buf, moov, moov_e, "trak", &trak, &trak_e)) return 0;
        moov = trak_e;
        if (mp4_find(f, buf, trak, trak_e, "mdia", &mdia, &mdia_e) &&
            mp4_find(f, buf, mdia, mdia_e, "hdlr", &d, &e) && e - d >= 12u &&
            mp4_read(f, buf, d, 12) && memcmp(buf + 8, "vide", 4) == 0)
            break;
    }
    if (!mp4_find(f, buf, mdia, mdia_e, "mdhd", &d, &e) || e - d < 24u ||
        !mp4_read(f, buf, d, 24)) return 0;
    mi->timescale = be32(buf + (buf[0] == 1 ? 20 : 12));

    if (!mp4_find(f, buf, mdia, mdia_e, "minf", &d, &e) ||
        !mp4_find(f, buf, d, e, "stbl", &stbl, &stbl_e)) return 0;

    if (!mp4_find(f, buf, stbl, stbl_e, "stsd", &d, &e) || e - d < 44u ||
        !mp4_read(f, buf, d, 44)) return 0;
    mi->codec  = be32(buf + 12);
    mi->width  = ((uint32_t)buf[40] << 8) | buf[41];
    mi->height = ((uint32_t)buf[42] << 8) | buf[43];

    if (!mp4_find(f, buf, stbl, stbl_e, "stsz", &d, &e) || e - d < 12u ||
        !mp4_read(f, buf, d, 12)) return 0;
    mi->frames = be32(buf + 8);

    if (!mp4_find(f, buf, stbl, stbl_e, "stts", &d, &e) || e - d < 8u ||
        !mp4_read(f, buf, d, 8)) return 0;
    uint32_t n = be32(buf + 4), sum = 0;
    if (!n || n > MP4_BUF_SIZE / 8u || (e - d - 8u) < (uint64_t)n * 8u ||
        !mp4_read(f, buf, d + 8u, n * 8u)) return 0;
    mi->cfr25 = mi->timescale != 0;
    for (uint32_t i = 0; i < n; i++)
    {
        sum += be32(buf + i * 8u);
        if ((uint64_t)be32(buf + i * 8u + 4u) * GATE_FPS != mi->timescale) mi->cfr25 = 0;
    }
    return sum == mi->frames;
}

/* Read-only look at the finished clip: frame count, rate, size, EXIF exposure. */
static void mp4_probe(const char *base, struct mp4_info *mi)
{
    memset(mi, 0, sizeof(*mi));
    if (!base[0]) return;
    uint8_t *buf = fio_malloc(MP4_BUF_SIZE);    /* FIO_ReadFile asserts on >8K cached reads */
    if (!buf) return;
    char path[64];
    snprintf(path, sizeof(path), "DCIM/100CANON/%s.MP4", base);
    for (int attempt = 0; attempt < 5 && !mi->moov_ok; attempt++)
    {
        if (attempt) msleep(300);               /* Canon may still be finalizing */
        memset(mi, 0, sizeof(*mi));
        FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
        if (!f) continue;
        int64_t fsize = FIO_SeekSkipFile(f, 0, SEEK_END);
        if (fsize > 0)
        {
            mi->moov_ok = mp4_parse_video(f, buf, (uint64_t)fsize, mi);
            uint32_t head = fsize < (int64_t)MP4_BUF_SIZE ? (uint32_t)fsize : MP4_BUF_SIZE;
            if (mp4_read(f, buf, 0, head))
                mi->exif_exposure_us = mp4_exif_exposure_us(buf, head);
        }
        FIO_CloseFile(f);
    }
    free(buf);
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
    vsnprintf(out->reason, sizeof(out->reason), fmt, ap);
    va_end(ap);
    return 0;
}

static int gate_rec(struct sync_anchor_info *out)
{
    if (sync_auto) return raw_because(out, "auto_rec session");
    if (!sync_spy_ok) return raw_because(out, "no SENS spy");
    if (eis_hook_rc != 1 || mp4tc_hook_rc != 1)
        return raw_because(out, "hooks missing eis=%d mp4tc=%d", eis_hook_rc, mp4tc_hook_rc);
    if (rec_bad) return raw_because(out, "REC state unreadable x%d", rec_bad);
    if (rec_first != 0) return raw_because(out, "REC not idle at log start");
    if (rec_starts != 1) return raw_because(out, "REC starts=%d, need 1", rec_starts);
    if (rec_stops != 1 || rec_last != 0) return raw_because(out, "REC still running at log stop");
    if (!is_n) return raw_because(out, "Digital IS state unreadable");
    if (is_on) return raw_because(out, "Digital IS was ON (%d/%d samples)", is_on, is_n);
    if (mode_bad || !mode_n) return raw_because(out, "shooting mode unreadable x%d", mode_bad);
    if (mode_n != (int)sync_mp4tc_n && mode_n < 2) return raw_because(out, "shooting mode samples=%d", mode_n);
    if (mode_min != mode_max || (mode_min != 3 && mode_min != 1))
        return raw_because(out, "shooting mode=%d..%d, need M(3) or Tv(1)", mode_min, mode_max);
    return 1;
}

static int gate_mode(struct sync_anchor_info *out, const struct mp4_info *mi)
{
    if (!mi->moov_ok) return raw_because(out, "MP4 not readable");
    if (mi->codec != 0x61766331u)
        return raw_because(out, "codec %08X, need avc1 (H.264)", (unsigned)mi->codec);
    if (mi->width != GATE_WIDTH || mi->height != GATE_HEIGHT)
        return raw_because(out, "size %dx%d, only 3840x2160", (int)mi->width, (int)mi->height);
    if (!mi->cfr25) return raw_because(out, "MP4 is not constant 25.000 fps");
    if (!tc_obj_n) return raw_because(out, "timecode object not found");
    if (tc_obj_changed) return raw_because(out, "timecode mode changed in clip");
    if (tc_obj_flag && (tc_obj_rate == 0xBB5u || tc_obj_rate == 0x176Au))
        return raw_because(out, "drop-frame timecode rate=%d", (int)tc_obj_rate);
    if (tc_obj_rate != GATE_TC_RATE_25P)
        return raw_because(out, "timecode rate=%d, need 2500", (int)tc_obj_rate);
    return 1;
}

static int gate_timecode(struct sync_anchor_info *out, const struct mp4_info *mi)
{
    uint32_t n = sync_mp4tc_n;
    if (!n) return raw_because(out, "no MP4TC rows");
    if (sync_mp4tc_lost) return raw_because(out, "MP4TC overflow");
    if (n != mi->frames)
        return raw_because(out, "MP4TC=%d but MP4 has %d frames", (int)n, (int)mi->frames);
    uint32_t tc0 = bswap32(sync_mp4tc[0].tc_raw);
    if (tc0 >= 24u * 3600u * GATE_FPS) return raw_because(out, "bad tmcd0 %d", (int)tc0);
    for (uint32_t i = 1; i < n; i++)
        if (bswap32(sync_mp4tc[i].tc_raw) != tc0 + i || sync_mp4tc[i].handle != sync_mp4tc[0].handle)
            return raw_because(out, "MP4TC not consecutive at %d", (int)i);

    /* Whole-second rows of this clip only.  Rows before the clip and the stop
     * row (normally FF != 0) are not used; all used rows must agree. */
    int used = 0;
    int32_t off = 0;
    for (uint32_t i = 0; i < sync_mvrtc_n; i++)
    {
        const struct sync_mvrtc *m = &sync_mvrtc[i];
        if (m->t_us < sync_mp4tc[0].t_us || m->t_us > sync_mp4tc[n - 1].t_us) continue;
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
    /* 4K25 only (gate_mode).  -1 is provisional: one clip, see docs/GYRO.md. */
    out->vt0 = (int32_t)tc0 - off + gp_anchor_shift;
    return 1;
}

/* Every clip frame needs its CALLER row and one real VD -> readout-done pair. */
static int gate_frames(struct sync_anchor_info *out, const struct mp4_info *mi)
{
    uint32_t n = sync_mp4tc_n, c0 = 0;
    int hits = 0;
    for (uint32_t i = 0; i < sync_caller_n; i++)
        if ((int32_t)sync_caller[i].frame == out->vt0 && hits++ == 0) c0 = i;
    if (hits != 1) return raw_because(out, "frame0 CALLER rows=%d, need 1", hits);
    if (n < 2u || c0 + n > sync_caller_n) return raw_because(out, "CALLER does not cover the clip");
    const struct sync_caller *c = &sync_caller[c0];
    out->caller0_us = c[0].t_us;
    for (uint32_t i = 1; i < n; i++)
    {
        uint32_t dt = c[i].t_us - c[i - 1].t_us;
        if (c[i].frame != c[0].frame + i || dt < 39000u || dt > 41000u)
            return raw_because(out, "CALLER break at frame %d dt=%d", (int)i, (int)dt);
    }
    uint32_t period = (c[n - 1].t_us - c[0].t_us) / (n - 1u);
    if (period < GATE_PERIOD_US - 100u || period > GATE_PERIOD_US + 100u)
        return raw_because(out, "period %d us, need 40000", (int)period);
    out->frame_period_us = period;

    uint32_t k = 0, vd = 0, sum = 0;
    int have_vd = 0;
    for (uint32_t i = 0; i < sync_sens_n && k < n; i++)
    {
        const struct sync_sens *s = &sync_sens[i];
        if (s->t_us < c[0].t_us) continue;
        if (s->input == 9)
        {
            uint32_t lag = s->t_us - c[k].t_us;
            uint32_t exif = mi->exif_exposure_us;
            if (!exif) return raw_because(out, "no EXIF exposure for lag check");
            uint32_t expect = 3492u + exif / 2u;     /* T1 3.49 ms + exposure/2 */
            if (have_vd || s->t_us < c[k].t_us || lag + 500u < expect || lag > expect + 500u)
                return raw_because(out, "no clean VD for frame %d lag=%d expect=%d", (int)k, (int)lag, (int)expect);
            vd = s->t_us;
            have_vd = 1;
        }
        else if (s->input == 10 && have_vd)
        {
            uint32_t ro = s->t_us - vd;             /* measured 13.85..14.12 ms */
            if (ro < 13000u || ro > 15000u)
                return raw_because(out, "readout %d us at frame %d", (int)ro, (int)k);
            if (k == 0) out->vd0_us = vd;
            sum += ro;
            have_vd = 0;
            k++;
        }
    }
    if (k != n) return raw_because(out, "SENS covers %d of %d frames", (int)k, (int)n);
    out->readout_us = sum / n;
    if (out->readout_us < 13500u || out->readout_us > 14500u)
        return raw_because(out, "readout %d us, need ~14000", (int)out->readout_us);
    return 1;
}

static int gate_exposure(struct sync_anchor_info *out, const struct mp4_info *mi)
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

/* RAM ring must hold a sample at/before t=0 and reach the clip end, no holes. */
static int gate_imu(struct sync_anchor_info *out)
{
    uint32_t valid = sync_imu_wrapped ? SYNC_IMU_MAX : sync_imu_n;
    uint32_t idx = sync_imu_wrapped ? sync_imu_head : 0;
    uint32_t prev = 0;
    if (valid < 2u) return raw_because(out, "no IMU samples");
    if (sync_imu[idx].t_us > out->anchor_us - 1000u)
        return raw_because(out, "IMU ring no longer holds full t=0 window");
    for (uint32_t k = 0; k < valid; k++)
    {
        uint32_t t = sync_imu[idx].t_us;
        if (k && t > out->anchor_us && t - prev > IMU_MAX_GAP_US)
            return raw_because(out, "IMU gap %d us at %d", (int)(t - prev), (int)prev);
        if (t >= out->clip_end_us) return 1;
        prev = t;
        if (++idx >= SYNC_IMU_MAX) idx = 0;
    }
    return raw_because(out, "IMU ends before the clip");
}

/* EIS phase timing is informational metadata; EISX stays in SYNC only. */
static void gate_eis(struct sync_anchor_info *out)
{
    out->eis_valid = eis_phase_offsets(out->eis_phases_us, out->caller0_us,
                                       out->caller0_us + sync_mp4tc_n * out->frame_period_us - 1u,
                                       sync_mp4tc_n);
}

static void sync_compute_anchor(struct sync_anchor_info *out, const struct mp4_info *mi)
{
    memset(out, 0, sizeof(*out));
    if (!gcs_clip_base[0]) { raw_because(out, "no new MP4"); return; }
    if (!gate_rec(out) || !gate_mode(out, mi) || !gate_timecode(out, mi) ||
        !gate_frames(out, mi) || !gate_exposure(out, mi)) return;
    gate_eis(out);
    /* Gyroflow treats a frame timestamp as mid-readout, and GCSV has no exposure
     * field, so the centre-row mid-exposure instant is baked into t=0. */
    out->anchor_us = out->vd0_us + out->readout_us / 2u - out->exposure_us / 2u;
    out->clip_end_us = out->anchor_us + sync_mp4tc_n * out->frame_period_us + out->readout_us;
    if (!gate_imu(out)) return;
    out->ok = 1;
}

static void gcs_finish_stream(void)
{
    if (!gcs_f) return;
    gcs_drain();
    if (gcs_used) FIO_WriteFile(gcs_f, gcs_buf, gcs_used);
    gcs_used = 0;
    FIO_CloseFile(gcs_f);
    gcs_f = 0;
    gcs_ok = 1;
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
        gp_logf("GCSV: no new MP4; left ML/LOGS/GYRO_SYNC.GCSV\n");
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

static int div_round(int64_t s, int64_t d)
{
    return (int)((s >= 0 ? s + d / 2 : s - d / 2) / d);
}

/* Returns rows written, 0 on any failure.  The file is built under ML/LOGS and
 * only renamed next to the MP4 when complete, so a failed write can never leave
 * a truncated MVI_xxxx.GCSV for Gyroflow to auto-load. */
static uint32_t gcs_write_synced(const char *base, const struct sync_anchor_info *ai, char *buf)
{
    static const char tmp[] = "ML/LOGS/GYRO_SYN.TMP";
    if (!base[0] || !ai->ok || !sync_imu) return 0;

    char dst[64];
    snprintf(dst, sizeof(dst), "DCIM/100CANON/%s.GCSV", base);
    FILE *f = FIO_CreateFile(tmp);
    if (!f) return 0;

    size_t used = 0;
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
             "orientation,XYZ\n"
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
             "readout_source,legacy_timer_gap\n"  /* 14 ms timer gap; disputed vs ROM ~17.25 / image ~15.5 */
             "eis_phases_us,%s\n"
             "t,gx,gy,gz,ax,ay,az,frame\n",
             base, (int)ro_ms, (int)ro_frac,
             (int)tch, (int)tcm, (int)tcs, (int)tcf,
             (int)ai->anchor_us, (int)gp_anchor_shift, (int)ai->vt0,
             (int)ai->tmcd0, (int)ai->exposure_us, (int)ai->readout_us,
             (int)ai->frame_period_us,
             (int)(ai->caller0_us - ai->anchor_us),
             ai->eis_valid ? eis_buf : "NA");
    int hlen = (int)strlen(line);
    int ok = FIO_WriteFile(f, line, hlen) == hlen;

    /* 1 kHz GCSV: evenly spaced rows, each the time-weighted average of the
     * 8 kHz ring over (t-1000, t], stamped at interval end.  t=0 is the frame-0
     * anchor; frame = (t - anchor) / 40000.  Gyroflow ignores the extra frame
     * column (8 columns; <10). */
    uint32_t written = 0;
    uint32_t valid = sync_imu_wrapped ? SYNC_IMU_MAX : sync_imu_n;
    uint32_t start_idx = sync_imu_wrapped ? sync_imu_head : 0;
    if (!sync_imu || valid < 2u) { ok = 0; goto done; }
    /* Cursor between windows: prev is the last sample <= window start; scan is
     * the next sample.  Advance scan only when a segment ends before win_end. */
    uint32_t scan = start_idx;
    struct sync_imu prev = sync_imu[scan];
    for (uint32_t out_t = ai->anchor_us; ok; out_t += 1000u)
    {
        if (out_t > ai->clip_end_us) break;
        int64_t win_start = (int64_t)out_t - 1000;
        int64_t win_end = out_t;
        int64_t s_gx = 0, s_gy = 0, s_gz = 0, s_ax = 0, s_ay = 0, s_az = 0;
        int64_t total = 0;
        /* Advance prev/scan to the last sample at or before win_start. */
        for (uint32_t k = 0; k < valid; k++)
        {
            struct sync_imu cur = sync_imu[scan];
            if ((int64_t)cur.t_us > win_start) break;
            prev = cur;
            scan = (scan + 1u >= SYNC_IMU_MAX) ? 0u : scan + 1u;
        }
        struct sync_imu cur_prev = prev;
        uint32_t s = scan;
        for (uint32_t k = 0; k < valid; k++)
        {
            struct sync_imu cur = sync_imu[s];
            if ((int64_t)cur.t_us > win_end) break;
            int64_t seg0 = cur_prev.t_us, seg1 = cur.t_us;
            int64_t a = seg0 > win_start ? seg0 : win_start;
            int64_t b = seg1 < win_end ? seg1 : win_end;
            if (b > a)
            {
                int64_t dt = b - a;
                s_gx += (int64_t)cur_prev.gp * dt;
                s_gy += (int64_t)cur_prev.gy * dt;
                s_gz += (int64_t)cur_prev.gr * dt;
                s_ax += (int64_t)cur_prev.ax * dt;
                s_ay += (int64_t)cur_prev.ay * dt;
                s_az += (int64_t)cur_prev.az * dt;
                total += dt;
            }
            cur_prev = cur;
            s = (s + 1u >= SYNC_IMU_MAX) ? 0u : s + 1u;
            if ((int64_t)cur.t_us >= win_end) break;
        }
        if (cur_prev.t_us < win_end)
        {
            int64_t a = cur_prev.t_us > win_start ? cur_prev.t_us : win_start;
            int64_t dt = win_end - a;
            if (dt > 0)
            {
                s_gx += (int64_t)cur_prev.gp * dt;
                s_gy += (int64_t)cur_prev.gy * dt;
                s_gz += (int64_t)cur_prev.gr * dt;
                s_ax += (int64_t)cur_prev.ax * dt;
                s_ay += (int64_t)cur_prev.ay * dt;
                s_az += (int64_t)cur_prev.az * dt;
                total += dt;
            }
        }
        prev = cur_prev;
        scan = s;
        if (total <= 0) { ok = 0; break; }
        int n = snprintf(line, sizeof(line), "%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (int)(out_t - ai->anchor_us),
                         div_round(s_gx, total) - gyro_bias_x,
                         div_round(s_gy, total) - gyro_bias_y,
                         div_round(s_gz, total) - gyro_bias_z,
                         div_round(s_ax, total),
                         div_round(s_ay, total),
                         div_round(s_az, total),
                         (int)((out_t - ai->anchor_us) / ai->frame_period_us));
        if (n <= 0 || n >= (int)sizeof(line)) { ok = 0; break; }
        if (used + (size_t)n > 65536u)
        {
            ok = FIO_WriteFile(f, buf, used) == (int)used;
            used = 0;
        }
        memcpy(buf + used, line, (size_t)n);
        used += (size_t)n;
        written++;
    }
done:
    if (ok && used) ok = FIO_WriteFile(f, buf, used) == (int)used;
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
        r.t_us = (uint32_t)(t_start - sync_t0);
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
        gcs_drain();
        msleep(5);
    }
    sync_done = 1;
}

static int sync_alloc(void)
{
    if (!sync_imu) sync_imu = malloc(SYNC_IMU_MAX * sizeof(struct sync_imu));
    if (!sync_rec) sync_rec = malloc(SYNC_REC_MAX * sizeof(struct sync_rec));
    if (!sync_vsync) sync_vsync = malloc(SYNC_VSYNC_MAX * sizeof(uint32_t));
    if (gp_sync_sensor && !sync_sens) sync_sens = malloc(SYNC_SENS_MAX * sizeof(struct sync_sens));
    if (gp_sync_eis && !sync_eis) sync_eis = malloc(SYNC_EIS_MAX * sizeof(struct sync_eis));
    if (gp_sync_eis && !sync_caller) sync_caller = malloc(SYNC_CALLER_MAX * sizeof(struct sync_caller));
    if (!sync_mp4tc) sync_mp4tc = malloc(SYNC_MP4TC_MAX * sizeof(struct sync_mp4tc));
    if (!sync_mvrtc) sync_mvrtc = malloc(SYNC_MVRTC_MAX * sizeof(struct sync_mvrtc));
    return sync_imu && sync_rec && sync_vsync && sync_mp4tc && sync_mvrtc &&
           (!gp_sync_sensor || sync_sens) && (!gp_sync_eis || (sync_eis && sync_caller));
}

static void gyro_sync_start(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!lv) { if (!sync_auto) NotifyBox(2500, "Go to LiveView first"); return; }
    if (sync_active) { if (!sync_auto) NotifyBox(2500, "Sync already active"); return; }
    if (!sync_alloc()) { if (!sync_auto) NotifyBox(3000, "gyroprb: sync alloc failed"); return; }

    sync_imu_n = sync_vsync_n = sync_rec_n = sync_imu_wrapped = sync_overruns = 0;
    sync_imu_head = 0;
    sync_imu_lost = 0;
    sync_sens_n = 0;
    sync_eis_n = 0;
    sync_eis_lost = 0;
    sync_caller_n = 0;
    sync_mp4tc_n = 0;
    sync_mp4tc_lost = 0;
    sync_mvrtc_n = 0;
    sync_have_prev = 0;
    gate_state_reset();
    sync_stop = 0;
    sync_done = 0;
    sync_t0 = get_us_clock();
    /* Start the single IMU-owned clock before enabling any ISR.  EIS/SENS use
     * sync_now_us() on this clock; IMU itself extends it at 8 kHz. */
    sync_imu_last_timer = GET_DIGIC_TIMER();
    sync_imu_us_acc = 0;
    sync_imu_t0 = (uint32_t)(get_us_clock() - sync_t0);
    sync_active = 1;
    gcs_open();
    if (!sync_auto)
        gp_logf("SYNC start: EIS hook rc=%d, MP4TC hook rc=%d, sensor=%d, eis=%d, sync_us=%d\n",
                (int)eis_hook_rc, (int)mp4tc_hook_rc, (int)gp_sync_sensor, (int)gp_sync_eis, (int)gp_sync_us);
    int spi = sensor_install();     /* true hardware (5,9)/(5,10) events if possible */
    sync_spy_ok = spi;
    if (!spi && !sync_auto)
        ml_lv_tick_start();         /* fallback: R8 software CBR_VSYNC tick; skip in auto (no-sync) mode */
    int tid = SetHPTimerAfterNow(sync_period_us(), sync_imu_cbr, sync_imu_overrun, 0);
    if (tid & 1)
    {
        sync_active = 0;
        sensor_restore();
        if (!sync_auto) NotifyBox(3000, "gyroprb: HPTimer failed");
        gcs_abort();
        return;
    }
    sync_task_id = (void *)(uintptr_t)task_create("gyrosync", 0x1e, 0x2000,
                                                   (void *)sync_rec_task, (void *)0);
    if (!sync_task_id)
    {
        sync_active = 0;
        sensor_restore();
        if (!sync_auto) NotifyBox(3000, "gyroprb: task_create failed");
        gcs_abort();
        return;
    }
    if (!sync_auto) NotifyBox(5000, "Sync ON: close menu, press REC, record,\nthen Gyro -> Gyro log: stop");
}

static void sync_write_line(FILE *f, char *buf, size_t *used, size_t cap, const char *line)
{
    size_t n = strlen(line);
    if (*used + n > cap)
    {
        FIO_WriteFile(f, buf, *used);
        *used = 0;
    }
    if (n <= cap)
    {
        memcpy(buf + *used, line, n);
        *used += n;
    }
}

static void gyro_sync_stop(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!sync_active) { if (!sync_auto) NotifyBox(2500, "Sync not active"); return; }
    sync_active = 0;                 /* HPTimer callback stops rearming */
    sensor_restore();                /* put Canon's transition pointer back */
    sync_stop = 1;                   /* REC task exits */
    for (int i = 0; i < 300 && !sync_done; i++) msleep(10);
    msleep(20);
    gcs_finish_stream();

    char line[256];
    char *buf = malloc(65536);
    if (!buf) { if (!sync_auto) NotifyBox(3000, "gyroprb: dump alloc failed"); sync_auto = 0; return; }

    struct sync_anchor_info ai;
    struct mp4_info mi;
    mp4_probe(gcs_clip_base, &mi);
    sync_compute_anchor(&ai, &mi);
    uint32_t synced_n = 0;
    if (gcs_clip_base[0])
    {
        if (ai.ok)
        {
            synced_n = gcs_write_synced(gcs_clip_base, &ai, buf);
            if (!synced_n) raw_because(&ai, "synced file write failed");
        }
        if (!synced_n)
        {
            char dst[64];
            snprintf(dst, sizeof(dst), "DCIM/100CANON/%s_RAW.GCSV", gcs_clip_base);
            if (FIO_RenameFile("ML/LOGS/GYRO_SYNC.GCSV", dst) != 0)
                gp_logf("GCSV raw rename failed: %s -> %s\n", "GYRO_SYNC.GCSV", dst);
            else
                gp_logf("GCSV saved (raw stream, not synced): %s\n", dst);
        }
    }

    if (!synced_n) gp_logf("GCSV RAW, reason: %s\n", ai.reason);

    /* Legacy CSV only if GCSV streaming failed. */
    FILE *f = gcs_ok ? NULL : FIO_CreateFile("ML/LOGS/GYRO_SYNC.CSV");
    if (f)
    {
        size_t used = 0;
        sync_write_line(f, buf, &used, 65536, "us,gx,gy,gz,ax,ay,az\n");
        for (uint32_t i = 0; i < sync_imu_n; i++)
        {
            struct sync_imu *p = &sync_imu[i];
            snprintf(line, sizeof(line), "%d,%d,%d,%d,%d,%d,%d\n",
                     (unsigned)p->t_us, p->gp, p->gy, p->gr, p->ax, p->ay, p->az);
            sync_write_line(f, buf, &used, 65536, line);
        }
        if (used) FIO_WriteFile(f, buf, used);
        FIO_CloseFile(f);
    }

    /* Per-clip SYNC log (never overwrites previous clips when paired with an MP4). */
    char sync_path[64];
    if (gcs_clip_base[0])
        snprintf(sync_path, sizeof(sync_path), "ML/LOGS/%s.SYNC", gcs_clip_base);
    else
        strcpy(sync_path, "ML/LOGS/SYNC.LOG");
    FILE *s = FIO_CreateFile(sync_path);
    if (s)
    {
        size_t used = 0;
        sync_write_line(s, buf, &used, 65536,
                        "# gyroprb sync log v1\n"
                        "# SENS/EIS t_us = sync_now_us (IMU clock); VSYNC/REC t_us = get_us_clock()-sync_t0\n"
                        "# VSYNC,<t_us>  (software CBR tick fallback; may be absent when sensor spy works)\n"
                        "# SENS,<t_us>,<old>,<input>,<new>,gx,gy,gz  (old=5 events: 9=LV vdrive/start, 13, 14, 10=readout done; gyro snapshot at event)\n"
                        "# EIS,<t_us>,<timer>,<phase>,<slice>,<last_expiry>,gx,gy,gz  (EISSyncTimer0/1 hooks)\n"
                        "# EISX,<t_us>,<timer>,<phase>,<slice>,<last_expiry>,gx,gy,gz,hx,hy,hz,ox,oy,oz,ax,ay,az,axr,ayr,azr\n"
                        "# CALLER,<t_us>,<lr>,<frame>  (hook at 0xE0A3A1A4)\n"
                        "# MP4TC,<t_us>,<tmcd_be>,<tmcd_raw_hex>,<vtimer_frame>,<handle_hex>  (hook at 0xE06CA5A8)\n"
                        "# MVRTC,<t_us>,<count_hex>,<arg_hex>,<vtimer_frame>  (hook at 0xE040A418)\n"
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
                 (int)mi.timescale, mi.cfr25, (int)mi.exif_exposure_us, (int)sync_mp4tc_n);
        sync_write_line(s, buf, &used, 65536, line);
        for (uint32_t i = 0; i < sync_vsync_n; i++)
        {
            snprintf(line, sizeof(line), "VSYNC,%d\n", (unsigned)sync_vsync[i]);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_eis_n; i++)
        {
            struct sync_eis *r = &sync_eis[i];
            snprintf(line, sizeof(line), "EIS,%d,%d,%d,%d,%d,%d,%d,%d\n",
                     (unsigned)r->t_us, (unsigned)r->id, (unsigned)r->phase,
                     (unsigned)r->slice, (unsigned)r->last_expiry,
                     r->gx, r->gy, r->gz);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_eis_n; i++)
        {
            struct sync_eis *r = &sync_eis[i];
            snprintf(line, sizeof(line), "EISX,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
                     (unsigned)r->t_us, (unsigned)r->id, (unsigned)r->phase,
                     (unsigned)r->slice, (unsigned)r->last_expiry,
                     r->gx, r->gy, r->gz, (int)r->hx, (int)r->hy, (int)r->hz,
                     r->ox, r->oy, r->oz, r->ax, r->ay, r->az,
                     r->axr, r->ayr, r->azr);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_caller_n; i++)
        {
            struct sync_caller *r = &sync_caller[i];
            snprintf(line, sizeof(line), "CALLER,%d,%08X,%d\n",
                     (unsigned)r->t_us, (unsigned)r->lr, (int)r->frame);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_mp4tc_n; i++)
        {
            struct sync_mp4tc *r = &sync_mp4tc[i];
            uint32_t w = r->tc_raw;
            uint32_t be = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
                          ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
            snprintf(line, sizeof(line), "MP4TC,%d,%d,%08X,%d,%08X\n",
                     (unsigned)r->t_us, (unsigned)be, (unsigned)w,
                     (int)r->vtimer, (unsigned)r->handle);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_mvrtc_n; i++)
        {
            struct sync_mvrtc *r = &sync_mvrtc[i];
            snprintf(line, sizeof(line), "MVRTC,%d,%08X,%08X,%d\n",
                     (unsigned)r->t_us, (unsigned)r->count, (unsigned)r->arg,
                     (int)r->vtimer);
            sync_write_line(s, buf, &used, 65536, line);
        }
        for (uint32_t i = 0; i < sync_sens_n; i++)
        {
            struct sync_sens *r = &sync_sens[i];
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
        if (used) FIO_WriteFile(s, buf, used);
        FIO_CloseFile(s);
    }
    free(buf);

    gp_logf("SYNC saved: %s\n", sync_path);
    gp_logf("SYNC dump: imu=%d wrapped=%d lost=%d overruns=%d vsync=%d sens=%d eis=%d eis_lost=%d caller=%d mp4tc=%d mp4tc_lost=%d mvrtc=%d rec=%d sync_us=%d sensor=%d eis_hook=%d mp4tc_hook=%d\n",
            (unsigned)sync_imu_n, (unsigned)sync_imu_wrapped, (unsigned)sync_imu_lost, (unsigned)sync_overruns,
            (unsigned)sync_vsync_n, (unsigned)sync_sens_n, (unsigned)sync_eis_n, (unsigned)sync_eis_lost,
            (unsigned)sync_caller_n, (unsigned)sync_mp4tc_n, (unsigned)sync_mp4tc_lost, (unsigned)sync_mvrtc_n,
            (unsigned)sync_rec_n, (int)gp_sync_us, (int)gp_sync_sensor, (int)eis_hook_rc, (int)mp4tc_hook_rc);
    if (!sync_auto)
    {
        if (synced_n)
            NotifyBox(4500, "Gyro GCSV written (sync unproven): %s.GCSV\n%d samples, readout %d.%02dms",
                      gcs_clip_base, (int)synced_n,
                      (int)(ai.readout_us / 1000u), (int)((ai.readout_us % 1000u) / 10u));
        else
            NotifyBox(6000, "Gyro RAW, not synced:\n%s", ai.reason);
    }

    sync_task_id = 0;
    sync_auto = 0;
}

/* Auto REC logger: no manual Sync start/stop needed.  The CBR below creates
 * this task once; it polls the same REC properties as sync_rec_task and calls
 * gyro_sync_start()/gyro_sync_stop() so a GYRO_SYNC.CSV is produced for every
 * MP4 clip.  It does not install EIS timers or the SensorDriverState spy. */
static void *auto_task_id;

static void auto_rec_task(void *arg)
{
    (void)arg;
    int idle = 0;
    uint32_t last_try = 0;
    /* Pre-allocate while still in LiveView / before REC, not on the REC path. */
    while (!sync_alloc()) msleep(1000);
    while (1)
    {
        if (!gp_auto_rec)
        {
            if (sync_active && sync_auto) gyro_sync_stop(NULL, 0);
            idle = 0;
            msleep(100);
            continue;
        }
        int v33 = 0, v05 = 0, v02 = 0, st = 0;
        int ok33 = prop_read_int(PROP_MVR_REC_START, &v33);
        int ok05 = prop_read_int(PROP_REC_TIME, &v05);
        int ok02 = prop_read_int(PROP_MVR_REC, &v02);
        prop_read_int(PROP_SHOOTING_TYPE, &st);

        int state = -1;
        if (ok33) state = (v33 >= 2) ? 2 : (v33 == 1 ? 1 : 0);
        else if (ok05) state = (v05 > 0) ? 2 : 0;
        else if (ok02) state = (v02 != 0) ? 2 : 0;

        if (state == 2 && !sync_active)
        {
            uint32_t now = (uint32_t)get_us_clock();
            if ((uint32_t)(now - last_try) >= 1000000u)
            {
                last_try = now;
                sync_auto = 1;
                gyro_sync_start(NULL, 0);
                if (!sync_active) sync_auto = 0;
            }
            idle = 0;
        }
        else if (sync_active && sync_auto && state == 0)   /* never end a manual log */
        {
            if (++idle >= 30)          /* ~1.5 s after REC stops: let Canon finalize MP4 */
            {
                sync_auto = 1;
                gyro_sync_stop(NULL, 0);
                sync_auto = 0;
                idle = 0;
            }
        }
        else
        {
            idle = 0;
        }
        msleep(50);
    }
}

static unsigned int auto_rec_cbr(unsigned int ctx)
{
    (void)ctx;
    if (gp_auto_rec && !auto_task_id)
        auto_task_id = (void *)(uintptr_t)task_create("gyroauto", 0x1e, 0x4000,
                                                       (void *)auto_rec_task, (void *)0);
    return 0;
}

/* Calibration helpers (v1).  Gyro bias is captured for 10 s still and applied
 * immediately to the GCSV stream; accel pose capture appends one 2 s mean to
 * GYRO_ACCEL_CAL.CSV for the host 6-face fit. */
static void gyro_cal_bias(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (sync_active) { NotifyBox(2500, "Stop Gyro log first"); return; }
    NotifyBox(3000, "Keep camera still 10 s...");
    int32_t sx = 0, sy = 0, sz = 0;
    const int n = 2000;
    for (int i = 0; i < n; i++)
    {
        struct imu_sample s;
        read_imu(&s);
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
    NotifyBox(4000, "Gyro bias: %d,%d,%d counts\nsaved GYRO_CAL.CFG",
              gyro_bias_x, gyro_bias_y, gyro_bias_z);
}

static void gyro_cal_accel_pose(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (sync_active) { NotifyBox(2500, "Stop Gyro log first"); return; }
    const int n = 400;          /* 2 s at 5 ms */
    int32_t sx = 0, sy = 0, sz = 0;
    for (int i = 0; i < n; i++)
    {
        struct imu_sample s;
        read_imu(&s);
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
    NotifyBox(3500, "Accel pose %d saved: %d,%d,%d", pose, sx/n, sy/n, sz/n);
}

/* ------------------------------------------------------------------- menu */

static struct menu_entry gyro_menu[] = {
    {
        .name = "Gyro log: start (GCSV)",
        .select = gyro_sync_start,
        .help = "Start synced IMU log (Gyroflow GCSV). Press REC, stop REC, then Gyro log: stop.",
    },
    {
        .name = "Gyro log: stop (save GCSV)",
        .select = gyro_sync_stop,
        .help = "4K25 fixed shutter, one REC per log: MVI_xxxx.GCSV. Anything else: MVI_xxxx_RAW.GCSV + reason.",
    },
    {
        .name = "Calibrate: gyro bias (still 10s)",
        .select = gyro_cal_bias,
        .help = "Keep the camera still for 10 s; saves and applies gyro bias in counts.",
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
    menu_add("Gyro", gyro_menu, COUNT(gyro_menu) - 1);
    eis_hook_install();     /* LV is off at module load; patch EISSyncTimer0/1 + VtimerSig1 invoker once */
    mp4tc_hook_install();   /* patch MP4W_AppendTimeCode + MVR_TimeCodeCountCBR once */
    /* No FIO in MODULE_INIT: the R8 sensor-driver boot race (SensorDriverState.c:2858)
     * is triggered even by a file-size probe.  Log files are written only from
     * explicit menu actions. */
    return 0;
}

static unsigned int gyro_deinit(void)
{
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
    MODULE_CONFIG(gp_anchor_shift)
    MODULE_CONFIG(gp_exposure_us)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_VSYNC, gyro_sync_vsync_cbr, 0)
    MODULE_CBR(CBR_SECONDS_CLOCK, auto_rec_cbr, 0)
MODULE_CBRS_END()
