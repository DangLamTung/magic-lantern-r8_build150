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

// MMU remap / SGI handlers disabled for R8 1.5.0 bring-up: avoids pausing CPU1
// during boot while Canon ImgSche / SensorDriverState initializes.
// #define CONFIG_SGI_HANDLERS
// #define CONFIG_MMU_REMAP

#undef CONFIG_PROP_REQUEST_CHANGE
#undef CONFIG_AUTOBACKUP_ROM

#define FEATURE_SCREENSHOT

// RAW LiveView temporarily disabled while bringing up ML Menu / Global Draw /
// XPan / fsgui on real R8 1.5.0 hardware (see state-object.h CRASH00.LOG note).
// #define CONFIG_RAW_LIVEVIEW
#define FEATURE_PICSTYLE
