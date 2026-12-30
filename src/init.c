/** \file
 * Common startup code (for all models).
 *
 * !!!!!! FOR NEW PORTS, READ PROPERTY.C FIRST !!!!!!
 * OTHERWISE YOU CAN CAUSE PERMANENT CAMERA DAMAGE
 * 
 */
/*
 * Copyright (C) 2009 Trammell Hudson <hudson+ml@osresearch.net>
 * 
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#include "dryos.h"
#include "dryos_rpc.h"
#include "config.h"
#include "version.h"
#include "bmp.h"
#include "menu.h"
#include "property.h"
#include "consts.h"
#include "tskmon.h"
#include "rom_values.h"

#include "boot-hack.h"
#include "ml-cbr.h"
#include "backtrace.h"

extern int uart_printf(const char * fmt, ...);

extern void platform_post_init();

#if defined(FEATURE_GPS_TWEAKS)
#include "gps.h"
#endif

// #define CONFIG_HELLO_WORLD
#include <stdarg.h>
#include "compositor.h"

#if defined(CONFIG_HELLO_WORLD)
#include "fw-signature.h"
#endif

#if defined(CONFIG_MMU_REMAP)
#include "patch.h"
#include "propvalues.h"
#endif

static int _hold_your_horses = 1; // 0 after config is read
int ml_started = 0; // 1 after ML is fully loaded
int ml_gui_initialized = 0; // 1 after gui_main_task is started 
struct task *first_task = 0; // first item in the array of task structs

#if defined(CONFIG_R8)
/* The last task switches on each CPU core, for the crash log: which task ran while the frame that
 * was not finished in time was on its way to memory. */
#define SWITCH_COUNT 256u
static struct { const char *name; uint32_t us; } switch_log[2][SWITCH_COUNT];
static volatile uint32_t switch_pos[2];
static volatile int switch_stop;            /* 1 from the first assert until the log is on the card */
static uint32_t switch_stop_us;

static void switch_note(const char *name)
{
    uint32_t core;
    asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(core));
    core &= 3;
    if (switch_stop || core > 1) return;
    uint32_t i = switch_pos[core]++ % SWITCH_COUNT;
    switch_log[core][i].name = name;
    switch_log[core][i].us = GET_DIGIC_TIMER();
}

/* Task switch number i (0 = newest) on a core: its name and how many us before the assert it
 * started. Returns 0 when there is none. */
int r8_switch_get(int core, uint32_t i, const char **name, uint32_t *us_before)
{
    if (i >= SWITCH_COUNT || i >= switch_pos[core]) return 0;
    uint32_t k = (switch_pos[core] - 1u - i) % SWITCH_COUNT;
    *name = switch_log[core][k].name;
    *us_before = (switch_stop_us - switch_log[core][k].us) & 0xFFFFF;   /* 20-bit timer */
    return 1;
}
#endif

/**
 * Called by DryOS when it is dispatching (or creating?)
 * a new task.
 */
static void
my_task_dispatch_hook(
        struct context **p_context_old,    /* on new DryOS (6D+), this argument is different (small number, unknown meaning) */
        struct task *prev_task_unused,     /* only present on new DryOS */
        struct task *next_task_new         /* only present on new DryOS; old versions use HIJACK_TASK_ADDR */
)
{
    struct task * next_task = 
        #ifdef CONFIG_NEW_DRYOS_TASK_HOOKS
        next_task_new;
        #else
        *(struct task **)(HIJACK_TASK_ADDR);
        #endif

/* very verbose; disabled by default */
#undef DEBUG_TASK_HOOK
#ifdef DEBUG_TASK_HOOK
#ifdef CONFIG_NEW_DRYOS_TASK_HOOKS
    /* new DryOS */
    qprintf("[****] task_hook(%x) %x(%s) -> %x(%s), from %x\n",
        p_context_old,
        prev_task_unused, prev_task_unused ? prev_task_unused->name : "??",
        next_task, next_task ? next_task->name : "??",
        read_lr()
    );
#else
    /* old DryOS */
    qprintf("[****] task_hook(%x) -> %x(%s), from %x\n",
        p_context_old,
        next_task, next_task ? next_task->name : "??",
        read_lr()
    );
#endif  /* CONFIG_NEW_DRYOS_TASK_HOOKS */
#endif  /* DEBUG_TASK_HOOK */

    if (!next_task)
        return;

#if defined(CONFIG_R8)
    switch_note(next_task->name);
#endif

#ifdef CONFIG_NEW_DRYOS_TASK_HOOKS
    /* on new DryOS, first argument is not context; get it from the task structure */
    /* this also works for some models with old-style DryOS, but not all */
    struct context *context = next_task->context;
#else
    /* on old DryOS, context is passed as argument
     * on some models (not all!), it can be found in the task structure as well */
    struct context *context = p_context_old ? (*p_context_old) : 0;
#endif
    
    if (!context)
        return;
    
#ifdef CONFIG_TSKMON
    tskmon_task_dispatch(next_task);
#endif
    
    if (ml_started)
    {
        /* all task overrides should be done by now */
        return;
    }

    // Do nothing unless a new task is starting via the trampoile
    if(context->pc != (uint32_t)task_trampoline)
        return;

    thunk entry = (thunk) next_task->entry;

    qprintf("[****] Starting task %x(%x) %s\n", next_task->entry, next_task->arg, next_task->name);

    // Search the task_mappings array for a matching entry point
    extern struct task_mapping _task_overrides_start[];
    extern struct task_mapping _task_overrides_end[];
    struct task_mapping *mapping = _task_overrides_start;

    for( ; mapping < _task_overrides_end ; mapping++ )
    {
#if defined(POSITION_INDEPENDENT)
        mapping->replacement = PIC_RESOLVE(mapping->replacement);
#endif
        thunk original_entry = mapping->orig;
        if( original_entry != entry )
            continue;

/* -- can't call debugmsg from this context */
        qprintf("[****] Replacing task %x with %x\n",
            original_entry,
            mapping->replacement
        );

        next_task->entry = mapping->replacement;
        break;
    }
}

/** Call all of the init functions  */
static void
call_init_funcs()
{
    extern struct task_create _init_funcs_start[];
    extern struct task_create _init_funcs_end[];
    struct task_create * init_func = _init_funcs_start;

    for( ; init_func < _init_funcs_end ; init_func++ )
    {
#if defined(POSITION_INDEPENDENT)
        init_func->entry = PIC_RESOLVE(init_func->entry);
        init_func->name = PIC_RESOLVE(init_func->name);
#endif
        DebugMsg( DM_MAGIC, 3,
            "Calling init_func %s (%x)",
            init_func->name,
            (uint32_t) init_func->entry
        );
        thunk entry = (thunk) init_func->entry;
        entry();
    }
}

static void nop( void ) { }
void menu_init( void ) __attribute__((weak,alias("nop")));
void debug_init( void ) __attribute__((weak,alias("nop")));

static int magic_off = 0; // Set to 1 to disable ML
static int magic_off_request = 0;

int magic_is_off() 
{
    return magic_off; 
}

void _disable_ml_startup() {
    magic_off_request = 1;
}

#if defined(CONFIG_AUTOBACKUP_ROM)

#define BACKUP_BLOCKSIZE 0x00100000

static void backup_region(char *file, uint32_t base, uint32_t length)
{
    FILE *handle = NULL;
    uint32_t size = 0;
    uint32_t pos = 0;

    if (base == 0 || length == 0)
        return;

    /* already backed up that region? */
    if((FIO_GetFileSize( file, &size ) == 0) && (size == length) )
    {
        return;
    }
    
    /* no, create file and store data */

    void* buf = malloc(BACKUP_BLOCKSIZE);
    if (!buf) return;

    handle = FIO_CreateFile(file);
    if (handle)
    {
      while(pos < length)
      {
         uint32_t blocksize = BACKUP_BLOCKSIZE;
        
          if(length - pos < blocksize)
          {
              blocksize = length - pos;
          }
          
          /* copy to RAM before saving, because ROM is slow and may interfere with LiveView */
          memcpy(buf, &((uint8_t*)base)[pos], blocksize);
          
          FIO_WriteFile(handle, buf, blocksize);
          pos += blocksize;
      }
      FIO_CloseFile(handle);
    }
    
    free(buf);
}

static void backup_rom_task()
{
    backup_region("ML/LOGS/ROM1.BIN", ROM1_ADDR, ROM1_SIZE);
    backup_region("ML/LOGS/ROM0.BIN", ROM0_ADDR, ROM0_SIZE);
}
#endif

#ifdef CONFIG_HELLO_WORLD

static void draw_test_pattern(int colour)
{
    uint8_t *b = bmp_vram();

    // draw a rectangle on the exact visible border
    for (int y=0; y < 480; y++)
    {
        bmp_putpixel_fast(b, 0, y, colour);
        bmp_putpixel_fast(b, 719, y, colour);
    }
    for (int x=0; x < 720; x++)
    {
        bmp_putpixel_fast(b, x, 0, colour);
        bmp_putpixel_fast(b, x, 479, colour);
    }
}

#ifdef FEATURE_VRAM_RGBA

/** kitor: This aint pretty, but we selectively call bmp init functions
 *  and run required tasks. Other solution would be to have function in bmp.c
 *  to break static scope.
 *
 * We should be safe to run them as:
 * - we are already past _mem_init()
 * - if this code runs, we successfully started ml_init task */
static void init_bmp_indexed()
{
    //first call bmp_init
    extern struct task_create _init_funcs_start[];
    extern struct task_create _init_funcs_end[];
    struct task_create * init_func = _init_funcs_start;

    for( ; init_func < _init_funcs_end ; init_func++ )
    {
        if(strcmp(init_func->name, "bmp_init") == 0)
        {
            thunk entry = (thunk) init_func->entry;
            entry();
            break;
        }
    }

    //then start redraw_task
    extern struct task_create _tasks_start[];
    extern struct task_create _tasks_end[];
    struct task_create * task = _tasks_start;

    for( ; task < _tasks_end ; task++ )
    {
        if(strcmp(task->name, "redraw_task") == 0)
        {
            task_create(
                task->name,
                task->priority,
                task->stack_size,
                task->entry,
                task->arg
            );
            break;
        }
    }
}
#endif

static void hw_log_line(const char *fmt, ...)
{
    static char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    buf[n] = '\0';
    DryosDebugMsg(0, 15, "[HWLOG] %s", buf);
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/HELLO.LOG");
    if (!f) return;
    FIO_WriteFile(f, buf, (size_t)n);
    FIO_CloseFile(f);
}

static void hello_world()
{
    int sig = compute_signature((uint32_t*)SIG_START, 0x10000);
    uint32_t px = XCM_PTR;
    hw_log_line("STEP2 hello_world sig=0x%08x disp=%d xcm_ptr=0x%08x wsem=0x%08x\n",
                sig, DISPLAY_IS_ON, px, *(volatile uint32_t *)0x18b30);
    if (px)
    {
        hw_log_line("STEP2_XCM l0=0x%08x l1=0x%08x l2=0x%08x l3=0x%08x\n",
                    (uint32_t)XCM_GetSourceSurface(_pXCM, 0),
                    (uint32_t)XCM_GetSourceSurface(_pXCM, 1),
                    (uint32_t)XCM_GetSourceSurface(_pXCM, 2),
                    (uint32_t)XCM_GetSourceSurface(_pXCM, 3));
    }

    #ifdef FEATURE_VRAM_RGBA
    //kitor: see comment on init_bmp_indexed() above
    init_bmp_indexed();
    #endif
    msleep(500);

    hw_log_line("STEP3 post_bmp vram_raw=0x%08x rgb_vram=0x%08x pNew=0x%08x lid=%d disp=%d\n",
                (uint32_t)bmp_vram_raw(), (uint32_t)rgb_vram_info,
                (uint32_t)pNewLayer, _rgb_vram_layer_id, DISPLAY_IS_ON);
    if (pNewLayer)
    {
        hw_log_line("STEP3_MARV sig=0x%08x bmp=0x%08x ibus=%x:%08x w=%u h=%u rw=%u\n",
                    pNewLayer->signature, (uint32_t)pNewLayer->bitmap_data,
                    (uint32_t)(pNewLayer->ibus_addr >> 32),
                    (uint32_t)(pNewLayer->ibus_addr & 0xFFFFFFFFu),
                    pNewLayer->width, pNewLayer->height, pNewLayer->req_width);
    }

    // wait for GUI to be up
    //kitor: we already did it once in boot_post_init_task() ?!
    int wait_n = 0;
    while (!bmp_vram_raw())
    {
        wait_n++;
        if (wait_n == 30)
        {
            hw_log_line("STEP3_WAIT bmp_vram_raw still NULL after 3s\n");
        }
        msleep(100);
    }

    //DryosDebugMsg(0, 15, "==== HELLO WORLD ====");
    int colour = 4;
    int iter = 0;
    while(1)
    {
        if (iter == 0 || iter == 5 || iter == 15)
        {
            hw_log_line("LOOP iter=%d disp=%d refresh_before=%d rgb_vram=0x%08x\n",
                        iter, DISPLAY_IS_ON, ml_refresh_display_needed, (uint32_t)rgb_vram_info);
        }
        bmp_printf(FONT_LARGE, 140, 50, "Hello, World!");
        bmp_printf(FONT_LARGE, 140, 400, "firmware signature = 0x%x", sig);

        if (colour == 15)
            colour = 4;
        else
            colour++;
        //DryosDebugMsg(0, 15, "display mode: %d", display_output_mode);
        DryosDebugMsg(0, 15, "colour: %d", colour);
        draw_test_pattern(colour);

        ml_refresh_display_needed = 1;
        msleep(200);
        iter++;
        //info_led_blink(1, 500, 500);
    }
}
#endif

#ifdef CONFIG_DUMPER_BOOTFLAG
static void dumper_bootflag()
{
    msleep(5000);
    SetGUIRequestMode(GUIMODE_PLAY);
    msleep(1000);
    bmp_fill(COLOR_BLACK, 0, 0, 720, 480);
    bmp_printf(FONT_LARGE, 50, 100, "Please wait...");
    msleep(2000);

    if (CURRENT_GUI_MODE != GUIMODE_PLAY)
    {
        bmp_printf(FONT_LARGE, 50, 150, "Hudson, we have a problem!");
        return;
    }
    
    /* this requires CONFIG_AUTOBACKUP_ROM */
    bmp_printf(FONT_LARGE, 50, 150, "ROM Backup...");
    backup_rom_task();

    // do not try to enable bootflag in LiveView, or during sensor cleaning (it will fail while writing to ROM)
    // no check is done here, other than a large delay and doing this while in Canon menu
    // todo: check whether the issue is still present with interrupts disabled
    bmp_printf(FONT_LARGE, 50, 200, "EnableBootDisk...");
    uint32_t old = cli();
    call("EnableBootDisk");
    sei(old);

    bmp_printf(FONT_LARGE, 50, 250, ":)");
}
#endif

static void led_fade(int arg1, void * on)
{
    /* emulate a fade-out PWM using a HPTimer */
    static int k = 16000;
    if (k > 0)
    {
        if (on)
            _card_led_on();
        else
            _card_led_off();
        int next_delay = (on ? k : 16000 - k);   /* cycle: 16000 us => 62.5 Hz */
        SetHPTimerNextTick(arg1, next_delay, led_fade, led_fade, (void *) !on);
        k -= MAX(16, k/32);  /* adjust fading speed and shape here */
    }
}

/* This runs ML initialization routines and starts user tasks.
 * Unlike init_task, from here we can do file I/O and others.
 */
#if defined(CONFIG_R8)
/* defined next to the assert handler below; needed earlier for the boot marker */
static void r8_diag_log(const char *tag);
static void r8_diag_flush(void);
static void r8_diag_task(void *unused);
#endif

static void my_big_init_task()
{
    _mem_init();
    _find_ml_card();
#if defined(CONFIG_R8)
    /* No SD write at boot any more: r8_diag_log() only appends to its RAM buffer until the
     * delayed r8_diag_task flushes it (see r8_diag_flush). The boot marker used to be the
     * first card write of the whole session, right inside Canon's cold-boot window. */
    r8_diag_log("BOOT");
    static void *r8diag_stack;
    task_create_own_stack("r8diag", 0x1c, 0x1000, r8_diag_task, 0, &r8diag_stack);
#endif

    /* should we require SET for loading ML, or not? */
    extern int _set_at_startup;
    _set_at_startup = config_flag_file_setting_load("ML/SETTINGS/REQUIRE.SET");
#ifdef CONFIG_HELLO_WORLD
    FIO_RemoveFile("ML/LOGS/HELLO.LOG");
    hw_log_line("STEP1 enter my_big_init_task card=%s magic_off_req=%d req_set=%d\n",
                get_ml_card() ? get_ml_card()->drive_letter : "?",
                magic_off_request, _set_at_startup);
#endif

    // at this point, gui_main_task should be started and should be able to tell whether SET was pressed at startup
    if (magic_off_request != _set_at_startup)
    {
#ifdef CONFIG_HELLO_WORLD
        hw_log_line("STEP1B magic_off triggered!\n");
#endif
        /* should we bypass loading ML? */
        /* (pressing SET after this point will be ignored) */
        magic_off = 1;

    #if defined(CONFIG_ADDITIONAL_VERSION)
        /* fixme: enable on all models */
        extern char additional_version[];
        additional_version[0] = '-';
        additional_version[1] = 'm';
        additional_version[2] = 'l';
        additional_version[3] = '-';
        additional_version[4] = 'o';
        additional_version[5] = 'f';
        additional_version[6] = 'f';
        additional_version[7] = '\0';
    #endif

        /* some very basic feedback - fade out the SD led */
        SetHPTimerAfterNow(1000, led_fade, led_fade, 0);

        /* do not continue loading ML */
        return;
    }

#if defined(CONFIG_MMU_REMAP) && defined(CONFIG_RPC)
    int err = apply_normal_patches();
    if (err < 0)
        qprintf("Error from apply_normal_patches: %d\n", err);
#endif

    _load_fonts();
#ifdef CONFIG_R8
    extern void menu_style_load_font(void);
    menu_style_load_font();
#endif

    // SJE not sure on best place to do this.  Before HELLO_WORLD is nice
    // if possible, needs to be after DryOS inits task scheduler.  I assume
    // that has happened but don't know how to check.
    //
    // DryOS keeps task structs in an array, the first task is created
    // very early and never removed (the "idle" task).  TaskId is index
    // into the array, so we can find first item knowing any other.
    first_task = current_task->self - ((current_task->taskId & 0xffff) - 1);

#ifdef CONFIG_HELLO_WORLD
    hello_world();
    return;
#endif

#ifdef CONFIG_DUMPER_BOOTFLAG
    dumper_bootflag();
    return;
#endif

#ifdef CONFIG_XF605
    uart_printf("hello from ML, before early tasks");
#endif

    call("DisablePowerSave");
    _ml_cbr_init();
    menu_init();
    debug_init();
    call_init_funcs(); // among other things, this initialises modules
    msleep(200); // leave some time for property handlers to run


#ifdef CONFIG_XF605
    uart_printf("hello from ML, after early tasks");
#endif

    #if defined(CONFIG_AUTOBACKUP_ROM) && !defined(CONFIG_QEMU)
    /* backup ROM first time to be prepared if anything goes wrong. choose low prio */
    /* On 5D3, this needs to run after init functions (after card tests) */
    task_create("ml_backup", 0x1f, 0x4000, backup_rom_task, 0 );
    #endif

    /* Read ML config. if feature disabled, nothing happens */
    config_load();

    debug_init_stuff();

    #ifdef FEATURE_GPS_TWEAKS
    gps_tweaks_startup_hook();
    #endif

    _hold_your_horses = 0; // config read, other overriden tasks may start doing their job

    // Create all of our auto-create tasks, defined via TASK_CREATE()
    extern struct task_create _tasks_start[];
    extern struct task_create _tasks_end[];
    struct task_create * task = _tasks_start;

    int ml_tasks = 0;
    for( ; task < _tasks_end ; task++ )
    {
#if defined(POSITION_INDEPENDENT)
        task->name = PIC_RESOLVE(task->name);
        task->entry = PIC_RESOLVE(task->entry);
        task->arg = PIC_RESOLVE(task->arg);
#endif
#ifdef CONFIG_R8
        /* These stacks need 124 KB. task_create() takes them from the 904 KB pool that holds the
         * stacks of all Canon tasks, and Canon fills most of it: a RAM dump without ML has 103 KB
         * left. If the pool is full, task_create() asserts, in ML's task or in one of Canon's. */
        void *stack_mem;    /* never freed, the tasks run until power-off */
        task_create_own_stack(task->name, task->priority, task->stack_size,
                              task->entry, task->arg, &stack_mem);
        msleep(40);
#else
        task_create(
            task->name,
            task->priority,
            task->stack_size,
            task->entry,
            task->arg
        );
#endif
        ml_tasks++;
    }

#ifdef CONFIG_R8
    extern void livev_tasks_create_r8(void);
    livev_tasks_create_r8();    /* TASK_CREATE tasks that don't fit in the kernel stack pool */
#endif

    msleep(500);
#ifdef CONFIG_XF605
    uart_printf("hello from ML, after late tasks");
#endif

    ml_started = 1;
}

/** Blocks execution until config is read */
void hold_your_horses()
{
    while (_hold_your_horses)
    {
        msleep( 100 );
    }
}

#if defined(CONFIG_R8)
/** R8 crash/boot diagnostics.
 *
 * The words that decide an R8 movie/Open Gate failure are not in Canon's assert
 * message, so they are captured here:
 *   0x00016D18+4  row index used by ImageSequence (GetCurrentRow @0xE0B7FB02)
 *   0xE1393C9C[]  row -> sensor slot map (the ONLY such table in the ROM);
 *                 row 6 = 4K 50/60p family, row 13 = 4K crop/HI_FPS family
 *   0x00016030..  Prima::SensorDriverState block (assert at :2858 checks +8)
 *   0x00107550    imager mode / sub-mode
 *   num_patches   how many ROM patches were live when it crashed
 * Read-only: a handful of word loads, safe in the assert handler.
 */
static void r8_diag_block(char *buf, size_t size)
{
    uint32_t row  = *(volatile uint32_t *)(uintptr_t)0x00016D1Cu;
    int slot = -1;
    if (row < 17u)
        slot = (int)*(volatile uint32_t *)(uintptr_t)(0xE1393C9Cu + row * 4u);

    uint32_t sdp = *(volatile uint32_t *)(uintptr_t)0x00016030u;
    int sdrs_st = -1, sdrs_in = -1;
    if (sdp >= 0x00004000u && sdp < 0x3F000000u && (sdp & 3u) == 0u)
    {
        sdrs_st = (int)*(volatile uint32_t *)(uintptr_t)(sdp + 0x08u);
        sdrs_in = (int)*(volatile uint32_t *)(uintptr_t)(sdp + 0x1Cu);
    }
    snprintf(buf, size,
        "r8diag: row=%d slot=%d mv=%d res=%d fps=%d crop=%d pch=%d/%d\n"
        "r8diag: sd=%x %x %x %x sdrs=(st=%d last=%d) r6=(%x/%x/%x)\n",
        (int)row, slot, is_movie_mode() ? 1 : 0,
        video_mode_resolution, video_mode_fps, video_mode_crop,
        num_patches, MAX_PATCHES,
        (unsigned)sdp,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0x00016034u,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0x00016038u,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0x0001603Cu,
        sdrs_st, sdrs_in,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D090u,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D518u,
        (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DE28u);

    /* The DryOS pool for task stacks, in bytes (see the task loop in my_big_init_task). */
    size_t used = strlen(buf);
    uint32_t pool_size = *(volatile uint32_t *)(uintptr_t)0x000EB7A8u;
    snprintf(buf + used, size - used, "r8diag: stack pool %d, free now %d, lowest %d\n", (int)pool_size,
        (int)(pool_size - *(volatile uint32_t *)(uintptr_t)0x000EB7C4u),
        (int)(pool_size - *(volatile uint32_t *)(uintptr_t)0x000EB7C0u));
}

/* Delayed marker: a tiny task writes the steady-state block a few seconds in,
 * independent of how far the init task gets (some build paths return early). */
static void r8_diag_task(void *unused)
{
    (void)unused;
    /* Late enough to be past Canon's cold boot (row 9 -> active happens well before this),
     * and early enough to be useful: one marker plus the single R8DIAG.LOG write. */
    msleep(9000);
    r8_diag_log("LATE");
    r8_diag_flush();
}

/* Canon's boot window must stay free of card I/O: CRASH73/75 (2.40 s / 2.48 s) happen
 * before the module loader even starts. Markers are therefore collected in RAM and the
 * single R8DIAG.LOG write happens later from r8_diag_task. */
static char r8_diag_buf[1024];

static void r8_diag_log(const char *tag)
{
    char blk[320];
    char line[384];
    int n;
    size_t used = strlen(r8_diag_buf);

    if (used + sizeof(line) >= sizeof(r8_diag_buf)) return;
    r8_diag_block(blk, sizeof(blk));
    n = snprintf(line, sizeof(line), "[%s] %s", tag, blk);
    if (n <= 0) return;
    if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
    memcpy(r8_diag_buf + used, line, (size_t)n);
    r8_diag_buf[used + (size_t)n] = '\0';
}

static void r8_diag_flush(void)
{
    FILE *f;
    if (r8_diag_buf[0] == '\0')
        return;
    f = FIO_CreateFile("ML/LOGS/R8DIAG.LOG");
    if (!f) return;
    FIO_WriteFile(f, r8_diag_buf, strlen(r8_diag_buf));
    FIO_CloseFile(f);
}

/* Read hardware EventFlag (0xE08512D0: 0xD2402000 + id*4, alloc bitmap @0x0016AE80).
 * Guarded by id < 64 && bitmap[id] != 0 so unallocated slots / QEMU never touch MMIO. */
static void r8_evflag_read(uint32_t st_addr, uint32_t exp_arr,
                           uint32_t *out_got, uint32_t *out_exp)
{
    uint32_t idx = *(volatile uint32_t *)(uintptr_t)st_addr;
    uint32_t id  = *(volatile uint32_t *)(uintptr_t)(st_addr + 0x18u);
    *out_exp = (idx < 3u) ? *(volatile uint32_t *)(uintptr_t)(exp_arr + idx * 4u) : 0xFFFFu;
    if (id < 64u && *(volatile uint32_t *)(uintptr_t)(0x0016AE80u + id * 4u) != 0u)
        *out_got = *(volatile uint32_t *)(uintptr_t)(0xD2402000u + id * 4u) & 0x7FFFu;
    else
        *out_got = 0xFFFFu;
}
#endif /* CONFIG_R8 */

/**
 * Custom assert handler - intercept ERR70 and try to save a crash log.
 * Crash log should contain Canon error message.
 */
static char assert_msg[896] = "";
const char* get_assert_msg() { return assert_msg; }

/* The first assert is the cause. Canon goes on after it, and more follow within one frame, so they
 * are only counted until the first one is on the card. The same one again is not saved again: the
 * frame interrupt repeats it until the camera is switched off. */
static volatile uint32_t assert_key, assert_saved_key;     /* place in the code; key 0 = nothing waits */
static volatile int assert_more, assert_last_line;

const char* get_assert_more()
{
    static char txt[64];
    snprintf(txt, sizeof(txt), "after it: %d more asserts, last in line %d\n", assert_more, assert_last_line);
    return txt;
}

void assert_saved()
{
    uint32_t old = cli();
    assert_saved_key = assert_key;
    assert_key = 0;
    assert_more = 0;
    assert_last_line = 0;
#if defined(CONFIG_R8)
    switch_stop = 0;
#endif
    sei(old);
}

/* returns 1 if this one shall be saved */
static int assert_is_first(const char *file, int line)
{
    uint32_t key = (uint32_t)(uintptr_t)file + (uint32_t)line;
    uint32_t old = cli();
    int first = !assert_key && key != assert_saved_key;
    if (first) assert_key = key;
    else { assert_more++; assert_last_line = line; }
    sei(old);
    return first;
}

static void assert_save_crash_log(char* msg, char* file, int line, uint32_t lr)
{
    if (msg == NULL)
        msg = "nullptr";
    if (file == NULL)
        file = "nullptr";

#if defined(CONFIG_R8)
    uint32_t dm_obj = *(volatile uint32_t *)0x00004D80u;
    if (dm_obj >= 0x1000u && dm_obj < 0x40000000u && (dm_obj & 3u) == 0u)
        *(volatile uint32_t *)(dm_obj + 12u) = 0u;
    if (!assert_is_first(file, line)) return;
    switch_stop = 1;
    asm volatile("dmb sy" ::: "memory");
    switch_stop_us = GET_DIGIC_TIMER();
    uint32_t isp_comp = *(volatile uint32_t *)0x00017960u;
    uint32_t isp_wait = *(volatile uint32_t *)0x00017968u;
    uint32_t isp_miss = isp_wait & ~isp_comp;
    uint32_t isp_vd   = *(volatile uint32_t *)0x0001798Cu;
    uint32_t corr_msk = *(volatile uint32_t *)0x00015E8Cu;
    uint32_t sd_acc   = *(volatile uint32_t *)0x00016038u;
    uint32_t dp_flg   = *(volatile uint32_t *)0x0013BB98u;
    /* MainRaw, the sensor picture the ISP writes to memory (path channel 1): where the DMA stands
     * now and where it started. now - start tells how much of the last frame arrived.
     * 0xE08488AC only reads the channel's address register; ISP code calls it for its own
     * "Prev-Job is Not Complete" message, also only when MainRaw (bit 1) is missing. */
    uint32_t raw_now = (lv && (isp_miss & 2u)) ? ((uint32_t (*)(uint32_t))0xE08488ADu)(1) : 0u;
    uint32_t raw_start = 0;
    /* Still moving 300 us later = the picture is only late. Not moving = the DMA has stopped. */
    int raw_moved = 0;
    if (raw_now)
    {
        uint32_t t0 = GET_DIGIC_TIMER();
        for (int i = 0; i < 100000 && ((GET_DIGIC_TIMER() - t0) & 0xFFFFF) < 300; i++);
        raw_moved = (int)(((uint32_t (*)(uint32_t))0xE08488ADu)(1) - raw_now);
    }
    extern uint32_t sync_caches_max_us;
    extern volatile int ml_fio_last_ms, ml_fio_busy;
    int job_pprch = -1, job_mode = -1;
    uint32_t job_err = 0;
    uint32_t isp_obj = *(volatile uint32_t *)0x0000F710u;
    if (isp_obj >= 0x1000u && isp_obj < 0x40000000u && (isp_obj & 3u) == 0u)
    {
        uint32_t idx = *(volatile uint8_t *)(isp_obj + 20u);
        if (idx < 4u)
        {
            uint32_t slot = *(volatile uint32_t *)(isp_obj + 12u + idx * 4u);
            if (slot >= 0x1000u && slot < 0x40000000u && (slot & 3u) == 0u)
            {
                uint32_t job = *(volatile uint32_t *)slot;
                if (job >= 0x1000u && job < 0x40000000u && (job & 3u) == 0u)
                {
                    job_pprch = (int)*(volatile uint32_t *)(job + 0x324u);
                    job_mode  = (int)*(volatile uint32_t *)(job + 0x1C8u);
                    job_err   = *(volatile uint32_t *)(job + 0x1CCu);
                    raw_start = *(volatile uint32_t *)(job + (job_mode == 3 ? 0x180u : 8u));
                }
            }
        }
    }
    uint32_t rp_got, rp_exp, r1_got, r1_exp, rs_got, rs_exp, ol_got, ol_exp;
    r8_evflag_read(0x000297C4u, 0x0016B608u, &rp_got, &rp_exp);
    r8_evflag_read(0x0003C20Cu, 0x00181544u, &r1_got, &r1_exp);
    r8_evflag_read(0x0003C28Cu, 0x00181588u, &rs_got, &rs_exp);
    r8_evflag_read(0x0003C2D4u, 0x001815C8u, &ol_got, &ol_exp);
    uint32_t ol_en = *(volatile uint32_t *)0x000297F8u;
    uint32_t rs_en = *(volatile uint32_t *)0x000297FCu;
    uint32_t c5_cnt = (rs_got != 0xFFFFu) ? *(volatile uint32_t *)0xD24207F8u : 0u;
    snprintf(assert_msg, sizeof(assert_msg),
        "ASSERT: %s\n"
        "at %s:%d, %s:%x\n"
        "lv:%d mode:%d\n"
        "isp: comp=%x wait=%x miss=%x corr=%x vd=%d sd=%d dp=%d\n"
        "job: pprch=%d mode=%d err=%x raw=%x/%x moved=%d\n"
        "ml: card=%d ms ago busy=%d irqoff=%d us t=%d ms\n"
        "r8rp: rp=%x/%x r1=%x/%x rs=%x/%x ol=%x/%x en=%d/%d c5=%x\n\n",
        msg,
        file, line, get_current_task_name(), lr,
        lv, shooting_mode,
        isp_comp, isp_wait, isp_miss, corr_msk, (int)isp_vd, (int)sd_acc, (int)dp_flg,
        job_pprch, job_mode, job_err, (unsigned)raw_now, (unsigned)raw_start, raw_moved,
        get_ms_clock() - ml_fio_last_ms, ml_fio_busy, (int)sync_caches_max_us, get_ms_clock(),
        (unsigned)rp_got, (unsigned)rp_exp,
        (unsigned)r1_got, (unsigned)r1_exp,
        (unsigned)rs_got, (unsigned)rs_exp,
        (unsigned)ol_got, (unsigned)ol_exp,
        (int)ol_en, (int)rs_en, (unsigned)c5_cnt
    );
    {
        size_t used = strlen(assert_msg);
        if (used + 8 < sizeof(assert_msg))
            r8_diag_block(assert_msg + used, sizeof(assert_msg) - used);
    }
#elif defined(CONFIG_DIGIC_678X)
    // compiler warning on unused len
    snprintf(assert_msg, sizeof(assert_msg),
#else
    int len = snprintf(assert_msg, sizeof(assert_msg), 
#endif
#if !defined(CONFIG_R8)
        "ASSERT: %s\n"
        "at %s:%d, %s:%x\n"
        "lv:%d mode:%d\n\n", 
        msg, 
        file, line, get_current_task_name(), lr,
        lv, shooting_mode
    );
#endif
// SJE FIXME: assert handling is buggy on modern Digic.
// Disable some of it here and do quick hack output:
#ifdef CONFIG_DIGIC_678X
    uart_printf("[SJE] my_assert_msg: %s", assert_msg);
#else
    backtrace_getstr(assert_msg + len, sizeof(assert_msg) - len);
#endif
    request_crash_log(1);
}

#if defined(CONFIG_R8)
/* R8: Canon's debug_assert(LR, msg, file, line) (0xe086adf4) saves its four args in a
 * block and calls the handler at DRYOS_ASSERT_HANDLER (0x4004) with a pointer to it:
 * args[0] = LR, args[1] = msg, args[2] = file, args[3] = line.
 * The 3-arg assert (0xe086ae48) still calls the handler at 0x4000 as (msg, file, line). */
static int (*old_assert_handler)(int *) = 0;
static int (*old_assert_handler_3arg)(char*,char*,int) = 0;

static int my_assert_handler(int * args)
{
    assert_save_crash_log((char *) args[1], (char *) args[2], args[3], args[0]);
    return old_assert_handler(args);
}

static int my_assert_handler_3arg(char* msg, char* file, int line)
{
    assert_save_crash_log(msg, file, line, read_lr());
    return old_assert_handler_3arg(msg, file, line);
}
#else
static int (*old_assert_handler)(char*,char*,int,int) = 0;

static int my_assert_handler(char* msg, char* file, int line, int arg4)
{
    assert_save_crash_log(msg, file, line, read_lr());
    return old_assert_handler(msg, file, line, arg4);
}
#endif

void ml_assert_handler(char* msg, char* file, int line, const char* func)
{
    if (!assert_is_first(file, line)) return;
#if defined(CONFIG_R8)
    switch_stop = 1;
    asm volatile("dmb sy" ::: "memory");
    switch_stop_us = GET_DIGIC_TIMER();
#endif
    int len = snprintf(assert_msg, sizeof(assert_msg), 
        "ML ASSERT:\n%s\n"
        "at %s:%d (%s), task %s\n"
        "lv:%d mode:%d\n\n", 
        msg, 
        file, line, func, get_current_task_name(), 
        lv, shooting_mode
    );
// SJE FIXME: assert handling is buggy on modern Digic.
// Disable some of it here and do quick hack output:
#ifdef CONFIG_DIGIC_678X
    uart_printf("[SJE] ml_assert_msg: %s", assert_msg);
#endif
    backtrace_getstr(assert_msg + len, sizeof(assert_msg) - len);
    request_crash_log(2);
}

void ml_crash_message(char* msg)
{
    if (!assert_is_first(msg, 0)) return;
#if defined(CONFIG_R8)
    switch_stop = 1;
    asm volatile("dmb sy" ::: "memory");
    switch_stop_us = GET_DIGIC_TIMER();
#endif
    snprintf(assert_msg, sizeof(assert_msg), "%s", msg);
    request_crash_log(1);
}

#ifdef CONFIG_RPC
uint32_t is_cpu1_ready = 0;
static void cpu1_ready(void)
{
    is_cpu1_ready = 1;
}
#endif

/* called before Canon's init_task */
void boot_pre_init_task()
{
#if defined(CONFIG_HELLO_WORLD) || defined(CONFIG_DUMPER_BOOTFLAG)
    // don't hook
#else
    // normally, we create sems via INIT_FUNC macro,
    // but that happens via tasks, which is later than we need
    // for early MMU remapping.
    #if defined(CONFIG_RPC)
    RPC_sem = create_named_semaphore("RPC", SEM_CREATE_UNLOCKED);
    #endif
    #if defined(CONFIG_MMU_REMAP)
    if (mmu_init() < 0)
        DryosDebugMsg(0, 15, "ERROR doing mmu_init()");
    #endif
    // Install our task creation hooks
    qprint("[BOOT] installing task dispatch hook at "); qprintn((int)&task_dispatch_hook); qprint("\n");
    DryosDebugMsg(0, 15, "replacing task_dispatch_hook");
    task_dispatch_hook = my_task_dispatch_hook;
    #ifdef CONFIG_TSKMON
    tskmon_init();
    #endif
#endif
}

/* called right after Canon's init_task, while their initialization continues in background */
void boot_post_init_task(void)
{
#if defined(CONFIG_PLATFORM_POST_INIT)
    platform_post_init();
#endif
#if defined(CONFIG_CRASH_LOG)
    // decompile TH_assert to find out the location
    old_assert_handler = (void*)MEM(DRYOS_ASSERT_HANDLER);
    *(void**)(DRYOS_ASSERT_HANDLER) = (void*)my_assert_handler;
#if defined(CONFIG_R8)
    old_assert_handler_3arg = (void*)MEM(DRYOS_ASSERT_HANDLER_3ARG);
    *(void**)(DRYOS_ASSERT_HANDLER_3ARG) = (void*)my_assert_handler_3arg;
#endif
#endif // (CONFIG_CRASH_LOG)

    DebugMsg( DM_MAGIC, 3, "Magic Lantern (UNOFFICIAL R8) %s (%s)",
        build_version,
        build_id
    );

    DebugMsg( DM_MAGIC, 3, "Built on %s by %s",
        build_date,
        build_user
    );

// kitor: on D678 this gets executed before value
//        is updated with running fw version
#if defined(CONFIG_ADDITIONAL_VERSION)
    // Re-write the version string.
    // Don't use strcpy() so that this can be done
    // before strcpy() or memcpy() are located.
    extern char additional_version[];
    additional_version[0] = '-';
    additional_version[1] = 'm';
    additional_version[2] = 'l';
    additional_version[3] = '-';
    additional_version[4] = build_version[0];
    additional_version[5] = build_version[1];
    additional_version[6] = build_version[2];
    additional_version[7] = build_version[3];
    additional_version[8] = build_version[4];
    additional_version[9] = build_version[5];
    additional_version[10] = build_version[6];
    additional_version[11] = build_version[7];
    additional_version[12] = build_version[8];
    additional_version[13] = '\0';
#endif

#ifdef CONFIG_RPC
    // Get cpu1 to flag when it's fully active,
    // this proves SGI handlers are usable, so we can use request_RPC()
    task_create_ex(NULL, 0x10, 0x200, cpu1_ready, NULL, 1);
#endif

    #ifdef FEATURE_VRAM_RGBA
    while (!rgb_vram_preinit())
        msleep(100);
    #endif

    // wait for firmware to initialize
    while (!bmp_vram_raw())
        msleep(100);
    
    // wait for overriden gui_main_task (but use a timeout so it doesn't break if you disable that for debugging)
    for (int i = 0; i < 50; i++)
    {
        if (ml_gui_initialized)
            break;
        msleep(50);
    }
    msleep(50);
#ifdef CONFIG_R8
    /* Let Canon's sensor driver start first: its frame interrupt needs these two (1.5 s at most). */
    for (int w = 0; w < 15 && !(*(volatile uint32_t *)0x16038 && *(volatile uint32_t *)0x1603C); w++)
        msleep(100);
    msleep(500);
#endif
    task_create("ml_init", 0x1e, 0x4000, my_big_init_task, 0 );

    return;
}
