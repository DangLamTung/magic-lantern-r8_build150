/** rawfull - RAW frames of the full sensor width in 4K (Canon EOS R8, FW 1.5.0)
 *
 * EXPERIMENT. Captures a few frames into memory and saves one. It does not record.
 *
 * In stock 4K the RawPro engine crops the 6192x3496 readout to 6024x3388 and shrinks it, still
 * as Bayer data, to 4016x2256. It has two outputs to memory:
 *   first   DMA channel 1: the 6024 picture before the shrink. Canon develops its 4K from it.
 *   second  DMA channel 3: off in stock 4K. It can carry the picture after the shrink.
 * This module switches the second output on and gives it our buffers.
 *
 * Canon runs the second output for a frame only when the job of that frame carries an address
 * for it. So with the patches in place and no capture running it stays off, frame by frame.
 *
 * Rules this module follows:
 *  - Everything is patched once at boot, before LiveView runs, and only if every word is stock.
 *  - A buffer is given only while the DMA channel is set to exactly the size that was allocated.
 *  - Before each step the log is on the card, because a camera that stops leaves only a photo.
 *  - Nothing is drawn or written while frames are captured.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <bmp.h>
#include <exmem.h>
#include <patch.h>
#include <timer.h>
#include <propvalues.h>
#include <fio-ml.h>
#include <string.h>

/* In the R8 core. The headers declare them only for the R8, which modules can't know. */
extern uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                      void *entry, void *arg, void **stack_mem);
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern int raw_lv_is_enabled(void);
extern void refresh_yuv_from_rgb(void);

#define RD32(a) (*(volatile uint32_t *)(uintptr_t)(a))

enum { MODE_OFF, MODE_READ, MODE_ONE, MODE_MANY };

static CONFIG_INT("rawfull.mode", mode, MODE_OFF);

/* ---- what Canon has set up ----------------------------------------------- */

#define RAWPRO_CONFIG   0x181550u       /* 14 words, copied here by 0xE0C076B0 */
#define FIRST_OUTPUT    0x18u           /* 1 before the shrink, 2 after it, 3 off */
#define SECOND_OUTPUT   0x1Cu           /* 1 and 3 before the shrink, 2 after it, 4 off */
#define RAWPRO_STATE    0x3C20Cu        /* +0x44, +0x48: first, second output runs in this frame */
#define RAWPRO_SIZE     0xD242E028u     /* (width / 4 - 1) << 2 | (height - 1) << 16 */
#define DMA_CH1         0xD241C000u
#define DMA_CH3         0xD241C200u
#define DMA_CH3_PID     0x22            /* bus master id, ROM channel table 0xE1C038D8 */
#define DMA_LINE        0x48u           /* bytes per line */
#define DMA_LINES       0x4Cu           /* lines - 1 */
#define DMA_REGION      0xA0u
#define DMA_ADDRESS     0xA4u
#define DMA_MODE        0xC4u

static uint32_t config(uint32_t offset) { return RD32(RAWPRO_CONFIG + offset); }

/* ---- patches ------------------------------------------------------------- */

static void job_address_hook(void *job, uint32_t *out);

/* In pages of 64 KB, one page per apply_patches() call. The word that makes Canon use the new
 * setting comes last. */
static struct patch patches[] = {
    /* 0xE0CA4044 returns the address for the second output: ldr.w pc, [pc, #0] + our function */
    { .addr = (uint8_t *) 0xE0CA4044, .old_value = 0x460CB530, .new_value = 0xF000F8DF, .is_instruction = 1 },
    { .addr = (uint8_t *) 0xE0CA4048, .old_value = 0xF6CFB085, .new_value = 0 /* set at boot */ },
    /* BoomerSelector.c:358 asserts when channel 3 changes its source: beq -> b */
    { .addr = (uint8_t *) 0xE0840548, .old_value = 0xD00742A0, .new_value = 0xE00742A0, .is_instruction = 1 },
    /* record of stock 4K: second output off -> after the shrink, and its DMA setting */
    { .addr = (uint8_t *) 0xE2243C90, .old_value = 4, .new_value = 2 },
    { .addr = (uint8_t *) 0xE2243CB8, .old_value = 0, .new_value = 2 },
    /* use that word of the record without the RAW movie flag: beq -> b */
    { .addr = (uint8_t *) 0xE0BE2ED8, .old_value = 0x2104D032, .new_value = 0x2104E032, .is_instruction = 1 },
};

static int patched;
static char patch_note[48] = "not patched";

static void remove_patches(int count)
{
    while (count-- > 0) unpatch_memory((uint32_t) patches[count].addr);
}

static int page_of(int i) { return (uint32_t) patches[i].addr >> 16; }

static void apply_all_patches(void)
{
    patches[1].new_value = (uint32_t) &job_address_hook;
    for (int i = 0; i < COUNT(patches); i++)
    {
        patches[i].size = 4;
        patches[i].keep_rom_memtype = 1;
        patches[i].description = "rawfull: RAW after the shrink";
        if (RD32(patches[i].addr) != patches[i].old_value)
        {
            snprintf(patch_note, sizeof(patch_note), "%08X is not stock", (uint32_t) patches[i].addr);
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
    snprintf(patch_note, sizeof(patch_note), "patched");
}

/* ---- frames --------------------------------------------------------------- */

#define BUFFERS         3
#define ONE_FRAMES      8               /* "1 frame": a short run, one frame of its middle is saved */
#define MANY_FRAMES     100
#define MAX_FRAME_SIZE  (4016 * 2256 * 3 / 2)       /* 12 bits per pixel */
#define FILL            0xA5            /* buffers are filled with it, so missing lines can be seen */
#define FILL_WORD       0xA5A5A5A5u
#define GUARD           64              /* bytes after the frame that must not change */
#define MARK_WORDS      4               /* words at both ends of a frame: still FILL = not written */

static struct ibus_buf buffers[BUFFERS];
static uint32_t frame_size, frame_line, frame_lines;

/* shared with the hook */
static volatile int capturing;
static volatile int frames_wanted;
static volatile int given, finished, partial, untouched;
static volatile int refused, canon_address;
static volatile int calls, slowest_us;
static volatile uint32_t last_call_us;

static int still_filled(int buffer, uint32_t offset)
{
    volatile uint32_t *word = (volatile uint32_t *)((uint32_t) buffers[buffer].cpu + offset);
    for (int i = 0; i < MARK_WORDS; i++)
        if (word[i] != FILL_WORD) return 0;
    return 1;
}

static void mark(int buffer, uint32_t offset)
{
    volatile uint32_t *word = (volatile uint32_t *)((uint32_t) buffers[buffer].cpu + offset);
    for (int i = 0; i < MARK_WORDS; i++) word[i] = FILL_WORD;
}

#define FRAME_END (frame_size - 4 * MARK_WORDS)
#define SAVED_FRAME (frames_wanted - BUFFERS)   /* the last two are not saved: the output stops after them */

/* An earlier frame may have used the same buffer, so mark the end of every line again.
 * Only for the saved frame: 2256 uncached writes. */
static void mark_lines(int buffer)
{
    uint32_t end = (uint32_t) buffers[buffer].cpu + frame_size;
    for (uint32_t a = (uint32_t) buffers[buffer].cpu + frame_line - 4; a < end; a += frame_line)
        *(volatile uint32_t *) a = FILL_WORD;
}

/* What happened to the frame that was last given this buffer? */
static void judge(int buffer)
{
    if (!still_filled(buffer, FRAME_END)) finished++;
    else if (!still_filled(buffer, 0)) partial++;
    else untouched++;
}

static int second_output_ready(void)
{
    return config(FIRST_OUTPUT) == 1 && config(SECOND_OUTPUT) == 2
        && RD32(DMA_CH3 + DMA_LINE) == frame_line && RD32(DMA_CH3 + DMA_LINES) + 1 == frame_lines;
}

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

    uint32_t now = (uint32_t) get_us_clock();
    if (calls++ && (int)(now - last_call_us) > slowest_us) slowest_us = now - last_call_us;
    last_call_us = now;

    if (!capturing) return;
    if (given >= frames_wanted || RECORDING) { capturing = 0; return; }
    if (out[0] | out[1]) { canon_address++; return; }
    if (!second_output_ready()) { refused++; return; }

    int buffer = given % BUFFERS;
    if (given >= BUFFERS) judge(buffer);
    mark(buffer, 0);
    mark(buffer, FRAME_END);
    if (given == SAVED_FRAME) mark_lines(buffer);
    out[0] = (uint32_t) buffers[buffer].ibus;
    out[1] = (uint32_t)(buffers[buffer].ibus >> 32);
    given++;
}

/* ---- report: LCD and log -------------------------------------------------- */

#define COLS    56
#define ROWS    14

static char report[ROWS][COLS + 1];
static int report_rows;

static void draw_report(void)
{
    for (int i = 0; i < report_rows; i++)
        bmp_printf(FONT(FONT_MONO_20, COLOR_WHITE, COLOR_BLACK), 20, 40 + i * 22, "%-56s", report[i]);
    refresh_yuv_from_rgb();
}

static void write_log(const char *text)
{
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/RAWFULL.LOG");
    if (!f) return;
    FIO_WriteFile(f, text, strlen(text));
    FIO_WriteFile(f, "\n", 1);
    FIO_CloseFile(f);
}

/* One line on the screen and in the log */
#define say(...) do { \
    char *line_ = report[MIN(report_rows, ROWS - 1)]; \
    snprintf(line_, COLS + 1, __VA_ARGS__); \
    report_rows = MIN(report_rows + 1, ROWS); \
    write_log(line_); \
} while (0)

static void log_words(const char *name, uint32_t address, int count)
{
    char line[200];
    int len = snprintf(line, sizeof(line), "  %s %08X:", name, address);
    for (int i = 0; i < count && len < (int) sizeof(line) - 10; i++)
        len += snprintf(line + len, sizeof(line) - len, " %X", RD32(address + 4 * i));
    write_log(line);
}

static void report_setup(void)
{
    uint32_t size = RD32(RAWPRO_SIZE);
    say("outputs: first %d (1=full), second %d (4=off, 2=shrunk)", config(FIRST_OUTPUT), config(SECOND_OUTPUT));
    say("shrink blocks %d%d%d%d, input %dx%d", config(0x24), config(0x28), config(0x2C), config(0x30),
        (((size >> 2) & 0x1FFF) + 1) * 4, ((size >> 16) & 0x3FFF) + 1);
    say("ch1 %d bytes x %d, mode %X", RD32(DMA_CH1 + DMA_LINE), RD32(DMA_CH1 + DMA_LINES) + 1, RD32(DMA_CH1 + DMA_MODE));
    say("ch3 %d bytes x %d, mode %X", RD32(DMA_CH3 + DMA_LINE), RD32(DMA_CH3 + DMA_LINES) + 1, RD32(DMA_CH3 + DMA_MODE));
    log_words("config", RAWPRO_CONFIG, 14);
    log_words("state", RAWPRO_STATE, 24);
    log_words("ch1 size", DMA_CH1 + 0x38, 15);
    log_words("ch3 size", DMA_CH3 + 0x38, 15);
    log_words("ch1 address", DMA_CH1 + DMA_REGION, 10);
    log_words("ch3 address", DMA_CH3 + DMA_REGION, 10);
}

/* ---- the saved frame ------------------------------------------------------ */

static void describe_frame(int buffer)
{
    const uint8_t *frame = buffers[buffer].cpu;
    int missing = 0, low = 4095, high = 0;
    uint32_t sum[4] = { 0 }, count = 0;

    for (uint32_t y = 0; y < frame_lines; y++)
        if (*(volatile uint32_t *)(frame + (y + 1) * frame_line - 4) == FILL_WORD) missing++;

    /* 12-bit pixels, two in three bytes, low bits first [not proven on this output] */
    for (uint32_t y = 0; y + 1 < frame_lines; y += 32)
        for (uint32_t x = 0; x + 2 < frame_line; x += 96)
        {
            for (int row = 0; row < 2; row++)
            {
                const uint8_t *p = frame + (y + row) * frame_line + x;
                int a = p[0] | (p[1] & 15) << 8, b = p[1] >> 4 | p[2] << 4;
                sum[row * 2] += a;
                sum[row * 2 + 1] += b;
                low = MIN(low, MIN(a, b));
                high = MAX(high, MAX(a, b));
            }
            count++;
        }

    say("saved frame: %d of %d lines missing", missing, frame_lines);
    if (count) say("average %d %d / %d %d, min %d max %d",
                   sum[0] / count, sum[1] / count, sum[2] / count, sum[3] / count, low, high);
}

static void save_frame(int buffer)
{
    char name[40];
    uint32_t size;
    int n = 0;
    do snprintf(name, sizeof(name), "ML/LOGS/RAWF%04d.BIN", n++);
    while (n < 10000 && FIO_GetFileSize(name, &size) == 0);

    FILE *f = FIO_CreateFile(name);
    int written = f ? FIO_WriteFile(f, buffers[buffer].cpu, frame_size) : 0;
    if (f) FIO_CloseFile(f);
    say("%s %s, %d bytes, line %d", name + 8, written == (int) frame_size ? "saved" : "NOT SAVED", written, frame_line);
}

/* ---- capture -------------------------------------------------------------- */

static void free_buffers(void)
{
    for (int i = 0; i < BUFFERS; i++) exmem_ibus_free(&buffers[i]);
}

static int allocate_buffers(void)
{
    for (int i = 0; i < BUFFERS; i++)
    {
        if (exmem_ibus_alloc(&buffers[i], frame_size + GUARD, 64, DMA_CH3_PID, 0) != 0 || !buffers[i].ibus)
        {
            say("NO MEMORY: %d of %d buffers", i, BUFFERS);
            free_buffers();
            return 0;
        }
        memset(buffers[i].cpu, FILL, frame_size + GUARD);
    }
    return 1;
}

/* Slowest time between two LiveView frames in the next ms, or 0 if the hook was not called */
static int measure_liveview(int ms, int *frames)
{
    calls = 0;
    slowest_us = 0;
    msleep(ms);
    *frames = calls;
    return slowest_us;
}

static void capture(int frames)
{
    if (!patched) { say("NO CAPTURE: %s", patch_note); return; }
    if (config(SECOND_OUTPUT) != 2)
    {
        say("NO CAPTURE: second output is not on.");
        say("Use 4K, no crop. Press PLAY, go back, run again.");
        return;
    }

    frame_line  = RD32(DMA_CH3 + DMA_LINE);
    frame_lines = RD32(DMA_CH3 + DMA_LINES) + 1;
    frame_size  = frame_line * frame_lines;
    if (frame_line < 1024 || frame_line > 8192 || frame_line % 4 || frame_lines < 512 || frame_size > MAX_FRAME_SIZE)
    {
        say("NO CAPTURE: unexpected size of channel 3");
        return;
    }

    int idle_frames;
    int idle_us = measure_liveview(1000, &idle_frames);
    if (!idle_frames) { say("NO CAPTURE: hook is not called"); return; }
    if (!allocate_buffers()) return;

    given = finished = partial = untouched = refused = canon_address = 0;
    frames_wanted = frames;
    say("CAPTURING %d frames. Stopped here = freeze", frames);
    draw_report();
    msleep(500);

    calls = 0;
    slowest_us = 0;
    capturing = 1;
    for (int ms = 0; capturing && ms < frames * 60 + 2000; ms += 50) msleep(50);
    int timeout = capturing;
    capturing = 0;
    int busy_us = slowest_us, busy_calls = calls;

    /* a job that was already prepared may still write */
    msleep(500);
    for (int i = 0; i < MIN(given, BUFFERS); i++) judge(i);

    int overrun = 0;
    for (int i = 0; i < BUFFERS; i++)
        for (int k = 0; k < GUARD; k++)
            if (((volatile uint8_t *) buffers[i].cpu)[frame_size + k] != FILL) { overrun++; break; }

    report_rows--;      /* replaces the CAPTURING line on the screen */
    say("frames: %d given, %d complete, %d partial, %d empty", given, finished, partial, untouched);
    say("%s, %d LV frames, refused %d, Canon's %d", timeout ? "TIMEOUT" : "in time", busy_calls, refused, canon_address);
    say("slowest LV frame: %d.%d ms, before %d.%d ms", busy_us / 1000, busy_us / 100 % 10, idle_us / 1000, idle_us / 100 % 10);
    if (overrun) say("WRITTEN PAST THE END in %d buffers", overrun);
    draw_report();

    if (given == frames_wanted)
    {
        int buffer = SAVED_FRAME % BUFFERS;
        describe_frame(buffer);
        save_frame(buffer);
    }
    free_buffers();
}

/* ---- task and menu -------------------------------------------------------- */

static volatile int run_request, stop, task_running;
static void *task_stack;

static int liveview_ready(void)
{
    return is_movie_mode() && lv && !RECORDING && !gui_menu_shown();
}

static void run_test(void)
{
    report_rows = 0;
    say("RAWFULL %s, %s", mode == MODE_READ ? "read only" : mode == MODE_ONE ? "1 frame" : "100 frames", patch_note);
    if (!liveview_ready())        { say("NOT RUN: needs movie LiveView"); return; }
    if (raw_lv_is_enabled())      { say("NOT RUN: turn RAW video off first"); return; }

    report_setup();
    if (mode == MODE_ONE) capture(ONE_FRAMES);
    if (mode == MODE_MANY) capture(MANY_FRAMES);
    say("DONE");
}

static void rawfull_task(void *unused)
{
    int show = 0;
    while (!stop)
    {
        msleep(200);
        if (gui_menu_shown()) { show = 0; continue; }
        if (run_request)
        {
            msleep(1500);       /* LiveView after the menu */
            if (gui_menu_shown()) continue;
            run_request = 0;
            run_test();
            show = 300;         /* one minute, for the photo */
        }
        if (show > 0 && !RECORDING && --show % 5 == 0) draw_report();
    }
    task_running = 0;
}

static MENU_SELECT_FUNC(run_select)
{
    if (mode == MODE_OFF) return;
    run_request = 1;
}

static MENU_UPDATE_FUNC(run_update)
{
    if (mode == MODE_OFF) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Choose a test first.");
    else if (run_request) MENU_SET_VALUE("leave menu");
}

static MENU_UPDATE_FUNC(mode_update)
{
    if (mode >= MODE_ONE && !patched)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Restart the camera to apply (%s).", patch_note);
    else if (mode < MODE_ONE && patched)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Restart the camera to remove the patches.");
}

static struct menu_entry rawfull_menu[] = {
    {
        .name       = "RAW full width test",
        .select     = menu_open_submenu,
        .help       = "Captures RAW frames of the whole sensor width in 4K. No recording.",
        .children   = (struct menu_entry[]) {
            {
                .name    = "Test",
                .priv    = &mode,
                .max     = MODE_MANY,
                .update  = mode_update,
                .choices = CHOICES("OFF", "Read only", "1 frame", "100 frames"),
                .help    = "Read only changes nothing in Canon's code.",
                .help2   = "The other two need a restart. Use 4K 25p, no crop, Standby low res OFF.",
            },
            {
                .name    = "Run",
                .select  = run_select,
                .update  = run_update,
                .help    = "Press SET, then leave the menu and wait for DONE on the screen.",
            },
            MENU_EOL,
        },
    },
};

static unsigned int rawfull_init(void)
{
    if (mode >= MODE_ONE) apply_all_patches();
    menu_add("Movie", rawfull_menu, COUNT(rawfull_menu));
    task_running = 1;
    if (!task_create_own_stack("rawfull", 0x1e, 0x2000, rawfull_task, 0, &task_stack)) task_running = 0;
    return 0;
}

static unsigned int rawfull_deinit(void)
{
    stop = 1;
    capturing = 0;
    for (int i = 0; i < 100 && task_running; i++) msleep(100);
    if (patched) remove_patches(COUNT(patches));
    patched = 0;
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(rawfull_init)
    MODULE_DEINIT(rawfull_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(mode)
MODULE_CONFIGS_END()
