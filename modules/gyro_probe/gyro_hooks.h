#ifndef GYRO_PROBE_HOOKS_H
#define GYRO_PROBE_HOOKS_H

#include <stdint.h>
#include "gyro_sync_math.h"
#include "gyro_raw_match.h"

#define GP_DMB() __asm__ __volatile__ ("mcr p15, 0, %0, c7, c10, 5" :: "r" (0) : "memory")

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

/* All rings live in one block from shoot_malloc (see sync_alloc), about 3.9 MB. They don't use
 * Canon's AllocateMemory heap, which Open Gate needs, so making them smaller doesn't help it. */
#define SYNC_IMU_MAX     180000u   /* change samples, 16 B each: ~90 s at 500 us */
#define SYNC_VSYNC_MAX   6000u     /* 2 min at 50 fps */
#define SYNC_REC_MAX     4096u
#define SYNC_SENS_MAX    16384u    /* power of 2; 4 rows per frame at 25p: ~160 s */
#define SYNC_CALLER_MAX  8192u     /* power of 2 */
#define SYNC_MP4TC_MAX   8192u     /* ~5.4 min at 25p */
#define SYNC_MVRTC_MAX   1024u
#define SYNC_EIS_MAX     8192u     /* power of 2; ~82 s at 25p */

#define R8_SENSOR_DRIVER_STATE_GLOBAL 0x16030u
#define EIS0_HOOK_ADDR       0xE0A0E2F6u
#define EIS1_HOOK_ADDR       0xE0A0E4B8u
#define EIS_HOOK_W0_OLD      0x43FEE92Du
#define EIS_HOOK_W1_OLD      0x46074688u
#define EIS0_HOOK_W0_NEW     0xF002F8DFu
#define EIS1_HOOK_W0_NEW     0xF000F8DFu
#define EIS_STATE_ADDR       0x0000502Cu
#define EIS_CALLER_HOOK_ADDR 0xE0A3A1A4u
#define EIS_CALLER_HOOK_W0_OLD 0x4C90B510u
#define EIS_CALLER_HOOK_W1_OLD 0x2A0069E2u
#define EIS_CALLER_HOOK_W0_NEW 0xF000F8DFu
#define MP4TC_HOOK_ADDR      0xE06CA5A8u
#define MP4TC_HOOK_W0_OLD    0x43FEE92Du
#define MP4TC_HOOK_W1_OLD    0x0800F04Fu
#define MP4TC_HOOK_W0_NEW    0xF000F8DFu
#define MVRTC_HOOK_ADDR      0xE040A418u
#define MVRTC_HOOK_W0_OLD    0x4615B570u
#define MVRTC_HOOK_W1_OLD    0x460C680Bu
#define MVRTC_HOOK_W0_NEW    0xF000F8DFu
#define EIS_PHASE0_OFF       0x74u
#define EIS_PHASE1_OFF       0x70u
#define EIS_SLICE0_ADDR      0xD9005068u
#define EIS_SLICE1_ADDR      0xD900506Au

struct imu_sample {
    int16_t ax, ay, az;
    int16_t axr, ayr, azr;
    int16_t gp, gy, gr;
};

struct sync_sens {
    uint32_t t_us;
    uint16_t old_state;
    uint16_t input;
    uint16_t new_state;
    int16_t  gx, gy, gz;
};

struct sync_caller {
    uint32_t t_us;
    uint32_t lr;
    uint32_t frame;
};

struct sync_mp4tc {
    uint32_t t_us;
    uint32_t tc_raw;
    uint32_t vtimer;
    uint32_t handle;
};

struct sync_mvrtc {
    uint32_t t_us;
    uint32_t count;
    uint32_t arg;
    uint32_t vtimer;
};

struct sync_eis {
    uint32_t t_us;
    uint32_t last_expiry;
    uint8_t  id;
    uint8_t  phase;
    uint16_t slice;
    int16_t  gx, gy, gz;
    int32_t  hx, hy, hz;
    int16_t  ox, oy, oz;
    int16_t  ax, ay, az;
    int16_t  axr, ayr, azr;
};

/* Shared hook & ring-buffer state (defined in gyro_hooks.c, prefixed gp_). */
extern struct sync_imu *gp_sync_imu;
extern volatile uint32_t gp_sync_imu_head, gp_sync_imu_n, gp_sync_imu_wrapped, gp_sync_imu_lost;
extern struct sync_sens *gp_sync_sens;
extern volatile uint32_t gp_sync_sens_head, gp_sync_sens_total;
extern struct sync_eis *gp_sync_eis_buf;
extern volatile uint32_t gp_sync_eis_head, gp_sync_eis_total, gp_sync_eis_lost;
extern struct sync_caller *gp_sync_caller;
extern volatile uint32_t gp_sync_caller_head, gp_sync_caller_total;
extern struct sync_mp4tc *gp_sync_mp4tc;
extern volatile uint32_t gp_sync_mp4tc_n, gp_sync_mp4tc_lost;
extern struct sync_mvrtc *gp_sync_mvrtc;
extern volatile uint32_t gp_sync_mvrtc_n;
extern volatile uint32_t *gp_sync_vsync;
extern volatile uint32_t gp_sync_vsync_n;

extern volatile int gp_sync_active;
extern volatile int gp_eis_hook_rc;
extern volatile int gp_mp4tc_hook_rc;
extern volatile uint64_t gp_sync_t0;
extern volatile uint32_t gp_sync_imu_t0;
extern volatile uint32_t gp_sync_overruns;
extern volatile uint32_t gp_sync_imu_last_timer;
extern volatile uint32_t gp_sync_imu_us_acc;
extern volatile uint32_t gp_sync_clock_seq;
extern int gp_sync_have_prev;

/* RAW clips (gyro_raw.c): other rings, and they stop when they are full instead of starting again,
 * because the file needs the start of the clip. */
#define RAW_IMU_PERIOD_US 1000
extern volatile int gp_raw_on;
extern volatile uint32_t gp_raw_imu_cap;
extern struct gyro_raw_vd *gp_raw_vd;
extern volatile uint32_t gp_raw_vd_n;
extern uint32_t gp_raw_vd_cap;

/* Direct config globals defined by CONFIG_INT in gyro_probe.c. */
extern int gp_sync_us;
extern int gp_sync_eis;
extern int gp_sync_sensor;

void gp_read_imu(struct imu_sample *s);
uint32_t gp_sync_now_us(uint32_t tv);
int gp_eis_hook_install(void);
int gp_mp4tc_hook_install(void);
int gp_sensor_install(void);
void gp_sensor_restore(void);
void gp_hooks_uninstall(void);
int gp_sync_period_us(void);
void FAST gp_sync_imu_cbr(int last_expiry, void *unused);
void FAST gp_sync_imu_overrun(int last_expiry, void *unused);
unsigned int gp_sync_vsync_cbr(unsigned int ctx);

#endif
