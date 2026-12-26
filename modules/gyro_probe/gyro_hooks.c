/* Hardware IMU reader, HPTimer ISR ring, and ROM/state-object hooks for gyroprb. */
#include <dryos.h>
#include <patch.h>
#include <timer.h>
#include <string.h>
#include "../r8_common/r8_mem.h"
#include "gyro_hooks.h"

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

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


void gp_read_imu(struct imu_sample *s)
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


static struct r8_state_object *sensor_obj;
static r8_state_transition_fn sensor_orig;
static volatile int gp_sensor_installed;
struct sync_sens *gp_sync_sens;
volatile uint32_t gp_sync_sens_head, gp_sync_sens_total;
struct sync_eis *gp_sync_eis_buf;
volatile uint32_t gp_sync_eis_head, gp_sync_eis_total, gp_sync_eis_lost;
struct sync_caller *gp_sync_caller;
volatile uint32_t gp_sync_caller_head, gp_sync_caller_total;
struct sync_mp4tc *gp_sync_mp4tc;
volatile uint32_t gp_sync_mp4tc_n, gp_sync_mp4tc_lost;
struct sync_mvrtc *gp_sync_mvrtc;
volatile uint32_t gp_sync_mvrtc_n;
struct sync_imu *gp_sync_imu;
volatile uint32_t gp_sync_imu_head, gp_sync_imu_n, gp_sync_imu_wrapped, gp_sync_imu_lost;
volatile uint32_t *gp_sync_vsync;
volatile uint32_t gp_sync_vsync_n;
volatile int gp_eis_hook_rc = -99;
volatile int gp_mp4tc_hook_rc = -99;
volatile int gp_sync_active;
volatile uint64_t gp_sync_t0;
volatile uint32_t gp_sync_imu_t0;
volatile uint32_t gp_sync_overruns;
volatile uint32_t gp_sync_imu_last_timer;
volatile uint32_t gp_sync_imu_us_acc;
volatile uint32_t gp_sync_clock_seq;
static struct imu_sample gp_sync_prev;
int gp_sync_have_prev;

uint32_t gp_sync_now_us(uint32_t tv)
{
    uint32_t last = gp_sync_imu_last_timer;
    uint32_t acc = gp_sync_imu_us_acc;
    for (int tries = 0; tries < 4; tries++)
    {
        uint32_t s1 = gp_sync_clock_seq;
        if (s1 & 1u) continue;
        r8_dmb();
        uint32_t l_try = gp_sync_imu_last_timer;
        uint32_t a_try = gp_sync_imu_us_acc;
        r8_dmb();
        if (gp_sync_clock_seq == s1)
        {
            last = l_try;
            acc = a_try;
            break;
        }
    }
    /* Mask first so a legitimate 20-bit timer wrap stays a small positive
     * delta.  If the ISR advanced `last` past our pre-read `tv`, clamp to 0. */
    uint32_t delta = (tv - last) & (DIGIC_TIMER_MAX - 1);
    if (delta > DIGIC_TIMER_MAX / 2) delta = 0;
    return gp_sync_imu_t0 + acc + delta;
}

/* EIS timer capture: ARM C, minimal.  Called from the ARM trampolines with
 * original r0 (last_expiry) and r1 (arg) saved.  Runs in HPTimer ISR context:
 * raw timer extension + phase/slice/gyro reads + ring write only. */
static void __attribute__((used, noinline, target("arm")))
eis_timer_capture_c(int id, uint32_t last_expiry, uint32_t arg, uint32_t lr)
{
    (void)arg;
    uint32_t tv = GET_DIGIC_TIMER();
    if (!gp_sync_active || !gp_sync_eis_buf || !gp_sync_eis) return;
    uint32_t h = gp_sync_eis_head;
    struct sync_eis *r = &gp_sync_eis_buf[h];
    gp_sync_eis_head = (h + 1u) & (SYNC_EIS_MAX - 1u);
    gp_sync_eis_total++;
    struct imu_sample s;
    gp_read_imu(&s);
    r->t_us = gp_sync_now_us(tv);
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
static void __attribute__((used, noinline, target("arm"))) eis_sync_caller_c(uint32_t lr)
{
    if (!gp_sync_active || !gp_sync_caller) return;
    uint32_t h = gp_sync_caller_head;
    struct sync_caller *r = &gp_sync_caller[h];
    gp_sync_caller_head = (h + 1u) & (SYNC_CALLER_MAX - 1u);
    gp_sync_caller_total++;
    r->t_us = gp_sync_now_us(GET_DIGIC_TIMER());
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
        "push {r0-r3}\n"
        "ldr r0, [sp, #20]\n"         /* original caller LR (past r0-r3 + r4) */
        "bl eis_sync_caller_c\n"
        "pop {r0-r3}\n"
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
    if (!gp_sync_active || !gp_sync_mp4tc) return;
    if (gp_sync_mp4tc_n >= SYNC_MP4TC_MAX) { gp_sync_mp4tc_lost++; return; }
    struct sync_mp4tc *r = &gp_sync_mp4tc[gp_sync_mp4tc_n++];
    r->t_us = gp_sync_now_us(tv);
    r->tc_raw = rd_u32_safe(p_tc);
    r->vtimer = *(volatile uint32_t *)(uintptr_t)(0x92D0u + 0x14u);
    r->handle = h;
}

static void __attribute__((used, noinline)) mvrtc_hook_c(uint32_t p_cnt, uint32_t arg)
{
    uint32_t tv = GET_DIGIC_TIMER();
    if (!gp_sync_active || !gp_sync_mvrtc) return;
    if (gp_sync_mvrtc_n >= SYNC_MVRTC_MAX) return;
    struct sync_mvrtc *r = &gp_sync_mvrtc[gp_sync_mvrtc_n++];
    r->t_us = gp_sync_now_us(tv);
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

int gp_eis_hook_install(void)
{
    if (!gp_sync_eis) { gp_eis_hook_rc = -1; return -1; }
    if (gp_eis_hook_rc != -99) return gp_eis_hook_rc;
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
        gp_eis_hook_rc = -4;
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
        gp_eis_hook_rc = -20;   /* no pages/heap: leave the ROM untouched */
        return gp_eis_hook_rc;
    }
    int rc = apply_patches(&ps[0], 4);
    if (rc != 0)
    {
        gp_eis_hook_rc = -10 - rc;
        return gp_eis_hook_rc;
    }
    msleep(40);
    rc = apply_patches(&ps[4], 2);
    if (rc != 0)
    {
        unpatch_memory((uintptr_t)EIS0_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS0_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)EIS1_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS1_HOOK_ADDR + 4));
        gp_eis_hook_rc = -10 - rc;
        return gp_eis_hook_rc;
    }
    if (*(volatile uint32_t *)(uintptr_t)EIS0_HOOK_ADDR != EIS0_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_timer0_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)EIS1_HOOK_ADDR != EIS1_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_timer1_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)EIS_CALLER_HOOK_ADDR != EIS_CALLER_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(EIS_CALLER_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&eis_sync_caller_hook_arm)
    {
        gp_eis_hook_rc = -5;
        return -5;
    }
    gp_eis_hook_rc = 1;
    return 1;
}

int gp_mp4tc_hook_install(void)
{
    if (gp_mp4tc_hook_rc != -99) return gp_mp4tc_hook_rc;
    uint32_t m0 = *(volatile uint32_t *)(uintptr_t)MP4TC_HOOK_ADDR;
    uint32_t m1 = *(volatile uint32_t *)(uintptr_t)(MP4TC_HOOK_ADDR + 4);
    uint32_t v0 = *(volatile uint32_t *)(uintptr_t)MVRTC_HOOK_ADDR;
    uint32_t v1 = *(volatile uint32_t *)(uintptr_t)(MVRTC_HOOK_ADDR + 4);
    if (m0 != MP4TC_HOOK_W0_OLD || m1 != MP4TC_HOOK_W1_OLD ||
        v0 != MVRTC_HOOK_W0_OLD || v1 != MVRTC_HOOK_W1_OLD)
    {
        gp_mp4tc_hook_rc = -4;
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
        gp_mp4tc_hook_rc = -20;   /* no pages/heap: leave the ROM untouched */
        return gp_mp4tc_hook_rc;
    }
    int rc = apply_patches(&ps[0], 2);
    if (rc != 0)
    {
        gp_mp4tc_hook_rc = -10 - rc;
        return gp_mp4tc_hook_rc;
    }
    msleep(40);
    rc = apply_patches(&ps[2], 2);
    if (rc != 0)
    {
        unpatch_memory((uintptr_t)MP4TC_HOOK_ADDR);
        unpatch_memory((uintptr_t)(MP4TC_HOOK_ADDR + 4));
        gp_mp4tc_hook_rc = -10 - rc;
        return gp_mp4tc_hook_rc;
    }
    if (*(volatile uint32_t *)(uintptr_t)MP4TC_HOOK_ADDR != MP4TC_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(MP4TC_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&mp4tc_hook_arm ||
        *(volatile uint32_t *)(uintptr_t)MVRTC_HOOK_ADDR != MVRTC_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)(MVRTC_HOOK_ADDR + 4) != (uint32_t)(uintptr_t)&mvrtc_hook_arm)
    {
        gp_mp4tc_hook_rc = -5;
        return -5;
    }
    gp_mp4tc_hook_rc = 1;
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

    if (gp_sync_active && gp_sensor_installed && gp_sync_sens && self == (void *)sensor_obj && old == 5 &&
        (input == 9 || input == 10 || input == 13 || input == 14))
    {
        uint32_t h = gp_sync_sens_head;
        struct sync_sens *r = &gp_sync_sens[h];
        gp_sync_sens_head = (h + 1u) & (SYNC_SENS_MAX - 1u);
        gp_sync_sens_total++;
        struct imu_sample s;
        gp_read_imu(&s);
        r->t_us = gp_sync_now_us(tv);
        r->old_state = (uint16_t)old;
        r->input = (uint16_t)input;
        r->new_state = (uint16_t)*(volatile uint32_t *)((uint8_t *)sensor_obj + 0x1c);
        r->gx = s.gp; r->gy = s.gy; r->gz = s.gr;
    }
    return ret;
}

int gp_sensor_install(void)
{
    if (!gp_sync_sensor) return 0;
    if (gp_sensor_installed) return 1;
    uint32_t p = *(volatile uint32_t *)(uintptr_t)R8_SENSOR_DRIVER_STATE_GLOBAL;
    if (p < 0x01000000u || p >= 0x80000000u) return 0;
    struct r8_state_object *o = (struct r8_state_object *)(uintptr_t)p;
    const char *type = *(const char **)(uintptr_t)o;
    if (!type || strcmp(type, "StateObject") != 0) return 0;
    void *orig = *(void **)((uint8_t *)o + 0x0c);
    if (!orig || orig == (void *)sensor_spy) return 0;
    sensor_obj = o;
    sensor_orig = (r8_state_transition_fn)orig;
    r8_dmb();
    gp_sensor_installed = 1;
    r8_dmb();
    *(void **)((uint8_t *)o + 0x0c) = (void *)sensor_spy;
    return 1;
}

void gp_sensor_restore(void)
{
    if (!gp_sensor_installed || !sensor_obj || !sensor_orig) return;
    /* Never overwrite a transition pointer Canon replaced while we were
     * active; only restore if our spy is still installed. */
    if (*(void **)((uint8_t *)sensor_obj + 0x0c) == (void *)sensor_spy)
        *(void **)((uint8_t *)sensor_obj + 0x0c) = (void *)sensor_orig;
    gp_sensor_installed = 0;
}

/* CBR_VSYNC: timestamp each LiveView frame.  RAM only; no FIO/locks. */
unsigned int gp_sync_vsync_cbr(unsigned int ctx)
{
    (void)ctx;
    if (gp_sync_active && gp_sync_vsync && gp_sync_vsync_n < SYNC_VSYNC_MAX)
    {
        uint32_t t = (uint32_t)(get_us_clock() - gp_sync_t0);
        gp_sync_vsync[gp_sync_vsync_n++] = t;
    }
    return 0;
}

/* High-rate IMU sampler: HPTimer ISR at gyro_probe.sync_us (default 500 us = 2 kHz).
 * ISR context: only raw timer + shmem reads + ring write; never FIO/prop.
 * Store a sample only when any gyro/accel value changes (so the CSV is the
 * change stream, timestamped by the poll where the new value was first seen;
 * timestamp error is within one sample period). */
int gp_sync_period_us(void)
{
    int period = gp_sync_us;
    if (period < 50) period = 50;
    if (period > 1000) period = 1000;
    return period;
}

void FAST gp_sync_imu_cbr(int last_expiry, void *unused)
{
    (void)unused;
    if (!gp_sync_active) return;
    int period = gp_sync_period_us();
    SetHPTimerNextTick(last_expiry, period, gp_sync_imu_cbr, gp_sync_imu_overrun, 0);

    /* Do NOT call get_us_clock() here: it uses cli()/sti() (shoot.c:398-413)
     * and this is HPTimer interrupt context.  Extend the same 20-bit 1 us
     * DIGIC timer (0xC0242014) manually under a seqlock. */
    uint32_t tv = GET_DIGIC_TIMER();
    uint32_t delta = (tv - gp_sync_imu_last_timer) & (DIGIC_TIMER_MAX - 1);
    gp_sync_clock_seq++;
    GP_DMB();
    gp_sync_imu_last_timer = tv;
    gp_sync_imu_us_acc += delta;
    GP_DMB();
    gp_sync_clock_seq++;

    struct imu_sample cur;
    gp_read_imu(&cur);
    if (!gp_sync_have_prev ||
        cur.ax != gp_sync_prev.ax || cur.ay != gp_sync_prev.ay || cur.az != gp_sync_prev.az ||
        cur.gp != gp_sync_prev.gp || cur.gy != gp_sync_prev.gy || cur.gr != gp_sync_prev.gr)
    {
        uint32_t idx = gp_sync_imu_head;
        struct sync_imu *p = &gp_sync_imu[idx];
        p->t_us = gp_sync_imu_t0 + gp_sync_imu_us_acc;
        p->ax = cur.ax; p->ay = cur.ay; p->az = cur.az;
        p->gp = cur.gp; p->gy = cur.gy; p->gr = cur.gr;
        idx++;
        if (idx >= SYNC_IMU_MAX) idx = 0;
        gp_sync_imu_head = idx;
        if (gp_sync_imu_n < SYNC_IMU_MAX) gp_sync_imu_n++;
        else gp_sync_imu_wrapped++;
        gp_sync_prev = cur;
        gp_sync_have_prev = 1;
    }
}

void FAST gp_sync_imu_overrun(int last_expiry, void *unused)
{
    (void)unused;
    gp_sync_overruns++;
    if (gp_sync_active)
        SetHPTimerAfterNow(gp_sync_period_us(), gp_sync_imu_cbr, gp_sync_imu_overrun, 0);
}

void gp_hooks_uninstall(void)
{
    if (gp_eis_hook_rc == 1)
    {
        unpatch_memory((uintptr_t)EIS0_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS0_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)EIS1_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS1_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)EIS_CALLER_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS_CALLER_HOOK_ADDR + 4));
        gp_eis_hook_rc = -99;
    }
    if (gp_mp4tc_hook_rc == 1)
    {
        unpatch_memory((uintptr_t)MP4TC_HOOK_ADDR);
        unpatch_memory((uintptr_t)(MP4TC_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)MVRTC_HOOK_ADDR);
        unpatch_memory((uintptr_t)(MVRTC_HOOK_ADDR + 4));
        gp_mp4tc_hook_rc = -99;
    }
}
