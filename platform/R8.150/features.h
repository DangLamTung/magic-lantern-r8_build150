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
// Both flags are ON in this build.
//
// HISTORY / CORRECTION: an earlier comment here blamed the SGI boot hang on
// "src/sgi.c is compiled only for CONFIG_DIGIC_678X, but R8 defines
// CONFIG_DIGIC_X". That explanation is WRONG - src/internals-common.h derives
// CONFIG_DIGIC_678X from CONFIG_DIGIC_X, so the whole SGI + RPC stack really is
// compiled for R8. This was corrected in
// analysis/R8_OPENGATE_AND_DYNAMIC_MMU_PLAN.md ("CORRECTION (important)"); the
// comment above survived that correction and is now replaced by this one.
//
// What is actually known:
//  - A boot hang (pc0 spinning at 0xE0276480, no module loads, 0 asserts) was
//    once observed in QEMU with these flags plus runtime MMU pages. The real
//    cause has NOT been identified yet.
//  - CONFIG_MMU_RUNTIME_PAGES is 0 (internals.h), so only the single boot-time
//    remap page is in use; runtime pages are never allocated.
//  - The current build boots and loads modules with both flags ON. Do NOT raise
//    CONFIG_MMU_RUNTIME_PAGES without diagnosing that hang first.
#define CONFIG_SGI_HANDLERS
#define CONFIG_MMU_REMAP

/* Property writes ENABLED again, now that the boot blocker is gone.
 *
 * History: the power-on block appeared only in builds that ALSO registered
 * PROP_HANDLER(PROP_AFMA) for 0x80040027 (an id outside Canon's normal property
 * set for this body). AFMA no longer touches the property system at all - it
 * calls GUI_SetAFMicroAdjustment() @0xE0826776 directly - so property_list[]
 * is back to stock and the registration hazard is removed.
 *
 * Safety rules for this port (keep them):
 *  - is_prop_allowed() is checked FIRST in prop_request_change(), before any
 *    prop_get_prop_len()/assert, so non-whitelisted writes are silent no-ops
 *    and can never stall Canon at boot.
 *  - prop_request_change_wait() returns immediately for non-whitelisted props,
 *    so no boot-time timeouts.
 *  - prop_write_allow[] stays minimal; add ONE property at a time and verify
 *    the read-back on hardware (ogprobe -> "Prop write test"). */
#define CONFIG_PROP_REQUEST_CHANGE
#undef CONFIG_AUTOBACKUP_ROM

/* Overlay pack stays OFF for now, but NOT because of any autoexec.bin size
 * limit: the R8 1.5.0 bootloader was disassembled (0xE0005EB4) and it loads
 * /AUTOEXEC.bin at 0x40800000 with a max size of 0x0F800000 (248 MiB), then
 * jumps to the cached alias 0x00800000 - there is no 256 KB cap.
 * The power-on block came from the AFMA / PROP_REQUEST_CHANGE content
 * (see the #undef CONFIG_PROP_REQUEST_CHANGE above), not from file size.
 * Re-add overlays one at a time and watch for boot regressions. */
/* Exposure override / display gain stay OFF on R8 1.5.0:
 *  - FEATURE_LV_DISPLAY_GAIN calls digic_iso_boost() -> EngDrvOutLV(0xC0F0E0F8),
 *    which is a DIGIC 4 register that does not exist on DIGIC X.
 *  - FEATURE_EXPO_OVERRIDE disables the #ifndef FEATURE_EXPO_OVERRIDE fix in
 *    src/lens.c (which keeps MLV EXPO ISO/shutter metadata non-zero) and relies
 *    on unverified CONTROL_BV offset (LVAE_STRUCT+0x28 vs +0x40). */
#undef FEATURE_LV_DISPLAY_GAIN
#undef FEATURE_EXPO_OVERRIDE
#undef FEATURE_EXPO_LOCK

/* ML intervalometer core (src/shoot.c: get_interval_count/time, set_interval_time).
 * Required by the silent, lua, adv_int and ettr modules. */
#define FEATURE_INTERVALOMETER

#define FEATURE_SCREENSHOT

/* Vectorscope + Histogram: histogram.c provides hist_build()/hist_draw()
 * which vectorscope.c and zebra.c use, so the two flags must be enabled
 * together (FEATURE_HISTOGRAM alone needs vectorscope_draw()).
 * Both are read-only LiveView analysis: no property writes, no new tasks. */
#define FEATURE_HISTOGRAM
#define FEATURE_RAW_HISTOGRAM
#define FEATURE_VECTORSCOPE
#define FEATURE_WAVEFORM

// RAW LiveView (T4 port): mlv_lite links against raw_lv_*; the frame tick is
// still missing (T5), so recording is not expected to work until then.
#define CONFIG_RAW_LIVEVIEW
#define FEATURE_PICSTYLE
