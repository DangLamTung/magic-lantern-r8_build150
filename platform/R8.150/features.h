#define FEATURE_VRAM_RGBA

#define CONFIG_COMPOSITOR_XCM
#define CONFIG_COMPOSITOR_DEDICATED_LAYER
#define CONFIG_COMPOSITOR_XCM_V2

// Don't Click Me menu looks to be intended as a place
// for devs to put custom code in debug.c run_test(),
// and allowing triggering from a menu context.
#define FEATURE_DONT_CLICK_ME

#define FEATURE_SHOW_SHUTTER_COUNT

// working but incomplete, some allocators don't report
// anything yet as they're faked / not yet found
#undef FEATURE_SHOW_FREE_MEMORY

#undef CONFIG_TSKMON
#undef FEATURE_SHOW_TASKS
#undef FEATURE_SHOW_CPU_USAGE
#undef FEATURE_SHOW_GUI_EVENTS

// enable global draw
#define FEATURE_GLOBAL_DRAW
#define FEATURE_CROPMARKS

// MMU remap with runtime pages (see internals.h CONFIG_MMU_RUNTIME_*).
// The boot-time remap pool is a single 64 kB page in .bss, so the user_mem
// steal stays tiny; extra pages come from Canon's AllocateMemory pool only
// while a feature asks for them (mmu_reserve_pages_for_patches()).
// CONFIG_SGI_HANDLERS is required: apply_patches() can only hand a patch to
// CPU1 through a real wake handler. Registration happens late, inside
// init_remap_mmu(), never during early boot.
// NOTE: never re-add CONFIG_MMU_EXTRA_SYS_MEM - moving sys_objs_start /
// sys_mem_start breaks Canon's pool layout on R8 1.5.0.
// BLOCKER (measured in QEMU): with these ON, boot hangs inside Canon's CPU1
// bring-up (pc0 spins at 0xE0276480) and no module ever loads. Root cause:
// src/sgi.c is compiled only for CONFIG_DIGIC_678X, but R8 defines
// CONFIG_DIGIC_X, so register_wake_handler()/the SGI sleep-wake pair is not
// actually implemented on R8 - apply_patches() then waits on a CPU1 handshake
// that never completes. Port sgi.c to DIGIC X (real GIC SGI, same as R6
// 1.9.0 which does define CONFIG_SGI_HANDLERS) before enabling these again.
// The runtime-page MMU code is ported and compiles; it stays inactive.
#define CONFIG_SGI_HANDLERS
#define CONFIG_MMU_REMAP

/* Property writes. Gated TWICE: this flag, and prop_write_allow[] in
 * property_whitelist.h (now enforced at the very top of prop_request_change()
 * for CONFIG_DIGIC_X before any length check/assert). Only the properties listed
 * there can be written; everything else is a silent no-op. */
#define CONFIG_PROP_REQUEST_CHANGE
#undef CONFIG_AUTOBACKUP_ROM

/* Keep autoexec.bin under 256 KB (0x40000): enabling all 10 overlay features
 * pushed autoexec.bin to 268-278 KB and blocked real R8 hardware on power-on
 * before R8DIAG.LOG was even written. Add features back one at a time while
 * monitoring autoexec.bin size. */
#define FEATURE_SCREENSHOT

// RAW LiveView (T4 port): mlv_lite links against raw_lv_*; the frame tick is
// still missing (T5), so recording is not expected to work until then.
#define CONFIG_RAW_LIVEVIEW
#define FEATURE_PICSTYLE
