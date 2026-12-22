/**
 * Camera internals for EOS R8 1.4.0
 */

/** This camera has a DIGIC X chip */
#define CONFIG_DIGIC_X

/** has inter-core RPC (so far this has always been dependent on SGI, 0xc) */
#define CONFIG_RPC

/** Cam has MMU (by itself, does nothing, see CONFIG_MMU_REMAP) */
#define CONFIG_MMU

/** Digic 6 and up does not have bitmap font in ROM, try to load it from card **/
#define CONFIG_NO_BFNT

/** has LV: enables the PROP_LV_ACTION handler that sets `lv` (without it lv is always 0) **/
#define CONFIG_LIVEVIEW

/** R8 acutally has dedicated movie mode, this is temporal until we fix is_movie_mode() on R8, needed for mlv_lite */
#define CONFIG_NO_DEDICATED_MOVIE_MODE

/** state object hooks: LiveView vsync from SensorDriverState (wait_lv_frames etc.),
 *  see platform/R8.140/include/platform/state-object.h */
#define CONFIG_STATE_OBJECT_HOOKS

/** disable SRM for now
 * in current state SRM_AllocateMemoryResourceFor1stJob makes camera crash
 * even if just one buffer is requested.
 */
#define CONFIG_MEMORY_SRM_NOT_WORKING

#define CONFIG_MALLOC_STRUCT_V2

#define CONFIG_TASK_STRUCT_V2_SMP
#define CONFIG_TASK_ATTR_STRUCT_V5

/** RscMgr pools described by an IBus base (0xb, big): GetMemoryAddressOfMemoryChunk
 *  is implemented in exmem.c on top of GetIBusAddressOfMemoryChunk + src/ibus.h */
#define CONFIG_RSCMGR_IBUS

/** shoot_malloc_suite(0) joins the RscMgr pools listed in RSCMGR_POOLS (consts.h) */
#define CONFIG_RSCMGR_POOLS

/** EDMAC mem2mem via Engine::MemoryToMemoryEsub1, see src/edmac-memcpy-dx.c.
 *  (CONFIG_EDMAC_MEMCPY would build the DIGIC 4/5 src/edmac-memcpy.c instead) */
#define CONFIG_EDMAC_MEMCPY_DX

/** exmem_dram3_alloc(): DRAM Ch3 memory (IBus only) from free RscMgr WorkMem areas */
#define CONFIG_DRAM3_WORKMEM

/** LiveView raw is packed LSB-first (8 px in 7 u16 words), not like the classic
 *  struct raw_pixblock: see RAW_PB_A..H in src/raw.h */
#define CONFIG_RAW_LE14

/** MMU remap pool: one 64 kB page of remap space reserved in .bss (so the
 *  boot-time user_mem steal stays tiny and never trips MINIMUM_USER_MEM_LEFT),
 *  plus up to 32 more 64 kB pages taken on demand from Canon's AllocateMemory
 *  pool by mmu_reserve_pages_for_patches(). Open Gate (26-27 pages) together
 *  with gyroprb (4) needs 30-31 of the 33. 24 runtime L2 tables + 1 for the
 *  boot page = 25 distinct 1 MB ROM sections remappable at once. The per-call
 *  block is kept at 4 pages because R8's AllocateMemory pool fragments (a
 *  single ~710 kB request has been seen to fail where 4-page steps worked on
 *  R6). HEAP_RESERVE is what stays free for Canon; it is an estimate: camera
 *  crash logs show ~1.3 MB free with 65-77 patches in, and asserts at
 *  446-702 kB free. */
#define CONFIG_MMU_REMAP_PAGES            1
#define CONFIG_MMU_RUNTIME_PAGES          0
#define CONFIG_MMU_RUNTIME_PAGES_MAX      32
#define CONFIG_MMU_RUNTIME_L2_TABLES      24
#define CONFIG_MMU_RUNTIME_PAGES_PER_BLOCK 4
#define CONFIG_MMU_RUNTIME_HEAP_RESERVE   (768 * 1024)

/** Take the whole remap space (one 64 kB page + the 0x4900 L1 table + L2 tables
 *  = ~86 kB) from Canon's AllocateMemory pool at runtime instead of reserving it
 *  in .bss. On R8 1.5.0 an 86 kB .bss growth alone makes user_mem_len fall below
 *  MINIMUM_USER_MEM_LEFT (0x80010), and my_create_init_task() then spins in
 *  `fail: while(1)` - which is exactly the boot hang seen with CONFIG_MMU_REMAP.
 *  0x1C000 covers 1 boot page + 24 L2 tables + L1 with room to spare. */
#define CONFIG_MMU_RUNTIME_SPACE          0x1C000
