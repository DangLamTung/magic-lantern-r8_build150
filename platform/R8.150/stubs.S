/** \file
 * Entry points into the firmware image.
 *
 * These are the functions that we can call from our tasks
 * in the Canon 1.5.0 firmware for the EOS R8
 *
 */
/*
 * Copyright (C) 2022 Magic Lantern Team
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

#include <stub.h>

/* All functions are Thumb. */


/** Startup **/
NSTUB(MAIN_FIRMWARE_ADDR,  firmware_entry)                  // also known as 2nd stage loader, boot2 or DryOS loader
THUMB_FN(0xe08693c8,  dcache_clean)                         // call from firmware_entry(); in assembly: loop with MCR p15 c7,c10,1; DSB
THUMB_FN(0xe01537bc,  dcache_clean_multicore)
THUMB_FN(0xe086949c,  icache_invalidate)                    // call from firmware_entry(); in assembly: loop with MCR p15 c7,c5,1; c7,c1,6; c7,c1,0; ISB
THUMB_FN(0xe01000f0,  cstart)                               // call from firmware_entry(); calls bzero32 and create_init_task(..., init_task, ...)
THUMB_FN(0xe086c6c0,  bzero32)                              // call from cstart(); zeros out a data structure
THUMB_FN(0xe02b7864,  create_init_task)                     // call from cstart() only on core0; low-level DryOS initialization
THUMB_FN(0xe0100222,  init_task)                            // 2nd param to create_init_task(); xrefs strings like USER_MEM size checking, dmSetup, termDriverInit...

/** Startup - Digic X specials **/
THUMB_FN(0xe0005bd8,  fixup_boot_memory)                    // called from 1st stage loader, just before decision where to jump next.

/** Tasks **/
DATA_PTR(    0x1010,  current_interrupt)                    // verified at 0xe02f5bbc (0x1000 + 0x10) with "TASK Name:Interrupt"
DATA_PTR(    0x1028,  current_task)                         // verified in get_current_task_id (0xe04bf7f2): 0x1000 + 0x28
DATA_PTR(    0x4484,  task_max)                             // verified at 0xe04bf820 / 0xe02b7bf8 (SysConfig struct)
THUMB_FN(0xe084c406,  msleep)                               // argument is always multiple of 10
THUMB_FN(0xe086bf26,  task_create)                          // used to start TaskMain, GuiMainTask etc
THUMB_FN(0xe086c198,  task_create_ex)                       /* as task_create, but allows selecting CPU for task*/
THUMB_FN(0xe04bf440,  create_task_internal)                 // (entry, arg, stack_ptr, stack_size, prio, flags=0, name)
THUMB_FN(0xe04bf56a,  start_task_internal)                  // (task_id)

/** File I/O **/
THUMB_FN(0xe08524f8, _FIO_OpenFile)                         // Storage::Storage.c Open
THUMB_FN(0xe08526b0, _FIO_CreateFile)                       // Storage::Storage.c Create
THUMB_FN(0xe08529ae, _FIO_RemoveFile)                       // Storage::Storage.c Remove
THUMB_FN(0xe0852a60, _FIO_ReadFile)                         // Storage::Storage.c Read
THUMB_FN(0xe0852e4e,  FIO_SeekSkipFile)                     // Storage::Storage.c Search
THUMB_FN(0xe0852f14, _FIO_WriteFile)                        // Storage::Storage.c Write
THUMB_FN(0xe08530b8,  FIO_WriteFileIBus)                    // Storage::Storage.c "WriteIBus" (fd, u64 ibus, size); rejects CPU addresses
THUMB_FN(0xe0852d40,  FIO_ReadFileIBus)                     // Storage::Storage.c "ReadIBus"  (fd, u64 ibus, size)
THUMB_FN(0xe0853a6e,  FIO_CloseFile)                        // Storage::Storage.c Close
THUMB_FN(0xe0853d20, _FIO_GetFileSize64)                    // Storage::Storage.c AcqSize
THUMB_FN(0xe0854826, _FIO_RenameFile)                       // Storage::Storage.c Rename
THUMB_FN(0xe0854cfe, _FIO_CreateDirectory)                  // Storage::Storage.c CreateDir
THUMB_FN(0xe0854ef2,  FIO_Flush)                            // Storage::Storage.c Flush
THUMB_FN(0xe085521c, _FIO_FindFirstEx)                      // Storage::Storage.c FirstEnt
THUMB_FN(0xe085532e,  FIO_FindNextEx)                       // Storage::Storage.c NextEnt
THUMB_FN(0xe08553ee,  FIO_FindClose)                        // Storage::Storage.c CloseEnt

/** Debug messages **/
THUMB_FN(0xe086a8d8,  DryosDebugMsg)                        // Easy to catch in init task: "InitializeIntercom", "CreateSequencer"

/** Eventprocs (call by name) **/
THUMB_FN(0xe08588a4, call);

/** GUI timers **/
THUMB_FN(0xe0a29ac8,  SetHPTimerAfterNow)                   // System::HPTimer.c
THUMB_FN(0xe0a29b5a,  SetHPTimerNextTick)                   // System::HPTimer.c; next function; same "worker" as SetHPTimerAfterNow()
THUMB_FN(0xe085157c,  SetTimerAfter)                        // SystemIF::Timer1m.c
THUMB_FN(0xe0851636,  CancelTimer)                          // CancelRefreshTimer, CancelPlayTimer

/** Interrupts **/
THUMB_FN(0xe016f554,  send_software_interrupt)              // int 10 is used by DryOS to sleep/wake cpu1

/* RPC: RAM code (module at 0xdffc5000). */
THUMB_FN(0xdffc750e, _request_RPC)                          // (func, arg) -> 0 ok / -1 timeout; wraps irq-off
THUMB_FN(0xdffc752e, clear_RPC_request)                     // () -> 0; wraps irq-off

// MMU related, required by CONFIG_MMU features
THUMB_FN(0xe084c63e, change_mmu_tables)                     // Updates TTBRs and does TLB maintenance

// slightly MMU related, used by CONFIG_MMU_REMAP
THUMB_FN(0xe086be34, memcpy_dryos)                          // Thumb bx pc veneer -> unaligned-safe ARM memcpy (0xe086be38)

/** Memory allocation **/
THUMB_FN(0xe08699d4, _AllocateMemory)                       // NG AllocateMemory
THUMB_FN(0xe0869b9a, _FreeMemory)                           // uses the same heap
THUMB_FN(0xe086985e,  GetMemoryInformation)                 // called from _AllocateMemory()
THUMB_FN(0xe0869832,  GetSizeOfMaxRegion)                   // called from _AllocateMemory()
THUMB_FN(0xe086b94c, _alloc_dma_memory)                     // allocates 64 bytes more, aligns at 32 and sets the uncacheable bit
THUMB_FN(0xe086b952, _free_dma_memory)                      // paired with the above; clears the uncacheable bit and frees the raw pointer
THUMB_FN(0xe055e5c0, _malloc)                               // Just before conditional uart_printf("can't malloc")
THUMB_FN(0xe055e5f8, _free)                                 // After malloc() in ROM

/** Memory info **/
THUMB_FN(0xe01232ce,  res_memshow)                          // DIGIC X replacement of smemShowFix()
THUMB_FN(0xe0358824,  memmap_info)                          // Exception vector, DRYOS system memory etc
THUMB_FN(0xe03658c0,  malloc_info)                          // Malloc Information
THUMB_FN(0xe0365958,  sysmem_info)                          // System Memory Information

/** Misc **/
THUMB_FN(0xe086c53c,  uart_printf)                          // in init task, prints "%s READY\n"
THUMB_FN(0xe0120526,  vsnprintf)                            // called by LogFile_printf (0xe012107a -> bl 0xe0120526)

THUMB_FN(0xe0a7e6ec,  dump_to_file)

/** Tasks **/
DATA_PTR(    0x44c4,  task_dispatch_hook)
THUMB_FN(0xe011a4ac,  task_trampoline)
THUMB_FN(0xe04ffa50, _get_task_info_by_id)                  // via extask

/** Recursive locks **/
THUMB_FN(0xe086b884,  CreateRecursiveLock)                  // SystemIF::KerMisc.c (1.5.0: matched via debug string @0xE086B8C0)
THUMB_FN(0xe083ec78,  AcquireRecursiveLock)                 // SystemIF::KerRLock.c
THUMB_FN(0xe083ed62,  ReleaseRecursiveLock)                 // SystemIF::KerRLock.c

/** Semaphores **/
THUMB_FN(0xe086c2e8,  create_named_semaphore)               // SystemIF::KerSem.c
THUMB_FN(0xe086c496,  give_semaphore)                       // SystemIF::KerSem.c
THUMB_FN(0xe086c40c,  take_semaphore)                       // SystemIF::KerSem.c
THUMB_FN(0xe086c3d4,  take_semaphore_now)

/** GUI **/
DATA_PTR(    0x4ED8,  gui_main_struct)                      // via string "QueueClearFlg Clear"
DATA_PTR(   0x189C4,  gui_task_list)                        // via WINSYS_CreateController()
THUMB_FN(0xe04746a6,  gui_main_task)                        // via task_create("GuiMainTask"...
THUMB_FN(0xe0474644,  gui_enqueue_message)
THUMB_FN(0xe04745e0,  putBackMessageEvent)
THUMB_FN(0xe06017b6,  gui_massive_event_loop)               // various "GUICMD_"* strings
THUMB_FN(0xe08283e2,  SetGUIRequestMode)                    // by debug message. New style (RP+)
// gui_init_end and GUI_Control DNE. Implemented via function_overrides.

/** Dialog API **/
THUMB_FN(0xe082d720,  dialog_redraw)                        // via WindowSystem::Dialog.c line 0x29b
THUMB_FN(0xe0821560,  dialog_set_property_str)              // call with "RF-TEST" as 3rd arg

/** GUI timers **/
THUMB_FN(0xe0b1c672,  StartDateTimer)                       // by debug message
THUMB_FN(0xe0b1c702,  CancelDateTimer)                      // by debug message

/** Queue **/
THUMB_FN(0xe083f340,  msg_queue_create)                     // SystemIF::KerQueue.c
THUMB_FN(0xe083f420,  msg_queue_receive)                    // SystemIF::KerQueue.c
THUMB_FN(0xe083f5ae,  msg_queue_post)                       // SystemIF::KerQueue.c
THUMB_FN(0xe083f5ec,  msg_queue_count)                      // via string "warning! QueueLength"

/** Memory **/
THUMB_FN(0xe0a37a80,  AllocateMemoryResource)               // System::RscWrap.c slot 0
THUMB_FN(0xe0a37ab2,  AllocateContinuousMemoryResource)     // System::RscWrap.c slot 1
THUMB_FN(0xe0a37ae4,  FreeMemoryResource)                   // System::RscWrap.c slot 2
THUMB_FN(0xe084a678,  GetFirstChunkFromSuite)
THUMB_FN(0xe084af5e,  GetNextMemoryChunk)
THUMB_FN(0xe084a3ee, _GetMemoryAddressOfMemoryChunk)
THUMB_FN(0xe084a43e,  GetIBusAddressOfMemoryChunk)
THUMB_FN(0xe084a048,  CreateMemoryChunk)
THUMB_FN(0xe084a5e8,  AddMemoryChunk)
THUMB_FN(0xe084ab20,  CreateMemorySuite)
THUMB_FN(0xe084a844,  DeleteMemorySuite)
THUMB_FN(0xe084c6fe,  WorkMem_Alloc)                        // (area id, cbr(ctx, handle), ctx), async; table 0xe0f3d218
THUMB_FN(0xe084c75c,  WorkMem_Free)                         // (handle, cbr(ctx), ctx), async

/** Uncategorized **/
DATA_PTR(       0x0,  sd_device)
THUMB_FN(0xe0bb705c,  _LoadCalendarFromRTC)                 // Used in SetStartMovieRecDate();
THUMB_FN(0xe03f76c0,  ErrForCamera_handler)                 // via debug msg: "DlgErrForCamera.c TERMINATE_WINSYS"

/** Per-frame results (ImgResultBook) **/
THUMB_FN(0xe08518a2, img_result_can_read)                   // (kind) -> 1 once something was published
THUMB_FN(0xe07dade8, img_result_ae_frame)                   // (0 = latest) -> AE frame result, kind 0x11; used by lvae_GetExposure
THUMB_FN(0xe07da91a, img_result_wb_gain)                    // (0 = latest) -> u32 R, G1, G2, B, kind 0x16; RESULTBOOK_COLOR_WBGAIN

/** Properties **/
THUMB_FN(0xe085b500, _prop_cleanup)
THUMB_FN(0xe085af08,  prop_register_slave)
THUMB_FN(0xe085afde, _prop_request_change)

/** General FEATURE_VRAM_RGBA stubs **/
DATA_PTR(   0x18b30, winsys_sem);
DATA_PTR(   0x18af8, _rgb_vram_info);
THUMB_FN(0xe01ac2c8, XimrExe);

/** Things needed for CONFIG_COMPOSITOR_XCM **/
THUMB_FN(0xe01877c4, XCM_GetSourceSurface)                  // by debug message
DATA_PTR(  0x145950, _pXCM);

/** For CONFIG_COMPOSITOR_DEDICATED_LAYER: XCM_V2 API **/
THUMB_FN(0xe0187562, XCM_SetSourceSurface)                  // "XCM_SetSourceSurface layerIndex = %d"
THUMB_FN(0xe01877fc, XCM_SetSourceArea)                     // "XCM_SetSourceArea layerIndex = %d"
THUMB_FN(0xe018784e, XCM_SetLayerOffset)                    // "XCM_SetLayerOffset layerIndex = %d"
THUMB_FN(0xe0259f24, XOC_SetLayerEnable)                    // VMIX wrapper -> XOC_SetLayerEnable 0xe01a818e
DATA_PTR(   0x18b44, display_refresh_needed)

/** Wrong on purpose **/
DATA_PTR(       0x0,  LCD_Palette)

/** App handlers **/
THUMB_FN(0xe0808326,  PlayMain_handler)                     // via debug string "PlayMain_StartPlayMain"
THUMB_FN(0xe09e1d4e,  ShootOlcApp_handler)                  // via debug string "StartShootOlcApp PushPalette(%d)"
THUMB_FN(0xe064a638,  LiveViewApp_handler)                  // via debug string "StartLiveViewApp"
THUMB_FN(0xe9999999,  PlayMovieGuideApp_handler)            // PlayMovieGuideApp DNE on R8

DATA_PTR(   0x1e8e8,  LiveViewApp_dialog)                   // verified in StartLiveViewAFFrameButtonApp (0xe065e976): [0x1e8e4 + 4]

/**
 * EDMAC mem2mem (CONFIG_EDMAC_MEMCPY_DX, src/edmac-memcpy-dx.c)
 * Engine::MemoryToMemoryEsub1.c.
 */
THUMB_FN(0xe0dd1158, MemToMemE1_SetupEDMAC)
THUMB_FN(0xe0dd1276, MemToMemE1_Term)
THUMB_FN(0xe0dd1296, MemToMemE1_RegisterCBR)
THUMB_FN(0xe0dd12a0, MemToMemE1_ResetCBR)
THUMB_FN(0xe0dd12ac, MemToMemE1_Start)
THUMB_FN(0xe0dd12c6, MemToMemE1_Stop)
THUMB_FN(0xe0dd1390, MemToMemE1_SetAddress)
THUMB_FN(0xe0dd13c0, MemToMemE1_SetSize)

/** Engine::PwrMng.c **/
THUMB_FN(0xe0b0a546, PwrMng_WakeSubChips)
THUMB_FN(0xe0b0a578, PwrMng_SuspendSubChips)

/** ERMGR resource locks **/
THUMB_FN(0xe085962a, ErscCreateLockEntry)
THUMB_FN(0xe0859816, ErscLockResources)
THUMB_FN(0xe08598e2, ErscUnLockResources)
