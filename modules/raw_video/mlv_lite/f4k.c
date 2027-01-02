/** 4K RAW frames of the full sensor width, see f4k.h. ROM addresses: EOS R8 1.5.0. */

#include "f4k.h"
#include "../../r8_common/r8_mem.h"
#include "../../r8_common/r8_strbuf.h"
#include "f4k_sync.h"
#include "core_lock.h"

#include <dryos.h>
#include <string.h>
#include <stdio.h>
#include <mem.h>
#include <patch.h>
#include <propvalues.h>

/* -DCONFIG_DIGIC_X is passed to the core build only, never to modules; ibus.h needs it */
#ifndef CONFIG_DIGIC_X
#define CONFIG_DIGIC_X
#endif
/* Modules don't get the platform's consts.h either. Without this, memiarb_allowed() only says "unknown". */
#ifndef MEMIARB_PID_TABLE
#define MEMIARB_PID_TABLE   0x6288
#endif
#include "ibus.h"
#include "../../r8_common/r8_gyro_raw.h"

/* In the R8 core. The headers declare them only for the R8, which modules can't know. */
extern WEAK_FUNC(ret_0) int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

/* ---- what Canon has set up ----------------------------------------------- */

#define RAWPRO_CONFIG   0x181550u       /* copied here from the record of the mode by 0xE0C076B0 */
#define FIRST_OUTPUT    0x18u           /* 1 before the shrink, 2 after it, 3 off */
#define SECOND_OUTPUT   0x1Cu           /* 1 and 3 before the shrink, 2 after it, 4 off */
#define DMA_CH3         0xD241C200u     /* DMA channel of the second output */
#define DMA_CH3_PID     0x22            /* bus master id, ROM channel table 0xE1C038D8 */
#define DMA_LINE        0x48u           /* bytes per line */
#define DMA_LINES       0x4Cu           /* lines - 1 */

/* Canon's RAW stream of the whole sensor (Mem1WritePath), only for the preview here. 0xE0366F4E looks at SAVE
 * for each frame and keeps the DMA off while it is 0; memory and settings stay. */
#define STREAM_STARTED  0x16078u
#define STREAM_SAVE     0x160A0u

static uint32_t config(uint32_t offset) { return RD32(RAWPRO_CONFIG + offset); }

int f4k_ready(void)
{
    if (!lv || !is_movie_mode()) return 0;
    return f4k_patched() && config(FIRST_OUTPUT) == 1 && config(SECOND_OUTPUT) == 2 &&
           RD32(DMA_CH3 + DMA_LINE) == F4K_WIDTH * 3 / 2 && RD32(DMA_CH3 + DMA_LINES) == F4K_HEIGHT - 1;
}

int f4k_right_mode(void)
{
    return video_mode_uhd && !video_mode_crop && video_mode_fps <= 60 && !video_mode_standby_low_res && lv_dispsize == 1;
}

/* ---- patches ------------------------------------------------------------- */

static void job_address_hook(void *job, uint32_t *out);

/* Single atomic 8-byte patch for 0xE0CA4044..0xE0CA404B (ldr.w pc,[pc,#0] + &job_address_hook)
 * so CPU1 can never execute half-patched bytes or a raw pointer as Thumb instructions. */
static uint32_t hook_old8[2] = { 0x460CB530u, 0xF6CFB085u };
static uint32_t hook_new8[2] = { 0xF000F8DFu, 0 };

/* In pages of 64 KB, one page per apply_patches() call. The word that makes Canon use the new
 * setting comes last. */
static struct patch patches[] = {
    { .addr = (uint8_t *) 0xE0CA4044, .size = 8, .is_instruction = 1 },
    /* BoomerSelector.c:358 asserts when channel 3 changes its source: beq -> b */
    { .addr = (uint8_t *) 0xE0840548, .old_value = 0xD00742A0, .new_value = 0xE00742A0, .size = 4, .is_instruction = 1 },
    /* record of stock 4K, the same one for 24 to 60p: second output off -> after the shrink, and its DMA setting */
    { .addr = (uint8_t *) 0xE2243C90, .old_value = 4, .new_value = 2, .size = 4 },
    { .addr = (uint8_t *) 0xE2243CB8, .old_value = 0, .new_value = 2, .size = 4 },
    /* use that word of the record without the RAW movie flag: beq -> b */
    { .addr = (uint8_t *) 0xE0BE2ED8, .old_value = 0x2104D032, .new_value = 0x2104E032, .size = 4, .is_instruction = 1 },
};

static int patched;
static char patch_note[48] = "restart the camera with 4K full width";
static const char *start_note;              /* why the last f4k_start() failed */

static void remove_patches(int count)
{
    while (count-- > 0) unpatch_memory((uint32_t) patches[count].addr);
}

static int page_of(int i) { return (uint32_t) patches[i].addr >> 16; }

void f4k_patch(void)
{
    if (patched) return;

    hook_new8[1] = (uint32_t)(uintptr_t)&job_address_hook;
    patches[0].old_values = (uint8_t *)hook_old8;
    patches[0].new_values = (uint8_t *)hook_new8;
    for (int i = 0; i < COUNT(patches); i++)
    {
        patches[i].keep_rom_memtype = 1;
        patches[i].description = "mlv_lite: 4K RAW of the full sensor width";
        if (i == 0)
        {
            if (RD32(0xE0CA4044u) != hook_old8[0] || RD32(0xE0CA4048u) != hook_old8[1])
            {
                snprintf(patch_note, sizeof(patch_note), "E0CA4044 patched by another module");
                return;
            }
        }
        else if (RD32(patches[i].addr) != patches[i].old_value)
        {
            snprintf(patch_note, sizeof(patch_note), "%08X patched by another module", (uint32_t) patches[i].addr);
            return;
        }
    }

    int err = mmu_reserve_pages_for_patches(patches, COUNT(patches));
    int done = 0;
    while (!err && done < COUNT(patches))
    {
        int end = done + 1;
        while (end < COUNT(patches) && page_of(end) == page_of(done)) end++;
        err = apply_patches(&patches[done], end - done);
        if (!err) done = end;
        msleep(40);     /* interrupts are off during each call: let LiveView breathe */
    }
    if (err)
    {
        remove_patches(done);
        snprintf(patch_note, sizeof(patch_note), "patch error %d at %d", err, done);
        return;
    }
    patched = 1;
}

void f4k_unpatch(void)
{
    if (patched) remove_patches(COUNT(patches));
    patched = 0;
}

int f4k_patched(void) { return patched; }

const char *f4k_why(void)
{
    return !patched            ? patch_note :
           !f4k_right_mode()   ? "needs Canon 4K up to 60p, no crop, Standby low res OFF" :
           !f4k_ready()        ? "Canon menu: movie size FHD, then back to 4K" :
           start_note          ? start_note : "ok";
}

/* ---- frames --------------------------------------------------------------- */

static struct f4k_sync frame;
static struct core_lock frame_lock;          /* the hook may run on the other core */
static uint8_t *buffer_cpu[F4K_MAX_BUFFERS];
static uint64_t buffer_ibus[F4K_MAX_BUFFERS];
static uint32_t buffer_us[F4K_MAX_BUFFERS];         /* when its frame was prepared */
static volatile int active;                 /* the hook looks after the buffers */
static volatile int giving;                 /* ... and gives them to Canon */
static void (*volatile frame_ready_cbr)(int buffer);
static volatile int not_ready, canon_address;       /* frames without our address: other mode, Canon has one */
static volatile uint32_t hook_core;

/* The original function. Its first 10 bytes are replaced, so they are repeated here. */
static void __attribute__((naked, noinline)) canon_job_address(void *job, uint32_t *out)
{
    asm volatile (
        "push   {r4, r5, lr}\n"
        "mov    r4, r1\n"
        "sub    sp, sp, #0x14\n"
        "ldr    r12, 1f\n"
        "blx    r12\n"
        "ldr    pc, 2f\n"
        "1: .word 0xE0773CBF\n"
        "2: .word 0xE0CA404F\n"
    );
}

/* Called by Canon once for each LiveView frame, while it prepares the job of that frame.
 * out: three 64-bit addresses, the first one is for the second output. 0 = no output. */
static void job_address_hook(void *job, uint32_t *out)
{
    canon_job_address(job, out);
    if (!active) return;
    asm volatile ("mrc p15, 0, %0, c0, c0, 5" : "=r" (hook_core));

    int give = giving;
    if (out[0] | out[1]) { give = 0; canon_address++; }
    else if (!f4k_ready()) { give = 0; not_ready++; }

    void (*frame_ready)(int) = frame_ready_cbr;
    uint32_t old_int = core_lock(&frame_lock);
    int buffer = f4k_sync_next(&frame, give);
    int done = frame_ready ? f4k_sync_take(&frame) : -1;
    core_unlock(&frame_lock, old_int);
    gyro_raw_event(frame.frames);
    if (buffer >= 0)
    {
        buffer_us[buffer] = GET_DIGIC_TIMER();
        out[0] = (uint32_t) buffer_ibus[buffer];
        out[1] = (uint32_t)(buffer_ibus[buffer] >> 32);
    }

    if (done >= 0) frame_ready(done);
}

static int stream_paused, was_paused;       /* now, during the last clip */

/* At 50p the stream takes 1.6 GB/s. Together with the encoder that leaves too little for the sensor ("BUFFER FULL"). */
static void pause_stream(int pause)
{
    volatile uint32_t *save = (volatile uint32_t *) STREAM_SAVE;
    if (pause == stream_paused) return;
    if (pause && (RD32(STREAM_STARTED) != 1 || *save != 1)) return;
    if (pause || (lv && RD32(STREAM_STARTED) == 1)) *save = !pause;
    stream_paused = pause;
    r8_dmb();
    msleep(150);        /* frames that are on their way */
}

uint8_t *f4k_buffer(int buffer) { return buffer_cpu[buffer]; }
uint32_t f4k_number(int buffer) { return frame.number[buffer]; }
uint32_t f4k_time_us(int buffer) { return buffer_us[buffer]; }
uint32_t f4k_frames(void) { return frame.frames; }

int f4k_release(int buffer)
{
    uint32_t old_int = core_lock(&frame_lock);
    frame.state[buffer] = F4K_FREE;
    int next = frame_ready_cbr ? f4k_sync_take(&frame) : -1;
    core_unlock(&frame_lock, old_int);
    return next;
}

static int fail(const char *why)
{
    f4k_stop();
    start_note = why;
    return -1;
}

int f4k_usable(const void *memory)
{
    /* one piece of memory for the DMA too, in a DRAM channel that it may use */
    uint8_t *cpu = (uint8_t *) UNCACHEABLE(memory);
    uint64_t ibus = cpu_to_ibus(cpu);
    return !((uint32_t) memory & 63) && ibus && cpu_to_ibus(cpu + F4K_FRAME - 1) == ibus + F4K_FRAME - 1 &&
           IBUS_DRAM_CH(ibus) != 3 &&                                 /* the encoder can't read that one */
           memiarb_allowed(DMA_CH3_PID, IBUS_DRAM_CH(ibus)) != 0;     /* as exmem_ibus_alloc() */
}

int f4k_start(void * const *memory, int n)
{
    f4k_stop();
    memset(&frame, 0, sizeof(frame));
    not_ready = canon_address = 0;
    start_note = 0;

    if (!f4k_ready()) return -1;
    if (n < F4K_MIN_BUFFERS || n > F4K_MAX_BUFFERS) return fail("no memory");

    for (int i = 0; i < n; i++)
    {
        if (!f4k_usable(memory[i])) return fail("memory not usable for DMA channel 3");
        uint8_t *cpu = (uint8_t *) UNCACHEABLE(memory[i]);
        buffer_cpu[i] = cpu;
        buffer_ibus[i] = cpu_to_ibus(cpu);
        frame.mark[i] = (volatile uint32_t *)(cpu + F4K_FRAME - 4);
    }
    frame.n = n;
    pause_stream(1);
    giving = 1;
    r8_dmb();
    active = 1;
    for (int ms = 0; ms < 1500; ms += 20)
    {
        msleep(20);
        if (frame.complete < F4K_MIN_BUFFERS) continue;
        int buffer = f4k_sync_take(&frame);     /* the hook does this only after f4k_run() */
        if (buffer >= 0) return buffer;
    }
    return fail(!frame.frames ? "hook is not called" : not_ready ? "Canon changed the mode" : "Canon wrote no frames");
}

void f4k_run(void (*frame_ready)(int buffer))
{
    /* Pause hand-out across state reset so CPU1 job_address_hook cannot race us. */
    giving = 0;
    r8_dmb();
    msleep(10);
    for (int i = 0; i < frame.n; i++)
        if (frame.state[i] == F4K_DONE || frame.state[i] == F4K_WORK) frame.state[i] = F4K_FREE;
    frame.complete = frame.missed = frame.no_buffer = 0;
    frame_ready_cbr = frame_ready;
    r8_dmb();
    giving = 1;
}

void f4k_stop(void)
{
    frame_ready_cbr = 0;
    giving = 0;
    r8_dmb();
    if (!active) { pause_stream(0); return; }

    /* jobs that were already prepared still write (up to 3 frames ~125 ms) */
    for (int ms = 0; ms < 600 && f4k_sync_pending(&frame); ms += 20) msleep(20);
    msleep(150);
    active = 0;
    r8_dmb();
    was_paused = stream_paused;
    pause_stream(0);
}

int f4k_report(char *buf, int size)
{
    if (!buf || size <= 1) return 0;
    if (!f4k_right_mode())
        return r8_safe_snprintf(buf, size, "4K full width: %s\n", f4k_why());
    int on_ch1 = 0;
    for (int i = 0; i < frame.n; i++) on_ch1 += IBUS_DRAM_CH(buffer_ibus[i]) == 1;
    return r8_safe_snprintf(buf, size,
        "4K full width: %s; %d buffers (%d on DRAM Ch1), sensor stream %s, LiveView frames %d, complete %d, not written %d, no free buffer %d, "
        "complete after %d frames; other mode %d, Canon's address %d, core %d\n"
        "RawPro outputs %d %d, channel 3: %d bytes x %d\n",
        f4k_why(), frame.n, on_ch1, was_paused ? "paused" : "running", frame.frames, frame.complete, frame.missed, frame.no_buffer,
        frame.slowest, not_ready, canon_address, hook_core & 3,
        config(FIRST_OUTPUT), config(SECOND_OUTPUT), RD32(DMA_CH3 + DMA_LINE), RD32(DMA_CH3 + DMA_LINES) + 1);
}
