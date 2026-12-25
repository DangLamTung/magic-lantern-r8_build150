/** eislog — EIS timer logger for Canon EOS R8 1.5.0 (DIGIC X)
 *
 * Hooks the real Canon EIS HPTimer callbacks:
 *   EISSyncTimer0CBR 0xE0A0E2F6  (timer 0)
 *   EISSyncTimer1CBR 0xE0A0E4B8  (timer 1)
 * Both prologues: push.w {r1-r8,sb,lr}; mov r8,r1; mov r7,r0 (8 bytes).
 *
 * Per callback it records: raw timer (extended, us since start), timer id,
 * EIS phase (state 0x502C+0x74 = 0x50A0), slice (shmem 0xD9005068), and a
 * gyro snapshot (0xD9005000 +0x44/48/4C).  No FIO/cli/sti/vsync in the hook.
 *
 * The hook only observes; it does NOT enable Digital IS.  If Canon does not
 * run EIS timers (Digital IS off / gate [0x51D8] != 0) the ring stays empty.
 *
 * Menu: Debug -> "EIS log: start" / "EIS log: stop & dump".
 * Output: ML/LOGS/EISLOG.CSV  us,timer,phase,slice,last_expiry,gx,gy,gz
 *         ML/LOGS/EISLOG.LOG  summary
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
#include <patch.h>
#include <propvalues.h>

#include "../../r8_common/r8_mem.h"
#include "../../r8_common/r8_strbuf.h"

#define EIS0_HOOK_ADDR 0xE0A0E2F6u
#define EIS1_HOOK_ADDR 0xE0A0E4B8u
#define EIS_HOOK_W0_OLD 0x43FEE92Du   /* push.w {r1-r8,sb,lr} */
#define EIS_HOOK_W1_OLD 0x46074688u   /* mov r8,r1 ; mov r7,r0 */
/* Thumb-2 LDR.W (literal) computes Align(PC, 4) + imm.
 * EIS0 (0xE0A0E2F6, 2 mod 4): PC=0xE0A0E2FA, Align(PC,4)=0xE0A0E2F8 -> need #2 (0xF002F8DF).
 * EIS1 (0xE0A0E4B8, 0 mod 4): PC=0xE0A0E4BC, Align(PC,4)=0xE0A0E4BC -> need #0 (0xF000F8DF).
 */
#define EIS0_HOOK_W0_NEW 0xF002F8DFu   /* ldr.w pc,[pc,#2] (halfword-aligned) */
#define EIS1_HOOK_W0_NEW 0xF000F8DFu   /* ldr.w pc,[pc,#0] (word-aligned) */
#define EIS_STATE_ADDR  0x0000502Cu
#define EIS_PHASE_OFF   0x74u
#define EIS_SLICE_ADDR  0xD9005068u
#define EIS_GYRO_BASE   0xD9005000u
#define EISLOG_MAX      32768u
#define EISSTATE_MAX    256u
#define GATE_ADDR       0x51D8u   /* [0x5194+0x44] = EIS timer gate */
#define EISCTRL_ADDR    0x527Cu   /* [0x5214+0x68] = PROP_ELECTRIC_IS EISCtrl */
#define PHASE_ADDR      0x50A0u   /* [0x502C+0x74] = EIS phase */

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

static CONFIG_INT("eislog.enabled", el_enabled, 1);
static CONFIG_INT("eislog.force", el_force, 0);   /* experimental: gate=0 + call EIS start (test only) */

struct eislog_row {
    uint32_t t_us;
    uint32_t last_expiry;
    uint8_t  id;
    uint8_t  phase;
    uint16_t slice;
    int16_t  gx, gy, gz;
};

static struct eislog_row *rows;
static volatile uint32_t row_n;
static volatile int log_active;
static volatile uint32_t last_timer, us_acc;
static volatile int hook_rc = -99;
static volatile uint32_t dropped;
struct eis_state_row { uint32_t ms; uint32_t gate; uint32_t eisctrl; uint32_t phase; };
static struct eis_state_row *state_rows;
static volatile uint32_t state_n;
static uint32_t last_gate = 0xffffffffu, last_eisctrl = 0xffffffffu, last_phase = 0xffffffffu;

static int logf_append(const char *path, const char *text)
{
    FILE *f = FIO_CreateFileOrAppend(path);
    if (!f) return -1;
    FIO_WriteFile(f, text, strlen(text));
    FIO_CloseFile(f);
    return 0;
}

static void el_logf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    buf[n] = '\0';
    logf_append("ML/LOGS/EISLOG.LOG", buf);
}

static inline int16_t rd16(uint32_t a) { return *(volatile int16_t *)(uintptr_t)a; }

static void __attribute__((used, noinline, target("arm")))
eis_capture_c(int id, uint32_t last_expiry, uint32_t arg, uint32_t lr)
{
    (void)arg;
    uint32_t tv = GET_DIGIC_TIMER();
    uint32_t delta = (tv - last_timer) & (DIGIC_TIMER_MAX - 1);
    last_timer = tv;
    us_acc += delta;
    if (!log_active || !rows || row_n >= EISLOG_MAX)
    {
        if (log_active && row_n >= EISLOG_MAX) dropped++;
        return;
    }
    struct eislog_row *r = &rows[row_n++];
    r->t_us = us_acc;
    r->last_expiry = last_expiry;
    r->id = (uint8_t)id;
    r->phase = (uint8_t)*(volatile uint32_t *)(uintptr_t)(EIS_STATE_ADDR + EIS_PHASE_OFF);
    r->slice = (uint16_t)*(volatile uint16_t *)(uintptr_t)EIS_SLICE_ADDR;
    r->gx = rd16(EIS_GYRO_BASE + 0x44);   /* Pitch */
    r->gy = rd16(EIS_GYRO_BASE + 0x48);   /* Yaw */
    r->gz = rd16(EIS_GYRO_BASE + 0x4C);   /* Roll */
    (void)lr;
}

static void __attribute__((naked, target("arm"))) eis0_hook_arm(void)
{
    __asm__ volatile(
        "push {r1-r8, r9, lr}\n"
        "push {r0-r3}\n"
        "ldr r1, [sp]\n"
        "ldr r2, [sp, #4]\n"
        "mov r3, lr\n"
        "mov r0, #0\n"
        "bl eis_capture_c\n"
        "pop {r0-r3}\n"
        "mov r8, r1\n"
        "mov r7, r0\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00A00000\n"
        "orr r12, r12, #0x0000E200\n"
        "orr r12, r12, #0x000000FE\n"
        "orr r12, r12, #1\n"
        "bx r12\n"
    );
}

static void __attribute__((naked, target("arm"))) eis1_hook_arm(void)
{
    __asm__ volatile(
        "push {r1-r8, r9, lr}\n"
        "push {r0-r3}\n"
        "ldr r1, [sp]\n"
        "ldr r2, [sp, #4]\n"
        "mov r3, lr\n"
        "mov r0, #1\n"
        "bl eis_capture_c\n"
        "pop {r0-r3}\n"
        "mov r8, r1\n"
        "mov r7, r0\n"
        "mov r12, #0xE0000000\n"
        "orr r12, r12, #0x00A00000\n"
        "orr r12, r12, #0x0000E400\n"
        "orr r12, r12, #0x000000C0\n"
        "orr r12, r12, #1\n"
        "bx r12\n"
    );
}

static int hook_install(void)
{
    if (!el_enabled) { hook_rc = -1; return -1; }
    if (hook_rc != -99) return hook_rc;
    uint32_t a0 = *(volatile uint32_t *)(uintptr_t)EIS0_HOOK_ADDR;
    uint32_t a1 = *(volatile uint32_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4);
    uint32_t b0 = *(volatile uint32_t *)(uintptr_t)EIS1_HOOK_ADDR;
    uint32_t b1 = *(volatile uint32_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4);
    if (a0 != EIS_HOOK_W0_OLD || a1 != EIS_HOOK_W1_OLD ||
        b0 != EIS_HOOK_W0_OLD || b1 != EIS_HOOK_W1_OLD)
    {
        hook_rc = -4;
        return -4;
    }
    struct patch ps[4];
    memset(ps, 0, sizeof(ps));
    ps[0].addr = (uint8_t *)(uintptr_t)EIS0_HOOK_ADDR;
    ps[0].old_value = EIS_HOOK_W0_OLD; ps[0].new_value = EIS0_HOOK_W0_NEW;
    ps[0].size = 4; ps[0].is_instruction = 1; ps[0].keep_rom_memtype = 1;
    ps[0].description = "eislog: EIS timer0 ldr.w pc";
    ps[1].addr = (uint8_t *)(uintptr_t)(EIS0_HOOK_ADDR + 4);
    ps[1].old_value = EIS_HOOK_W1_OLD; ps[1].new_value = (uint32_t)(uintptr_t)&eis0_hook_arm;
    ps[1].size = 4; ps[1].is_instruction = 0; ps[1].keep_rom_memtype = 1;
    ps[1].description = "eislog: EIS timer0 target";
    ps[2].addr = (uint8_t *)(uintptr_t)EIS1_HOOK_ADDR;
    ps[2].old_value = EIS_HOOK_W0_OLD; ps[2].new_value = EIS1_HOOK_W0_NEW;
    ps[2].size = 4; ps[2].is_instruction = 1; ps[2].keep_rom_memtype = 1;
    ps[2].description = "eislog: EIS timer1 ldr.w pc";
    ps[3].addr = (uint8_t *)(uintptr_t)(EIS1_HOOK_ADDR + 4);
    ps[3].old_value = EIS_HOOK_W1_OLD; ps[3].new_value = (uint32_t)(uintptr_t)&eis1_hook_arm;
    ps[3].size = 4; ps[3].is_instruction = 0; ps[3].keep_rom_memtype = 1;
    ps[3].description = "eislog: EIS timer1 target";

    int rsv = mmu_reserve_pages_for_patches(ps, 4);
    if (rsv != 0)
    {
        hook_rc = -20;
        return hook_rc;
    }
    int rc = apply_patches(ps, 4);
    if (rc != 0)
    {
        hook_rc = -10 - rc;
        return hook_rc;
    }
    if (*(volatile uint32_t *)(uintptr_t)EIS0_HOOK_ADDR != EIS0_HOOK_W0_NEW ||
        *(volatile uint32_t *)(uintptr_t)EIS1_HOOK_ADDR != EIS1_HOOK_W0_NEW)
    {
        unpatch_memory((uintptr_t)EIS0_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS0_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)EIS1_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS1_HOOK_ADDR + 4));
        hook_rc = -5;
        return -5;
    }
    hook_rc = 1;
    return 1;
}

static void log_start(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!rows) rows = malloc(EISLOG_MAX * sizeof(struct eislog_row));
    if (!rows) { NotifyBox(2500, "eislog: alloc failed"); return; }
    if (hook_rc != 1)
    {
        NotifyBox(3000, "eislog: EIS hook rc=%d (not installed)", (int)hook_rc);
        return;
    }
    if (!state_rows) state_rows = malloc(EISSTATE_MAX * sizeof(struct eis_state_row));
    row_n = 0; dropped = 0; state_n = 0;
    last_gate = last_eisctrl = last_phase = 0xffffffffu;
    last_timer = GET_DIGIC_TIMER();
    us_acc = 0;
    log_active = 1;
    NotifyBox(4000, "EIS log ON (hook rc=1)\nClose menu, record, then stop & dump");
}

static void log_write_line(FILE *f, char *buf, size_t *used, size_t cap, const char *line)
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

static void log_stop(void *priv, int delta)
{
    (void)priv; (void)delta;
    if (!log_active) { NotifyBox(2000, "EIS log not active"); return; }
    log_active = 0;
    msleep(20);

    char line[128];
    char *buf = malloc(4096);
    uint32_t n = row_n;
    if (buf)
    {
        FILE *f = FIO_CreateFile("ML/LOGS/EISLOG.CSV");
        if (f)
        {
            size_t used = 0;
            log_write_line(f, buf, &used, 4096, "us,timer,phase,slice,last_expiry,gx,gy,gz\n");
            for (uint32_t i = 0; i < n && rows; i++)
            {
                struct eislog_row *r = &rows[i];
                snprintf(line, sizeof(line), "%d,%d,%d,%d,%d,%d,%d,%d\n",
                         (unsigned)r->t_us, (unsigned)r->id, (unsigned)r->phase,
                         (unsigned)r->slice, (unsigned)r->last_expiry,
                         r->gx, r->gy, r->gz);
                log_write_line(f, buf, &used, 4096, line);
            }
            if (used) FIO_WriteFile(f, buf, used);
            FIO_CloseFile(f);
        }
        free(buf);
    }

    FILE *sf = FIO_CreateFile("ML/LOGS/EISSTATE.CSV");
    if (sf)
    {
        size_t used = 0;
        static char sbuf[4096];
        log_write_line(sf, sbuf, &used, sizeof(sbuf), "ms,gate_51d8,eisctrl_527c,phase_50a0\n");
        for (uint32_t i = 0; i < state_n && state_rows; i++)
        {
            struct eis_state_row *r = &state_rows[i];
            snprintf(line, sizeof(line), "%d,%d,%d,%d\n",
                     (unsigned)r->ms, (unsigned)r->gate, (unsigned)r->eisctrl, (unsigned)r->phase);
            log_write_line(sf, sbuf, &used, 4096, line);
        }
        if (used) FIO_WriteFile(sf, sbuf, used);
        FIO_CloseFile(sf);
    }
    el_logf("EISLOG dump: rows=%d dropped=%d state=%d hook_rc=%d timer=%d\n",
            (unsigned)n, (unsigned)dropped, (unsigned)state_n, (int)hook_rc, (unsigned)us_acc);
    NotifyBox(4000, "EISLOG dumped: %d rows, state=%d\nEISLOG.CSV / EISSTATE.CSV", (unsigned)n, (unsigned)state_n);
}

static volatile int force_done;
static unsigned int eis_cbr(unsigned int ctx)
{
    (void)ctx;
    if (log_active && state_rows)
    {
        uint32_t g = *(volatile uint32_t *)(uintptr_t)GATE_ADDR;
        uint32_t e = *(volatile uint32_t *)(uintptr_t)EISCTRL_ADDR;
        uint32_t ph = *(volatile uint32_t *)(uintptr_t)PHASE_ADDR;
        if (g != last_gate || e != last_eisctrl || ph != last_phase)
        {
            if (state_n < EISSTATE_MAX)
            {
                struct eis_state_row *r = &state_rows[state_n++];
                r->ms = (uint32_t)get_ms_clock();
                r->gate = g; r->eisctrl = e; r->phase = ph;
            }
            last_gate = g; last_eisctrl = e; last_phase = ph;
        }
    }
    if (!el_force || force_done) return 0;
    if (get_ms_clock() < 10000) return 0;
    force_done = 1;
    if (!rows) rows = malloc(EISLOG_MAX * sizeof(struct eislog_row));
    if (rows)
    {
        row_n = 0; dropped = 0;
        last_timer = GET_DIGIC_TIMER(); us_acc = 0;
        log_active = 1;
    }
    /* experimental only: pretend IS is active, then invoke the registered EIS
     * start callback ourselves (no SetImageStabilizeMovieMode/property change). */
    *(volatile uint32_t *)(uintptr_t)0x51D8u = 0;
    ((void (*)(uint32_t, uint32_t))(uintptr_t)0xE0A0E933u)(0, 0);
    return 0;
}

static struct menu_entry eislog_menu[] = {
    {
        .name = "EIS log: start",
        .select = log_start,
        .help = "Hook EISSyncTimer0/1 (real Canon EIS HPTimer callbacks); RAM ring; no Digital IS enable.",
    },
    {
        .name = "EIS log: stop & dump",
        .select = log_stop,
        .help = "Write ML/LOGS/EISLOG.CSV + EISLOG.LOG (us,timer,phase,slice,last_expiry,gx,gy,gz).",
    },
    MENU_EOL,
};

static unsigned int eislog_init(void)
{
    menu_add("Debug", eislog_menu, COUNT(eislog_menu) - 1);   /* not MENU_EOL */
    hook_install();      /* LV is off at module load; patch EISSyncTimer0/1 once */
    return 0;
}

static unsigned int eislog_deinit(void)
{
    log_active = 0;
    msleep(20);
    if (hook_rc == 1)
    {
        unpatch_memory((uintptr_t)EIS0_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS0_HOOK_ADDR + 4));
        unpatch_memory((uintptr_t)EIS1_HOOK_ADDR);
        unpatch_memory((uintptr_t)(EIS1_HOOK_ADDR + 4));
        hook_rc = -99;
    }
    if (rows) { free(rows); rows = NULL; }
    if (state_rows) { free(state_rows); state_rows = NULL; }
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(eislog_init)
    MODULE_DEINIT(eislog_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(el_enabled)
    MODULE_CONFIG(el_force)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, eis_cbr, 0)
MODULE_CBRS_END()
