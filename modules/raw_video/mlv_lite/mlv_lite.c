/**
 * RAW recording. Similar to lv_rec, with some different internals:
 * 
 * - buffering strategy:
 *      - group the frames in contiguous chunks, up to 32MB, to maximize writing speed
 *        (speed profile depends on buffer size: http://www.magiclantern.fm/forum/index.php?topic=5471 )
 *      - always write if there's something to write, even if that means using a small buffer
 *        (this minimizes idle time for the writing task, keeps memory free in the startup phase,
 *        and has no impact on the sustained write speeds
 *      - always choose the largest unused chunk => this maximizes the sustained writing speed 
 *        (small chunks will only be used in extreme situations, to squeeze the last few frames)
 *      - use any memory chunks that can contain at least one video frame
 *        (they will only be used when recording is about to stop, so no negative impact in sustained write speed)
 * 
 * - edmac_copy_rectangle: we can crop the image and trim the black borders!
 * - edmac operation done outside the LV task (in background, synchronized)
 * - on buffer overflow, it stops or skips frames (user-selected)
 * - using generic raw routines, no hardcoded stuff (should be easier to port)
 * - only for RAW in a single file (do one thing and do it well)
 * - goal #1: 1920x1080 on 1000x cards (achieved and exceeded, reports say 1920x1280 continuous!)
 * - goal #2: maximize number of frames for any given resolution + buffer + card speed configuration
 *   (see buffering strategy; I believe it's close to optimal, though I have no idea how to write a mathematical proof for it)
 */

/*
 * Copyright (C) 2013 Magic Lantern Team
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

#define __MLV_LITE_C__

#include <module.h>
#include <dryos.h>
#include <property.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <math.h>
#include <cropmarks.h>
#include <screenshot.h>
#include "../../lv_rec/lv_rec.h"
#include "edmac.h"
#include "edmac-memcpy.h"
#include "../../file_man/file_man.h"
#include "patch.h"
#include "lvinfo.h"
#include "beep.h"
#include "craw_crx.h"
#include "f4k.h"
#include "crm_rec.h"
#include "r8_audio.h"
#include "crx_size.h"
#include "crx_status.h"
#include "raw.h"
#include "zebra.h"
#include "focus.h"
#include "lens.h"
#include "focus.h"
#include "fps.h"
#include "../mlv_rec/mlv.h"
#include "../mlv_rec/mlv_rec_interface.h"
#include "../../trace/trace.h"
#include "powersave.h"
#include "shoot.h"
#include "fileprefix.h"
#include "timer.h"
#include "ml-cbr.h"
#include "../../silent/lossless.h"
#include "ml-cbr.h"

THREAD_ROLE(RawRecTask);            /* our raw recording task */
THREAD_ROLE(ShootTask);             /* polling CBR */

static GUARDED_BY(GuiMainTask) int show_graph = 0;
static GUARDED_BY(GuiMainTask) int show_edmac = 0;

/* from mlv_play module */
extern WEAK_FUNC(ret_0) void mlv_play_file(char *filename);

/* DIGIC X core (exmem.c, edmac-memcpy-dx.c, Canon stubs): DRAM Ch3 slots.
 * Missing on other cameras: exmem_dram3_alloc() then returns NULL and
 * mlv_lite works as before. */
extern WEAK_FUNC(ret_0) int exmem_dram3_available(void);
extern WEAK_FUNC(ret_0) const struct dram3_mem *exmem_dram3_alloc(void);
extern WEAK_FUNC(ret_0) void exmem_dram3_free(void);
extern WEAK_FUNC(ret_0) uint32_t exmem_dram3_read32(uint64_t ibus);
extern WEAK_FUNC(ret_0) void exmem_dram3_write32(uint64_t ibus, uint32_t value);
extern WEAK_FUNC(ret_0) uint64_t exmem_cpu_to_ibus(const void *cpu);
extern WEAK_FUNC(ret_0) int edmac_copy_rectangle_ibus(uint64_t dst, uint64_t src,
                                                      int src_width, int src_x, int src_y,
                                                      int dst_width, int dst_x, int dst_y,
                                                      int w, int h);
extern WEAK_FUNC(ret_0) const char * edmac_memcpy_dx_error();
extern WEAK_FUNC(ret_0) uint32_t task_create_own_stack(const char *name, uint32_t prio, uint32_t stack_size,
                                                       void *entry, void *arg, void **stack_mem);
extern WEAK_FUNC(ret_0) int FIO_WriteFileIBus(FILE *stream, uint64_t ibus, size_t count);

/* camera-specific tricks */
static int cam_eos_m = 0;
static int cam_5d2 = 0;
static int cam_50d = 0;
static int cam_500d = 0;
static int cam_550d = 0;
static int cam_6d = 0;
static int cam_600d = 0;
static int cam_650d = 0;
static int cam_7d = 0;
static int cam_7d2 = 0;
static int cam_70d = 0;
static int cam_700d = 0;
static int cam_60d = 0;
static int cam_100d = 0;
static int cam_1100d = 0;

static int crx_supported = 0;       /* Canon CRX encoder, see craw_crx.h */
static int audio_supported = 0;     /* sound in the MLV, see r8_audio.h */

static int cam_5d3 = 0;
static int cam_5d3_113 = 0;
static int cam_5d3_123 = 0;

/**
 * resolution (in pixels) should be multiple of 16 horizontally (see http://www.magiclantern.fm/forum/index.php?topic=5839.0)
 * furthermore, resolution (in bytes) should be multiple of 8 in order to use the fastest EDMAC flags ( http://magiclantern.wikia.com/wiki/Register_Map#EDMAC ),
 * which copy 16 bytes at a time, but only check for overflows every 8 bytes (can be verified experimentally)
 * => if my math is not broken, this traslates to resolution being multiple of 32 pixels horizontally
 * use roughly 10% increments
 **/

static const int resolution_presets_x[] = {  640,  960,  1280,  1600,  1920,  2240,  2560,  2880,  3072,  3520,  4096,  5796,  6200,
                                             3840, 6016 };
/* 3840 (4K) and 6016 (full sensor on R8) are appended, so the meaning of saved cfg indices does not change */
#define  RESOLUTION_CHOICES_X CHOICES("640","960","1280","1600","1920","2240","2560","2880","3072","3520","4096","5796","6200","3840","6016")

static const int aspect_ratio_presets_num[]      = {   5,    4,    3,       8,      25,     239,     235,      22,    2,     185,     16,    5,    3,    4,    12,    1175,    1,    1 };
static const int aspect_ratio_presets_den[]      = {   1,    1,    1,       3,      10,     100,     100,      10,    1,     100,      9,    3,    2,    3,    10,    1000,    1,    2 };
static const char * aspect_ratio_choices[] =       {"5:1","4:1","3:1","2.67:1","2.50:1","2.39:1","2.35:1","2.20:1","2:1","1.85:1", "16:9","5:3","3:2","4:3","1.2:1","1.175:1","1:1","1:2"};

/* config variables */

CONFIG_INT("raw.video.enabled", raw_video_enabled, 0);


/* --- MLV tail repair -----------------------------------------------------
 * A clip that loses power mid-write leaves a trailing VIDF whose blockSize runs past
 * EOF (M14-1241.MLV: last VIDF claims 1,288,256 B with less than that left in the file),
 * and every decoder then reports a broken last frame. At clip start we record the file
 * name; on the next module load we look at that file and, if the last block overruns,
 * retype it to "NULL" with the size that is actually present so decoders skip it.
 * Only the 8-byte block header is rewritten, never the payload. */
static void mlv_tail_repair(void)
{
    char path[64];
    char name[64];
    uint32_t fsz = 0;
    FILE *lf, *f;
    int n;

    lf = FIO_OpenFile("ML/LOGS/LAST_MLV.TXT", O_RDONLY);
    if (!lf) return;
    n = FIO_ReadFile(lf, name, sizeof(name) - 1);
    FIO_CloseFile(lf);
    if (n <= 0) return;
    name[n] = '\0';
    for (n = 0; n < (int)sizeof(name) && name[n]; n++)
        if (name[n] == '\r' || name[n] == '\n') { name[n] = '\0'; break; }
    snprintf(path, sizeof(path), "DCIM/100CANON/%s", name);
    if (FIO_GetFileSize(path, &fsz) != 0 || fsz < 60u) return;

    f = FIO_OpenFile(path, O_RDWR);
    if (!f) return;
    {
        uint64_t pos = 52u, last = 0;
        int overrun = 0;
        for (int guard = 0; guard < 100000; guard++)
        {
            uint8_t hdr[8];
            uint32_t sz;
            if (pos + 8u > fsz) break;
            if (FIO_SeekSkipFile(f, (int64_t)pos, SEEK_SET) < 0) break;
            if (FIO_ReadFile(f, hdr, 8) != 8) break;
            /* MLV block header is 4-byte TYPE followed by 4-byte SIZE (mlv_hdr_t), not the
             * other way round - reading size first made the very first block look broken. */
            sz = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) |
                 ((uint32_t)hdr[7] << 24);
            if (sz < 8u) break;
            if (pos + sz > fsz) { overrun = 1; last = pos; break; }
            last = pos;
            pos += sz;
        }
        if (overrun)
        {
            uint8_t fix[8];
            uint32_t remain = (uint32_t)(fsz - last);
            char msg[96];
            memcpy(fix, "NULL", 4);
            memcpy(fix + 4, &remain, 4);
            if (FIO_SeekSkipFile(f, (int64_t)last, SEEK_SET) >= 0)
                FIO_WriteFile(f, fix, 8);
            snprintf(msg, sizeof(msg), "REPAIR: %s last block trimmed to %d B (was past EOF)\n",
                     name, (int)remain);
            {
                FILE *rf = FIO_CreateFile("ML/LOGS/MLV_REPAIR.LOG");
                if (rf) { FIO_WriteFile(rf, msg, strlen(msg)); FIO_CloseFile(rf); }
            }
        }
    }
    FIO_CloseFile(f);
}

/* Recording post-mortem: why did a clip end / get no frames? Filled in by the
 * paths below and added to ML/LOGS/RAWREC.LOG after REC stops (never while
 * LiveView is streaming - SD writes then starve Canon's INT-10h). */
static volatile int dbg_vsync_calls;
static volatile int dbg_frames_queued;
/* Frames actually written in this clip, accumulated ACROSS chunks. It cannot be
 * chunk_frame_count[]: finish_chunk() zeroes that one (line ~3553) before the
 * post-mortem reads it, which is why a healthy 301-frame clip reported
 * "written_frames=0" and a bogus "RAW: 0 frames saved" box. */
static volatile int dbg_frames_written;
static volatile int dbg_writes;         /* FIO calls for frame data */
static volatile int dbg_reason_set;
static const char * volatile dbg_reason_txt = "none (loop ended normally)";
#define DBG_REASON(t) do { if (!dbg_reason_set) { dbg_reason_set = 1; dbg_reason_txt = (t); } } while (0)

#define CARD_COUNT 2
static int is_card_spanning_possible = 0;
static CONFIG_INT("raw.card_spanning", card_spanning, 0);

static CONFIG_INT("raw.res_x", resolution_index_x, 4);
static CONFIG_INT("raw.res_x_fine", res_x_fine, 0);
/* MAX AREA: ignore the preset/aspect pair and use the biggest window the current
 * video mode allows (res_x = max_res_x, aspect picked so res_y hits max_res_y).
 * That is what makes "switch the camera to 4K and hit record" work without
 * editing two numbers: the limits come from Canon's own raw_capture_info. */
static CONFIG_INT("raw.max_area", max_area_mode, 0);
static CONFIG_INT("raw.aspect.ratio", aspect_ratio_index, 10);

/* CRX: one of the fixed sizes in crx_size.h, instead of the settings above */
static CONFIG_INT("raw.crx_size", crx_size_index, CRX_SIZE_4K_FULL);
#define FULL_4K (OUTPUT_CRX && crx_size_index == CRX_SIZE_4K_FULL)      /* selected; see full_4k */

static CONFIG_INT("raw.write.speed", measured_write_speed, 0);
static int measured_write_speeds[CARD_COUNT] = {0};
static int measured_compression_ratio = 0;

static CONFIG_INT("raw.pre-record", pre_record, 0);
static int pre_record_triggered = 0;    /* becomes 1 once you press REC twice */
static int pre_record_num_frames = 0;   /* how many frames we should pre-record */
static int pre_record_first_frame = 0;  /* first frame index from pre-recording buffer */

static CONFIG_INT("raw.rec-trigger", rec_trigger, 0);
#define REC_TRIGGER_HALFSHUTTER_START_STOP 1
#define REC_TRIGGER_HALFSHUTTER_HOLD 2
#define REC_TRIGGER_HALFSHUTTER_PRE_ONLY 3

static CONFIG_INT("raw.dolly", dolly_mode, 0);
#define FRAMING_CENTER (dolly_mode == 0)
#define FRAMING_PANNING (dolly_mode == 1)

static CONFIG_INT("raw.preview", preview_mode, 0);
#define PREVIEW_AUTO   (preview_mode == 0)
#define PREVIEW_CANON  (preview_mode == 1)
#define PREVIEW_ML     (preview_mode == 2)
#define PREVIEW_HACKED (preview_mode == 3)

static CONFIG_INT("raw.warm.up", warm_up, 0);
static CONFIG_INT("raw.use.srm.memory", use_srm_memory, 1);
static CONFIG_INT("raw.use.dram3.memory", use_dram3_memory, 1);
static CONFIG_INT("raw.small.hacks", small_hacks, 1);

static CONFIG_INT("raw.h264.proxy", h264_proxy_menu, 0);
static CONFIG_INT("raw.sync_beep", sync_beep, 1);
static CONFIG_INT("raw.audio", mlv_audio, 0);

static CONFIG_INT("raw.output_format", output_format, 3);
/* mirror of Canon's "Standby: Low res." movie setting */
static CONFIG_INT("raw.standby_low_res", standby_low_res, 1);
static CONFIG_INT("raw.crx_status_lcd", crx_status_lcd, 1);
#define OUTPUT_14BIT_NATIVE 0
#define OUTPUT_12BIT_UNCOMPRESSED 1
#define OUTPUT_10BIT_UNCOMPRESSED 2
#define OUTPUT_14BIT_LOSSLESS 3
#define OUTPUT_12BIT_LOSSLESS 4
#define OUTPUT_AUTO_BIT_LOSSLESS 5
#define OUTPUT_14BIT_CRX 6
#define OUTPUT_12BIT_CRX 7
#define OUTPUT_10BIT_CRX 8
#define OUTPUT_12BIT_CRAW 9
#define OUTPUT_12BIT_CRM 10

/* LJ92: ML's lossless JPEG, not ported to DIGIC X */
#define OUTPUT_COMPRESSION (output_format > 2 && output_format < 6)

/* CRX: Canon's CR3 encoder (EOS R8), lossless or lossy (C-RAW), see craw_crx.h. The sensor data is
 * really packed with 14, 12 or 10 bits, like the uncompressed formats. */
#define OUTPUT_CRX         (output_format >= 6)
#define OUTPUT_CRAW        (output_format == OUTPUT_12BIT_CRAW || OUTPUT_CRM)

/* C-RAW in a .CRM file (Cinema RAW Light) instead of an MLV, see crm_rec.h */
#define OUTPUT_CRM         (output_format == OUTPUT_12BIT_CRM)

/* frames have different sizes: slots are resized after compression */
#define OUTPUT_VARSIZE     (output_format > 2)
/* container BPP (variable for uncompressed and CRX, always 14 for lossless JPEG) */
static const int bpp_container[] = { 14, 12, 10, 14, 14, 14, 14, 12, 10, 12, 12 };

/* "fake" lower bit depths using digital gain (for lossless JPEG) */
//static const int bpp_digi_gain[] = { 14, 14, 14, 14, 12, 11, 10,  9,  8 };

#define BPP     bpp_container[output_format]
#define BPP_D   (raw_digital_gain_ok() ? bpp_digital_gain() : 14)

static int bpp_digital_gain()
{
    if (output_format <= OUTPUT_14BIT_LOSSLESS || OUTPUT_CRX)
    {
        return 14;
    }

    if (output_format == OUTPUT_12BIT_LOSSLESS)
    {
        return 12;
    }

    /* auto, depending on ISO */
    /* 5D3 noise levels (raw_diag, dark frame, 1/50, ISO 100-25600, ~50C):
     * octave code to get recommendations (copy/paste):
     * see https://theory.uchicago.edu/~ejm/pix/20d/tests/noise/noise-p3.html (third figure)
           isos   = [100 200 400 800 1600 3200 6400 12800 25600];
           noises = [6.7 6.9 7.1 7.8  9.0 11.7 16.8  33.6  66.7];   % 3x3 (1080p; 720p is very close)
           noisez = [6.1 6.4 7.1 8.6 11.8 18.4 31.4  62.5 123.5];   % 1:1 (5x zoom, crop modes)
           divide = [1 4 8 16 32 64];
           for i = 1:6,
               fullhd = [log2(2**14/divide(i)), isos(noises/divide(i) < 2.5 & noises/divide(i) > 0.49 )]
               crop11 = [log2(2**14/divide(i)), isos(noisez/divide(i) < 2.5 & noisez/divide(i) > 0.49 )]
           end
     */

    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int sampling_y   = raw_capture_info.binning_y + raw_capture_info.skipping_y;
    int is_crop = (sampling_x == 1 && sampling_y == 1);

    if (lens_info.raw_iso == 0)
    {
        /* no auto ISO, please */
        return 11;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_400 : ISO_800))
    {
        return 11;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_1600 : ISO_3200))
    {
        return 10;
    }

    if (lens_info.iso_analog_raw <= (is_crop ? ISO_3200 : ISO_6400))
    {
        return 9;
    }

    return 8;
}

static int raw_digital_gain_ok()
{
    if (output_format > OUTPUT_14BIT_LOSSLESS)
    {
        /* fixme: not working in modes with higher resolution */
        /* the numbers here are an upper bound that should cover all models */
        /* our hi-res crop_rec modes will go higher than these limits, so this heuristic should be OK */
        int default_width  = (lv_dispsize > 1) ? 3744 : 2080;
        int default_height = (lv_dispsize > 1) ? 1380 : video_mode_fps <= 30 ? 2080 : 728;

        if (raw_info.width > default_width || raw_info.height > default_height)
        {
            return 0;
        }
    }

    /* no known contraindications */
    /* note: temporary overrides such as half-shutter
     * are handled in setup_bit_depth_digital_gain */
    return 1;
}

/* Recording Status Indicator Options */
#define INDICATOR_OFF        0
#define INDICATOR_IN_LVINFO  1
#define INDICATOR_ON_SCREEN  2
#define INDICATOR_RAW_BUFFER 3

/* auto-choose the indicator style based on global draw settings */
/* GD off: only "on screen" works, obviously */
/* GD on: place it on the info bars to be minimally invasive */
#define indicator_display (show_graph ? INDICATOR_RAW_BUFFER : get_global_draw() ? INDICATOR_IN_LVINFO : INDICATOR_ON_SCREEN)

/* state variables */
static struct semaphore *settings_sem = NULL;

/* fixme: resolution parameters are updated from multiple tasks */
/* (though they do not run all at the same time) */
static GUARDED_BY(settings_sem) int res_x = 0;
static GUARDED_BY(settings_sem) int res_y = 0;
static GUARDED_BY(settings_sem) int max_res_x = 0;
static GUARDED_BY(settings_sem) int max_res_y = 0;
static GUARDED_BY(settings_sem) float squeeze_factor = 0;
static volatile int crx_stuck = 0;      /* compress_task hangs: no more CRX clips until restart */
static volatile int crx_no_frames = 0;  /* the clip ended because no more frames came in */
static GUARDED_BY(settings_sem) int full_4k = 0;            /* res_x, res_y are FULL_4K: frames come from f4k.c. Does not change during a clip. */
static GUARDED_BY(settings_sem) int crx_size_fits = 0;      /* the readout is large enough for raw.crx_size */
static GUARDED_BY(settings_sem) int max_frame_size = 0;
static GUARDED_BY(settings_sem) int frame_size_uncompressed = 0;
static GUARDED_BY(settings_sem) int configured_max_frame_size = 0;
static GUARDED_BY(settings_sem) int configured_fullres_buf_size = 0;
static GUARDED_BY(settings_sem) int configured_pre_recording_settings = 0;

static GUARDED_BY(LiveViewTask) int skip_x = 0;
static GUARDED_BY(LiveViewTask) int skip_y = 0;
static GUARDED_BY(LiveViewTask) int frame_offset_x = 0;
static GUARDED_BY(LiveViewTask) int frame_offset_y = 0;
static GUARDED_BY(GuiMainTask)  int frame_offset_delta_x = 0;
static GUARDED_BY(GuiMainTask)  int frame_offset_delta_y = 0;

#define RAW_IDLE      0
#define RAW_PREPARING 1
#define RAW_RECORDING 2
#define RAW_FINISHING 3
#define RAW_PRE_RECORDING 4

static volatile int raw_recording_state = RAW_IDLE;

#define RAW_IS_IDLE      (raw_recording_state == RAW_IDLE)
#define RAW_IS_PREPARING (raw_recording_state == RAW_PREPARING)
#define RAW_IS_RECORDING (raw_recording_state == RAW_RECORDING || \
                          raw_recording_state == RAW_PRE_RECORDING)
#define RAW_IS_FINISHING (raw_recording_state == RAW_FINISHING)

#define VIDF_HDR_SIZE 64

/* CFDMA can write up to FFFF sectors at once (FFFE just in case) */
#define MAX_WRITE_SIZE (0xFFFE * 512)

/* one video frame */
struct frame_slot
{
    void* ptr;          /* image data; for DRAM Ch3 slots: bus address, NOT a CPU pointer */
    int dram_ch;        /* 0: CPU memory; else DRAM channel of an IBus-only slot (DIGIC X, see slot_ibus) */
    int size;           /* total size, including overheads (VIDF, padding);
                           max_frame_size for uncompressed data, lower for compressed */
    int payload_size;   /* size effectively used by image data */
    int frame_number;   /* from 0 to n */
    int is_meta;        /* when used by some other module and does not contain VIDF, disables consistency checks used for video frame slots */
    enum {
        SLOT_FREE,          /* available for image capture */
        SLOT_RESERVED,      /* it may become available when resizing the previous slots */
        SLOT_CAPTURING,     /* in progress */
        SLOT_LOCKED,        /* locked by some other module */
        SLOT_FULL,          /* contains fully captured image data */
        SLOT_WRITING        /* it's being saved to card */
    } status;
};

static GUARDED_BY(settings_sem) struct memSuite * shoot_mem_suite = 0;  /* memory suite for our buffers */
static GUARDED_BY(settings_sem) struct memSuite * srm_mem_suite = 0;
static GUARDED_BY(settings_sem) const struct dram3_mem * dram3_mem = 0;   /* DRAM Ch3, held while recording */

static GUARDED_BY(settings_sem) void * fullsize_buffers[3];         /* original image, before cropping, double-buffered; [2] only with crx_sync */

/* FULL_4K: these buffers replace fullsize_buffers. They are at the start of several blocks of memory. */
static GUARDED_BY(settings_sem) void * full_4k_buffer[F4K_MAX_BUFFERS];
static GUARDED_BY(settings_sem) int full_4k_buffers = 0;
static GUARDED_BY(settings_sem) struct { void * block; int size; } full_4k_used[F4K_MAX_BUFFERS + 1];
static GUARDED_BY(settings_sem) int full_4k_largest = 0;    /* largest block, for the error message */
static GUARDED_BY(LiveViewTask) int fullsize_buffer_pos = 0;        /* which of the full size buffers (double buffering) is currently in use */

// Protect frame slots and the write queue, for card spanning
static struct semaphore *write_queue_sem = NULL;

static volatile                 struct frame_slot slots[2047];      /* frame slots */
static GUARDED_BY(settings_sem) int total_slot_count = 0;           /* how many frame slots we have (including the reserved ones) */
static GUARDED_BY(settings_sem) int valid_slot_count = 0;           /* total minus reserved */
static volatile                 int slot_crx_bytes[COUNT(slots)];   /* .CRM: size of the CRX sample in each slot */
static GUARDED_BY(settings_sem) void * crm_mem = 0;                 /* .CRM: tables and header, CRM_REC_MEM bytes */
static volatile                 int crm_clip = 0;                   /* this clip is a .CRM file */
static GUARDED_BY(LiveViewTask) int capture_slot = -1;              /* in what slot are we capturing now (index) */
static volatile                 int force_new_buffer = 0;           /* if some other task decides it's better to search for a new buffer */

/*
 * DRAM Ch3 slots (DIGIC X)
 * ========================
 * Slots with dram_ch != 0 live in memory the CPU can't address. Their ptr
 * holds the bus address, so the slot bookkeeping (sizes, neighbours,
 * shifting) works unchanged; slots_contiguous() keeps the two kinds apart.
 * Image data goes in with EDMAC and out with FIO_WriteFileIBus; the few
 * words the CPU touches (VIDF header, EDMAC sentinels) go through
 * slot_read32 / slot_write32. Other modules only get CPU slots.
 */
static inline uint64_t slot_ibus(int i, int offset)
{
    return ((uint64_t)slots[i].dram_ch << 32) + (uint32_t)slots[i].ptr + offset;
}

static uint32_t slot_read32(int i, int offset)
{
    if (slots[i].dram_ch)
    {
        return exmem_dram3_read32(slot_ibus(i, offset));
    }
    return *(volatile uint32_t *)(slots[i].ptr + offset);
}

static void slot_write32(int i, int offset, uint32_t value)
{
    if (slots[i].dram_ch)
    {
        exmem_dram3_write32(slot_ibus(i, offset), value);
        return;
    }
    *(volatile uint32_t *)(slots[i].ptr + offset) = value;
}

static void slot_write_vidf_hdr(int i, const mlv_vidf_hdr_t *hdr)
{
    const uint32_t *words = (const uint32_t *)hdr;
    for (int k = 0; k < (int)(sizeof(*hdr) / 4); k++)
    {
        slot_write32(i, 4 * k, words[k]);
    }
}

/* does slot b start right where slot a ends, in the same kind of memory? */
static inline int slots_contiguous(int a, int b)
{
    return slots[a].dram_ch == slots[b].dram_ch &&
           slots[b].ptr == slots[a].ptr + slots[a].size;
}


static GUARDED_BY(LiveViewTask) int writing_queue[COUNT(slots)+1];  /* queue of completed frames (slot indices) waiting to be saved */
static GUARDED_BY(LiveViewTask) int writing_queue_tail = 0;         /* place captured frames here */
static GUARDED_BY(RawRecTask)   int writing_queue_head = 0;         /* extract frames to be written from here */ 

static GUARDED_BY(LiveViewTask) int frame_count = 0;                /* how many frames we have processed */
static GUARDED_BY(LiveViewTask) int skipped_frames = 0;             /* how many frames we had to drop (only done during pre-recording) */
static GUARDED_BY(RawRecTask)   int chunk_frame_count[CARD_COUNT] = {0};          /* how many frames in the current file chunk */
static volatile                 int buffer_full = 0;                /* true when the memory becomes full */
       GUARDED_BY(RawRecTask)   char *raw_movie_filename = NULL;      /* file name for current (or last) movie */
static GUARDED_BY(RawRecTask)   char chunk_filename[CARD_COUNT][FIO_MAX_PATH_LENGTH] = {0};          /* file name for current movie chunk */
static GUARDED_BY(RawRecTask)   int64_t written_total[CARD_COUNT] = {0};          /* how many bytes we have written in this movie */
static GUARDED_BY(RawRecTask)   int64_t written_chunk[CARD_COUNT] = {0};          /* same for current chunk */
static GUARDED_BY(RawRecTask)   int writing_time[CARD_COUNT] = {0};               /* time spent by raw_video_rec_task in FIO_WriteFile calls */
static GUARDED_BY(RawRecTask)   int idle_time[CARD_COUNT] = {0};                  /* time spent by raw_video_rec_task doing something else */
static volatile                 uint32_t edmac_active = 0;
static volatile                 uint32_t skip_frames = 0;

/* for compress_task */
static struct msg_queue * compress_mq = 0;

static GUARDED_BY(RawRecTask)   mlv_file_hdr_t file_hdr[CARD_COUNT];
static GUARDED_BY(RawRecTask)   mlv_rawi_hdr_t rawi_hdr;
static GUARDED_BY(RawRecTask)   mlv_rawc_hdr_t rawc_hdr;
static GUARDED_BY(RawRecTask)   mlv_idnt_hdr_t idnt_hdr;
static GUARDED_BY(RawRecTask)   mlv_expo_hdr_t expo_hdr;
static GUARDED_BY(RawRecTask)   mlv_lens_hdr_t lens_hdr;
static GUARDED_BY(RawRecTask)   mlv_rtci_hdr_t rtci_hdr;
static GUARDED_BY(RawRecTask)   mlv_wbal_hdr_t wbal_hdr;
static GUARDED_BY(LiveViewTask) mlv_vidf_hdr_t vidf_hdr;
static GUARDED_BY(RawRecTask)   uint64_t mlv_start_timestamp = 0;

/* sound in the MLV */
static GUARDED_BY(RawRecTask)   mlv_wavi_hdr_t wavi_hdr;
static GUARDED_BY(RawRecTask)   int audio_clip = 0;             /* this clip has sound */
static GUARDED_BY(RawRecTask)   int audio_active = 0;           /* still to be stopped */
static GUARDED_BY(RawRecTask)   int chunk_audio_count = 0;      /* AUDF blocks in this chunk */
static volatile uint64_t        audio_first_vidf = 0;           /* timestamp of the first frame */
       GUARDED_BY(RawRecTask)   uint32_t raw_rec_trace_ctx = TRACE_ERROR;

static int raw_rec_should_preview(void);

/* old mlv_rec interface stuff here */
struct msg_queue *mlv_block_queue = NULL;
/* registry of all other modules CBRs */
static cbr_entry_t registered_cbrs[32];


/* allow modules to set how many frames should be skipped */
void mlv_rec_skip_frames(uint32_t count)
{
    skip_frames = count;
}

/* register a callback function that is called when one of the events specified happens.
   event can be a OR'ed list of the events specified in mlv_rec_interface.h
 */
uint32_t mlv_rec_register_cbr(uint32_t event, event_cbr_t cbr, void *ctx)
{
    if(RAW_IS_RECORDING)
    {
        return 0;
    }
    
    uint32_t ret = 0;
    uint32_t old_int = cli();
    for(int pos = 0; pos < COUNT(registered_cbrs); pos++)
    {
        if(registered_cbrs[pos].cbr == NULL)
        {
            registered_cbrs[pos].event = event;
            registered_cbrs[pos].cbr = cbr;
            registered_cbrs[pos].ctx = ctx;
            ret = 1;
            break;
        }
    }
    sei(old_int);
    
    return ret;
}

/* unregister the specified CBR from all registered events */
uint32_t mlv_rec_unregister_cbr(event_cbr_t cbr)
{
    if(RAW_IS_RECORDING)
    {
        return 0;
    }
    
    uint32_t ret = 0;
    uint32_t old_int = cli();
    for(int pos = 0; (registered_cbrs[pos].cbr != NULL) && (pos < COUNT(registered_cbrs)); pos++)
    {
        /* is this the callback routine to be unregistered? */
        if(registered_cbrs[pos].cbr == cbr)
        {
            /* if so, just shift all entries below one entry up. this keeps a void-less list with all CBRs to improve performance */
            int32_t remaining = COUNT(registered_cbrs) - pos - 1;
            
            registered_cbrs[pos].cbr = NULL;
            
            if(remaining > 0)
            {
                memcpy(&registered_cbrs[pos], &registered_cbrs[pos + 1], remaining * sizeof(cbr_entry_t));
                registered_cbrs[COUNT(registered_cbrs)-1].ctx = NULL;
                ret = 1;
                break;
            }
        }
    }
    sei(old_int);
    
    return ret;
}

/* call registered callbacks for the events specified */
static void mlv_rec_call_cbr(uint32_t event, mlv_hdr_t *hdr)
{
    for(int pos = 0; (registered_cbrs[pos].cbr != NULL) && (pos < COUNT(registered_cbrs)); pos++)
    {
        /* there is still a possible race condition - if a module unregisters it's CBR during this function being called.
           while this is unlikely to ever happen (all current modules register their CBRs upon init and not within a CBR,
           this is still something that should be hardened. locks might be a bit too expensive.
           copying every entry to stack also a bit costly, but will cause other side effects.
        */
        if(registered_cbrs[pos].event & event)
        {
            registered_cbrs[pos].cbr(event, registered_cbrs[pos].ctx, hdr);
        }
    }
}

/* helper to write a MLV block into a FILE* and return if successful */
static int32_t mlv_write_hdr(FILE* f, mlv_hdr_t *hdr)
{
    mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, hdr);

    uint32_t written = FIO_WriteFile(f, hdr, hdr->blockSize);

    return written == hdr->blockSize;
}

/* return details about allocated slot */
void mlv_rec_get_slot_info(int32_t slot, uint32_t *size, void **address)
{
    if(slot < 0 || slot >= total_slot_count)
    {
        *address = NULL;
        *size = 0;
        return;
    }
    
    *address = slots[slot].dram_ch ? NULL : slots[slot].ptr;
    *size = slots[slot].size;
}

/* this can be called from anywhere to get a free memory slot. must be submitted using mlv_rec_release_slot() */
int32_t mlv_rec_get_free_slot()
{
    int32_t ret = -1;
    
    for (int i = 0; (i < total_slot_count) && (ret == -1); i++)
    {
        uint32_t old_int = cli();
        if (slots[i].status == SLOT_FREE && !slots[i].dram_ch)    /* other modules write with the CPU */
        {
            slots[i].status = SLOT_LOCKED;
            ret = i;
        }
        sei(old_int);
    }
    
    return ret;
}

/* mark a previously with mlv_rec_get_free_slot() allocated slot for being reused or written into the file */
void mlv_rec_release_slot(int32_t slot, uint32_t write)
{
    if(slot < 0 || slot >= total_slot_count)
    {
        return;
    }

    if(write)
    {
        uint32_t old_int = cli();
        slots[slot].status = SLOT_FULL;
        slots[slot].is_meta = 1;
        writing_queue[writing_queue_tail] = slot;
        INC_MOD(writing_queue_tail, COUNT(writing_queue));
        sei(old_int);
    }
    else
    {
        slots[slot].status = SLOT_FREE;
    }
}

/* set the timestamp relative to recording start */
void mlv_rec_set_rel_timestamp(mlv_hdr_t *hdr, uint64_t timestamp)
{
    hdr->timestamp = timestamp - mlv_start_timestamp;
}

/* queuing of blocks from other modules */
uint32_t mlv_rec_queue_block(mlv_hdr_t *hdr)
{
    mlv_set_timestamp(hdr, mlv_start_timestamp);
    msg_queue_post(mlv_block_queue, (uint32_t) hdr);
    
    return 1;
}

static inline int pre_recording_buffer_full()
{
    /* fixme: not very accurate with variable frame sizes */
    return 
        raw_recording_state == RAW_PRE_RECORDING &&
        frame_count - pre_record_first_frame >= pre_record_num_frames;
}

static inline int pre_recorded_frames()
{
    return (raw_recording_state == RAW_PRE_RECORDING)
        ? frame_count - pre_record_first_frame
        : 0;
}

static void refresh_cropmarks()
{
    /* Canon's 4K LiveView shows just what FULL_4K records */
    if (lv_dispsize > 1 || raw_rec_should_preview() || !raw_video_enabled || full_4k)
    {
        reset_movie_cropmarks();
    }
    else
    {
        int x = RAW2BM_X(skip_x);
        int y = RAW2BM_Y(skip_y);
        int w = RAW2BM_DX(res_x);
        int h = RAW2BM_DY(res_y);
        
        set_movie_cropmarks(x, y, w, h);
    }
}

/* First column and row to record. DIGIC X copies and encodes from an IBus address
 * that must be a multiple of 8 bytes: 32 pixels at any bit depth. */
static int crop_x()
{
    if (full_4k) return 0;

    if (OUTPUT_CRX)
        return MAX((raw_info.active_area.x1 + 31) & ~31, skip_x & ~31);

    return (skip_x + 7) & ~7;
}

static int crop_y()
{
    return full_4k ? 0 : skip_y & ~1;
}

static int calc_res_y(int res_x, int max_res_y, int num, int den, float squeeze)
{
    int res_y;
    
    if (squeeze != 1.0f)
    {
        /* image should be enlarged vertically in post by a factor equal to "squeeze" */
        res_y = (int)(roundf(res_x * den / num / squeeze) + 1);
    }
    else
    {
        /* assume square pixels */
        res_y = (res_x * den / num + 1);
    }
    
    res_y = MIN(res_y, max_res_y);

    if (OUTPUT_VARSIZE)
    {
        /* no W*H alignment restrictions in this case */
        /* just make sure res_y is even */
        return res_y & ~1;
    }

    /* res_x * res_y must be modulo 16 bytes */
    switch (MOD(res_x * BPP / 8, 8))
    {
        case 0:     /* res_x is modulo 8 bytes, so res_y must be even */
            return res_y & ~1;

        case 4:     /* res_x is modulo 4 bytes, so res_y must be modulo 4 as well */
            return res_y & ~3;
        
        case 2:
        case 6:     /* res_x is modulo 2 bytes, so res_y must be modulo 8 */
            return res_y & ~7;

        default:    /* should be unreachable */
            return res_y & ~15;
    }
}

/* fixme: called from many tasks */
static REQUIRES(LiveViewTask)
void update_cropping_offsets()
{
    int align = OUTPUT_CRX ? 32 : 8;
    int left_margin = (raw_info.active_area.x1 + align - 1) & ~(align - 1);
    int top_margin  = (raw_info.active_area.y1 + 1) & ~1;

    /* FULL_4K: only for our preview */
    int sx = left_margin + (max_res_x - (full_4k ? F4K_SENSOR_W : res_x)) / 2;
    int sy = top_margin  + (max_res_y - (full_4k ? F4K_SENSOR_H : res_y)) / 2;

    if (full_4k)
    {
        /* nothing to move */
    }
    else if (FRAMING_PANNING)
    {
        sx += frame_offset_x;
        sy += frame_offset_y;
    }
    else if (FRAMING_CENTER && lv_dispsize > 1)
    {
        /* try to center the recording window on the YUV frame */
        int delta_x, delta_y;
        int ok = focus_box_get_raw_crop_offset(&delta_x, &delta_y);
        if (ok)
        {
            sx = COERCE(sx - delta_x, raw_info.active_area.x1, raw_info.active_area.x2 - res_x);
            sy = COERCE(sy - delta_y, raw_info.active_area.y1, raw_info.active_area.y2 - res_y);
        }
    }

    skip_x = sx;
    skip_y = sy;
    
    refresh_cropmarks();
    
    /* mv640crop needs this to center the recorded image */
    if (is_movie_mode() && video_mode_resolution == 2 && video_mode_crop)
    {
        skip_x = skip_x + 51;
        skip_y = skip_y - 6;
    }
}

static REQUIRES(settings_sem)
void update_resolution_params()
{
    /* max res X */
    /* make sure we don't get dead pixels from rounding */
    int align = OUTPUT_CRX ? 32 : 8;                                            /* see crop_x */
    int left_margin  = (raw_info.active_area.x1 + align - 1) & ~(align - 1);    /* ceil rounding to multiple of 8 (32) pixels */
    int right_margin = raw_info.active_area.x2 & ~(align - 1);                  /* floor rounding */
    int max = (right_margin - left_margin);
    
    /* max image width is modulo 2 bytes and 8 pixels */
    /* (EDMAC requires W x H to be modulo 16 bytes) */
    /* (processing tools require W modulo 8 pixels for struct raw_pixblock) */
    
    max_res_x = max;
    
    /* max res Y */
    max_res_y = raw_info.jpeg.height & ~1;

    /* squeeze factor */
    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int sampling_y   = raw_capture_info.binning_y + raw_capture_info.skipping_y;

    squeeze_factor = sampling_y * 1.0 / sampling_x;

    /* res X */
    res_x = MIN(resolution_presets_x[resolution_index_x] + res_x_fine, max_res_x);

    /* Max area: biggest window this video mode allows. The chosen aspect is kept
     * in a LOCAL so the user's saved raw.aspect.ratio is never overwritten (the
     * earlier version assigned aspect_ratio_index here and permanently replaced
     * the setting, since this function also runs from the idle refresh). */
    int aspect_for_y = aspect_ratio_index;
    if (max_area_mode && max_res_x > 0 && max_res_y > 0)
    {
        int i, best = -1, best_y = -1;
        res_x = max_res_x;
        for (i = 0; i < COUNT(aspect_ratio_presets_num); i++)
        {
            int y = calc_res_y(max_res_x, max_res_y,
                               aspect_ratio_presets_num[i],
                               aspect_ratio_presets_den[i], squeeze_factor);
            if (y > best_y) { best_y = y; best = i; }   /* widest aspect that still gives the tallest window */
            if (y >= max_res_y) { best = i; break; }
        }
        if (best >= 0) aspect_for_y = best;
    }
    if (is_camera("7D2", "1.1.2"))
    {
        // We don't know how to do EDMAC rect copies yet on this cam.
        // We use a fast memcpy variant, but are limited to full width copies.
        res_x = max_res_x;
    }

    /* res Y */
    int num = aspect_ratio_presets_num[aspect_for_y];
    int den = aspect_ratio_presets_den[aspect_for_y];
    res_y = calc_res_y(res_x, max_res_y, num, den, squeeze_factor);

    full_4k = FULL_4K;
    if (OUTPUT_CRX)
    {
        /* fixed size: replaces all of the above */
        if (full_4k)
        {
            res_x = F4K_WIDTH;
            res_y = F4K_HEIGHT;
            crx_size_fits = BPP == 12 && f4k_ready();
        }
        else crx_size_fits = crx_size_fit(crx_size_index, max_res_x, max_res_y, squeeze_factor, &res_x, &res_y);
    }

    if (!OUTPUT_VARSIZE)
    {
        /* check EDMAC restrictions (W * H multiple of 16 bytes) */
        ASSERT((res_x * BPP / 8 * res_y) % 16 == 0);
    }

    /* frame size */
    /* should be multiple of 512, so there's no write speed penalty (see http://chdk.setepontos.com/index.php?topic=9970 ; confirmed by benchmarks) */
    /* let's try 64 for EDMAC alignment */
    /* 64 at the front for the VIDF header */
    /* 4 bytes after for checking EDMAC operation */
    int frame_size_padded = (VIDF_HDR_SIZE + (res_x * res_y * BPP/8) + 4 + 511) & ~511;
    
    /* frame size without padding */
    /* must be multiple of 4 */
    frame_size_uncompressed = res_x * res_y * BPP/8;
    ASSERT(frame_size_uncompressed % 4 == 0);
    
    max_frame_size = frame_size_padded;

    if (OUTPUT_VARSIZE)
    {
        /* assume the compressed output will not exceed uncompressed frame size */
        /* max frame size for the lossless routine also has unusual alignment requirements */
        if (max_frame_size > 10*1024*1024)
        {
            /* at very high resolutions, restricting compressed frame size to 85%
             * (relative to uncompressed size) will help allocating more buffers */
            max_frame_size = (max_frame_size / 100 * 85) & ~4095;
        }
        else
        {
            max_frame_size &= ~4095;
        }
    }

    update_cropping_offsets();
}

static char* guess_aspect_ratio(int res_x, int res_y)
{
    static char msg[20];
    int best_num = 0;
    int best_den = 0;
    float ratio = (float)res_x / res_y;
    float minerr = 100;
    /* common ratios that are expressed as integer numbers, e.g. 3:2, 16:9, but not 2.35:1 */
    static int common_ratios_x[] = {1, 2, 3, 4, 5, 3, 4, 16, 5, 5};
    static int common_ratios_y[] = {1, 1, 1, 1, 1, 2, 3, 9,  4, 3};
    for (int i = 0; i < COUNT(common_ratios_x); i++)
    {
        int num = common_ratios_x[i];
        int den = common_ratios_y[i];
        float err = ABS((float)num / den - ratio);
        if (err < minerr)
        {
            minerr = err;
            best_num = num;
            best_den = den;
        }
    }
    
    if (minerr < 0.05)
    {
        int h = calc_res_y(res_x, max_res_y, best_num, best_den, squeeze_factor);
        /* if the difference is 1 pixel, consider it exact */
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        snprintf(msg, sizeof(msg), "%s%d:%d", qualifier, best_num, best_den);
    }
    else if (ratio > 1)
    {
        int r = (int)roundf(ratio * 100);
        /* is it 2.35:1 or 2.353:1? */
        int h = calc_res_y(res_x, max_res_y, r, 100, squeeze_factor);
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        if (r%100) snprintf(msg, sizeof(msg), "%s%d.%02d:1", qualifier, r/100, r%100);
    }
    else
    {
        int r = (int)roundf((1/ratio) * 100);
        int h = calc_res_y(res_x, max_res_y, 100, r, squeeze_factor);
        char* qualifier = ABS(h - res_y) > 1 ? "almost " : "";
        if (r%100) snprintf(msg, sizeof(msg), "%s1:%d.%02d", qualifier, r/100, r%100);
    }
    return msg;
}

static int count_free_slots()
{
    int free_slots = 0;
    for (int i = 0; i < total_slot_count; i++)
        if (slots[i].status == SLOT_FREE)
            free_slots++;
    return free_slots;
}

static int get_estimated_compression_ratio()
{
    if (!OUTPUT_VARSIZE)
    {
        /* no compression (100%) */
        return 100;
    }

    if (measured_compression_ratio)
    {
        /* we have a measurement from a recent frame */
        return measured_compression_ratio;
    }

    /* reasonable defaults */
    switch (output_format)
    {
        case OUTPUT_14BIT_LOSSLESS:
            return 60;
        case OUTPUT_12BIT_LOSSLESS:
            return 52;
        /* typical for the EOS R port: 8.4, 6.5 and 4.5 bits per pixel */
        case OUTPUT_14BIT_CRX:
            return 60;
        case OUTPUT_12BIT_CRX:
            return 54;
        case OUTPUT_10BIT_CRX:
            return 45;
        /* the R6 port writes 65 MB/s at 4352x2448 25p: about 2 bits per pixel */
        case OUTPUT_12BIT_CRAW:
        case OUTPUT_12BIT_CRM:
            return 14;
        default:
            /* handle possible overflows from old config */
            output_format = OUTPUT_AUTO_BIT_LOSSLESS;
            return 50;
    }
    
    /* should be unreachable */
    ASSERT(0);
    return 0;
}

static int predict_frames(int write_speed, int available_slots)
{
    int fps = fps_get_current_x1000();
    if (fps == 0)
        return INT_MAX;

    int avg_frame_size = (OUTPUT_VARSIZE)
         ? frame_size_uncompressed / 100 * get_estimated_compression_ratio()
         : max_frame_size;
    int capture_speed = avg_frame_size / 1000 * fps;
    int buffer_fill_speed = capture_speed - write_speed;

    if (buffer_fill_speed <= 0)
        return INT_MAX;
    
    /* compressed frames share the memory of the full-size slots */
    float buffer_fill_time = (float) available_slots * max_frame_size / buffer_fill_speed;
    int frames = buffer_fill_time * fps / 1000;
    return frames;
}

/* how many frames can we record with current settings, without dropping? */
static char* guess_how_many_frames()
{
    if (!measured_write_speed) return "";

    /* assume some variation around the measured value */
    int write_speed    = measured_write_speed * 1024 / 100 * 1024;
    int write_speed_lo = measured_write_speed * 1024 / 100 * 1024 / 100 * 95;
    int write_speed_hi = measured_write_speed * 1024 / 100 * 1024 / 100 * 105;

    int f_lo = predict_frames(write_speed_lo / 100 * 97, valid_slot_count);
    int f_hi = predict_frames(write_speed_hi / 100 * 97, valid_slot_count);
    
    static char msg[50];
    if (f_lo < 5000)
    {
        f_hi = MIN(f_hi, 10000);
        write_speed = (write_speed * 10 + 512 * 1024) / (1024 * 1024);
        if (f_lo != f_hi)
            snprintf(msg, sizeof(msg), "Expect %d-%d frames at %d.%dMB/s.", f_lo, f_hi, write_speed / 10, write_speed % 10);
        else
            snprintf(msg, sizeof(msg), "Expect around %d frames at %d.%dMB/s.", f_lo, write_speed / 10, write_speed % 10);
    }
    else
    {
        snprintf(msg, sizeof(msg), "Continuous recording OK.");
    }
    
    return msg;
}

static MENU_UPDATE_FUNC(write_speed_update)
{
    int fps = fps_get_current_x1000();

    int speed = (res_x * res_y * BPP/8 / 1024) * fps / 1024
        * get_estimated_compression_ratio() / 100 / 10;
    int ok = speed < measured_write_speed;
    speed /= 10;

    if (max_frame_size % 512)
    {
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Frame size not multiple of 512 bytes!");
    }
    else
    {
        char compress[8];
        snprintf(compress, sizeof(compress),
            OUTPUT_VARSIZE ? " (%d%%)" : "",
            get_estimated_compression_ratio(), 0
        );
        if (fps != 0)
        {
            MENU_SET_WARNING(ok ? MENU_WARN_INFO : MENU_WARN_ADVICE,
                "%d.%d MB/s, %dx%s, %d.%03dp%s. %s",
                speed/10, speed%10,
                valid_slot_count, format_memory_size(max_frame_size),
                fps/1000, fps%1000,
                compress, guess_how_many_frames()
            );
        }
    }
}

/* for lossless compression: on recording start/stop, in standby
 * we configure this in standby to estimate compression ratio
 * when BPP_D is 14, it will restore default settings */
static REQUIRES(settings_sem)
void setup_bit_depth_digital_gain(int force_off)
{
    static int prev_bpp_d = 0;
    int bpp_d = BPP_D;

    if (RAW_IS_IDLE && (lv_dispsize == 10 || get_halfshutter_pressed()))
    {
        /* undo bit depth setup while focusing */
        bpp_d = 14;
    }

    if (force_off)
    {
        bpp_d = 14;
    }

    if (bpp_d != prev_bpp_d)
    {
        int div = 1 << (14 - bpp_d);
        raw_lv_request_digital_gain(bpp_d == 14 ? 0 : 4096 / div);
        wait_lv_frames(2);
        prev_bpp_d = bpp_d;
    }
}

/* called when starting to record */
static REQUIRES(settings_sem)
void setup_bit_depth()
{
    raw_lv_request_bpp(BPP);
    setup_bit_depth_digital_gain(0);
}

/* called when recording ends, or when raw video is turned off */
static REQUIRES(settings_sem)
void restore_bit_depth()
{
    raw_lv_request_bpp(14);
    setup_bit_depth_digital_gain(1);
}

static void measure_compression_ratio()
{
    ASSERT(RAW_IS_IDLE);

    /* compress the current frame to estimate the ratio */
    /* assume we have at least one valid slot */
    /* note: we have the shooting memory pre-allocated while idle */
    if (valid_slot_count == 0)
    {
        /* no valid buffers yet? */
        return;
    }
    
    ASSERT(slots[0].ptr);
    ASSERT(fullsize_buffers[0]);

    slots[0].status = SLOT_CAPTURING;

    msg_queue_post(compress_mq, INT_MAX);
    msg_queue_post(compress_mq, 1 << 16);
    msg_queue_post(compress_mq, INT_MIN);

    /* compression ratio will be updated in compress_task */
    while (slots[0].status == SLOT_CAPTURING)
    {
        msleep(10);
    }

    /* fixme: may not succeed from the first try (allow some retries) */
    //ASSERT(measured_compression_ratio);
}

static int setup_buffers();

static EXCLUDES(settings_sem)
void refresh_raw_settings(int force)
{
    if (!lv) return;
    
    if (!RAW_IS_IDLE || !settings_sem) return;

    take_semaphore(settings_sem, 0);

    /* if we got the semaphore before raw_rec_task started, all fine */
    /* if we got it afterwards, RAW_IS_IDLE is no longer true => stop */
    /* raw_rec_task is unable to change the state while we have the semaphore */
    if (!RAW_IS_IDLE) goto end;

    /* autodetect the resolution (update 4 times per second) */
    static int aux = INT_MIN;
    static int aux2 = INT_MIN;
    if (force || should_run_polling_action(250, &aux))
    {
        if (raw_update_params())
        {
            update_resolution_params();
            setup_buffers();
            setup_bit_depth_digital_gain(0);

            /* update compression ratio once every 2 seconds */
            if (OUTPUT_COMPRESSION && compress_mq && should_run_polling_action(2000, &aux2))
            {
                measure_compression_ratio();
            }
        }
    }

end:
    give_semaphore(settings_sem);
}

static int calc_crop_factor()
{
    int sensor_res_x = raw_capture_info.sensor_res_x;
    int camera_crop  = raw_capture_info.sensor_crop;
    int sampling_x   = raw_capture_info.binning_x + raw_capture_info.skipping_x;

    if (res_x == 0) return 0;
    return camera_crop * (sensor_res_x / sampling_x) / (full_4k ? F4K_SENSOR_W : res_x);
}

/* Does the selected CRX size fit in the current readout? Unknown outside LiveView. */
static MENU_UPDATE_FUNC(crx_size_check)
{
    if (FULL_4K && (BPP != 12 || !f4k_patched()))
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "%s", BPP != 12 ? "4K full width needs a 12-bit format." : f4k_why());
    }
    else if (FULL_4K && raw_video_enabled && lv && !crx_size_fits)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "%s", f4k_why());
    }
    else if (OUTPUT_CRX && raw_video_enabled && lv && max_res_x > 0 && !crx_size_fits)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Max %dx%d now. Use Canon 4K/crop, Standby low res OFF.",
            max_res_x, max_res_y);
    }
}

static MENU_UPDATE_FUNC(raw_main_update)
{
    // reset_movie_cropmarks if raw_rec is disabled
    refresh_cropmarks();

    /* 50p/60p is not supported by this port's raw tap.
     *
     * Evidence (CRASH01.LOG): enabling RAW at fps=50 asserts in Canon's image
     * scheduler - "ASSERT: nullptr at Prima::SensorDriverState.c:2841, ImgSche",
     * with r8diag row=6 slot=6, i.e. the 4K 50/60p readout family (row 6 in the
     * 0xE1393C9C row->slot map). CRASH00.LOG was the same story at :2858.
     * Turn it back off here so the camera cannot crash by toggling the menu
     * item in a mode we know we cannot handle. */
    if (raw_video_enabled && video_mode_fps > 30)
    {
        raw_video_enabled = 0;
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING,
            "50p/60p chua ho tro - doi sang 24/25/30p");
        MENU_SET_VALUE("OFF (need 24/25/30p)");
        return;
    }

    if (!raw_video_enabled) return;
    
    refresh_raw_settings(0);

    if (res_x <= 0 || res_y <= 0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING,
            "Vao LiveView (movie mode) de tinh thong so, roi TAT/BAT lai");

    if (!RAW_IS_IDLE)
    {
        MENU_SET_VALUE(RAW_IS_RECORDING ? "Recording..." : RAW_IS_PREPARING ? "Starting..." : RAW_IS_FINISHING ? "Stopping..." : "err");
        MENU_SET_ICON(MNI_RECORD, 0);
    }
    else
    {
        MENU_SET_VALUE("ON, %dx%d", res_x, res_y);
        int crop_factor = calc_crop_factor();
        if (crop_factor) MENU_SET_RINFO("%s%d.%02dx", FMT_FIXEDPOINT2( crop_factor ));
    }

    crx_size_check(entry, info);
    write_speed_update(entry, info);
}

static MENU_UPDATE_FUNC(aspect_ratio_update_info)
{
    if (squeeze_factor == 1.0f)
    {
        char* ratio = guess_aspect_ratio(res_x, res_y);
        MENU_SET_HELP("%dx%d (%s).", res_x, res_y, ratio);

        if (!streq(ratio, info->value))
        {
            /* aspect ratio different from requested value? */
            MENU_SET_RINFO("%s", ratio);
        }
    }
    else
    {
        int num = aspect_ratio_presets_num[aspect_ratio_index];
        int den = aspect_ratio_presets_den[aspect_ratio_index];
        int sq100 = (int)roundf(squeeze_factor*100);
        int res_y_corrected = calc_res_y(res_x, max_res_y*squeeze_factor, num, den, 1.0f);
        MENU_SET_HELP("%dx%d. Stretch by %s%d.%02dx to get %dx%d (%s) in post.", res_x, res_y, FMT_FIXEDPOINT2(sq100), res_x, res_y_corrected, aspect_ratio_choices[aspect_ratio_index]);
    }
}

static MENU_UPDATE_FUNC(resolution_update)
{
    if (!raw_video_enabled || !lv)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Enable RAW video first.");
        MENU_SET_VALUE("N/A");
        return;
    }
    
    refresh_raw_settings(1);

    MENU_SET_VALUE("%dx%d", res_x, res_y);
    int crop_factor = calc_crop_factor();
    if (crop_factor) MENU_SET_RINFO("%s%d.%02dx", FMT_FIXEDPOINT2( crop_factor ));

    int selected_x = resolution_presets_x[resolution_index_x] + res_x_fine;
    if (is_camera("7D2", "1.1.2"))
    {
        // We don't know how to do EDMAC rect copies yet on this cam.
        // We use a fast memcpy variant, but are limited to full width copies.
        selected_x = raw_info.pitch * 8 / BPP;
    }
    
    if (selected_x > max_res_x)
    {
        MENU_SET_HELP("%d is not possible in current video mode (max %d).", selected_x, max_res_x);
    }
    else
    {
        aspect_ratio_update_info(entry, info);
    }

    write_speed_update(entry, info);
    
    if (!get_menu_edit_mode())
    {
        int len = strlen(info->help);
        if (len < 20)
        {
            snprintf(info->help + len, MENU_MAX_HELP_LEN - len,
                " Fine-tune with LEFT/RIGHT or top scrollwheel."
            );
        }
    }
}

static MENU_SELECT_FUNC(resolution_change_fine_value)
{
    if (!raw_video_enabled || !lv)
    {
        return;
    }
    
    if (get_menu_edit_mode()) {
        menu_numeric_toggle(&resolution_index_x, delta, 0, COUNT(resolution_presets_x) - 1);
        res_x_fine = 0;
        return;
    }
    
    /* fine-tune resolution in small increments */
    int cur_res = ((resolution_presets_x[resolution_index_x] + res_x_fine) + 15) & ~15;
    cur_res = COERCE(cur_res + delta * 16, resolution_presets_x[0], max_res_x); 

    /* select the closest preset */
    int max_delta = INT_MAX;
    for (int i = 0; i < COUNT(resolution_presets_x); i++)
    {
        int preset_res = resolution_presets_x[i];
        int delta = MAX(cur_res * 1024 / preset_res, preset_res * 1024 / cur_res);
        if (delta < max_delta)
        {
            resolution_index_x = i;
            max_delta = delta;
        }
    }
    res_x_fine = cur_res - resolution_presets_x[resolution_index_x];
}

static MENU_UPDATE_FUNC(aspect_ratio_update)
{
    if (!raw_video_enabled || !lv)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Enable RAW video first.");
        MENU_SET_VALUE("N/A");
        return;
    }

    refresh_raw_settings(0);

    int num = aspect_ratio_presets_num[aspect_ratio_index];
    int den = aspect_ratio_presets_den[aspect_ratio_index];
    int selected_y = calc_res_y(res_x, max_res_y, num, den, squeeze_factor);
    
    if (selected_y > max_res_y + 2)
    {
        char* ratio = guess_aspect_ratio(res_x, res_y * squeeze_factor);
        MENU_SET_VALUE(ratio);
        MENU_SET_HELP("Could not get %s. Max vertical resolution: %d.", aspect_ratio_choices[aspect_ratio_index], res_y);
    }
    else
    {
        aspect_ratio_update_info(entry, info);
    }
    write_speed_update(entry, info);
}

static MENU_UPDATE_FUNC(crx_size_update)
{
    /* can be chosen at any time; the rest is only known in LiveView */
    if (!raw_video_enabled || !lv)
    {
        crx_size_check(entry, info);
        return;
    }

    refresh_raw_settings(1);
    crx_size_check(entry, info);
    if (!crx_size_fits) return;

    int crop_factor = calc_crop_factor();
    if (crop_factor) MENU_SET_RINFO("%s%d.%02dx", FMT_FIXEDPOINT2( crop_factor ));
    if (squeeze_factor > 1.0f)
    {
        MENU_SET_HELP("Recorded as %dx%d in this readout, to be stretched in post.", res_x, res_y);
    }
    write_speed_update(entry, info);
}

static int output_format_max = OUTPUT_AUTO_BIT_LOSSLESS;

static struct menu_entry raw_format_menu[];
static struct menu_entry * raw_menu_entry_by_priv(struct menu_entry *arr, void *priv);

/* CRX has one list of fixed sizes, the other formats have Resolution, Max area and Aspect ratio */
static void size_menus_update()
{
    raw_menu_entry_by_priv(raw_format_menu, &crx_size_index)->shidden     = !OUTPUT_CRX;
    raw_menu_entry_by_priv(raw_format_menu, &resolution_index_x)->shidden = OUTPUT_CRX;
    raw_menu_entry_by_priv(raw_format_menu, &max_area_mode)->shidden      = OUTPUT_CRX;
    raw_menu_entry_by_priv(raw_format_menu, &aspect_ratio_index)->shidden = OUTPUT_CRX;
}

/* Cameras with CRX have no lossless JPEG. Uncompressed 12/10-bit is left out too (CRX saves the
 * same data in less space), and C-RAW in an MLV: both still work when set in the config file. */
static int output_format_hidden()
{
    return crx_supported && output_format != OUTPUT_14BIT_NATIVE && !OUTPUT_CRM &&
           (output_format < OUTPUT_14BIT_CRX || output_format > OUTPUT_10BIT_CRX);
}

static MENU_SELECT_FUNC(output_format_select)
{
    do
    {
        menu_numeric_toggle(&output_format, delta, 0, output_format_max);
    }
    while (output_format_hidden());

    size_menus_update();

    /* measured at another bit depth */
    measured_compression_ratio = 0;
}

static MENU_UPDATE_FUNC(output_format_update)
{
    refresh_raw_settings(0);

    switch (output_format)
    {
        case OUTPUT_14BIT_NATIVE:
            break;
        case OUTPUT_12BIT_UNCOMPRESSED:
            MENU_SET_RINFO("85%%");
            break;
        case OUTPUT_10BIT_UNCOMPRESSED:
            MENU_SET_RINFO("70%%");
            break;
        default:
            MENU_SET_RINFO("~%d%%", get_estimated_compression_ratio());
            break;
    }

    if (OUTPUT_CRX)
    {
        if (video_mode_fps > 30)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "RAW needs 24/25/30p on this camera.");
        }
        else if (OUTPUT_CRM && squeeze_factor != 1.0f)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "CRM needs Standby low res OFF: this image is squeezed.");
        }
    }
    else if (output_format > OUTPUT_14BIT_LOSSLESS)
    {
        MENU_SET_VALUE("%d-bit lossless", BPP_D);

        if (!raw_digital_gain_ok())
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Lossless 8...12-bit not working in video modes with increased resolution.");
        }
    }
}

static int pre_record_calc_max_frames(int slot_count)
{
    /* reserve at least 10 frames for buffering 
     * but no more than half of available RAM */
    int max_frames = MAX(slot_count / 2, slot_count - 10);

    /* if resolution is very high, reserve more, to avoid running out of steam */
    /* heuristic: reserve enough to get 500 frames with 90% of the measured write speed */
    /* but not more than half of available memory */
    int assumed_write_speed = measured_write_speed  * 1024 / 100 * 1024 * 9 / 10;
    while (max_frames > slot_count / 2 &&
        predict_frames(assumed_write_speed, slot_count - max_frames) < 500)
    {
        max_frames--;
    }

    /* if we only have to save the pre-recorded frames,
     * we can simply use the entire buffer for pre-recording
     * (one frame is required for capturing)
     */
    if (rec_trigger == REC_TRIGGER_HALFSHUTTER_PRE_ONLY)
    {
        max_frames = slot_count - 1;
    }

    ASSERT(max_frames > 0);
    return max_frames;
}

static int pre_record_calc_num_frames(int slot_count, int max_frames)
{
    int requested_seconds = pre_record;
    int requested_frames = (requested_seconds * fps_get_current_x1000() + 500) / 1000;
    return COERCE(requested_frames, 1, max_frames);
}

static MENU_UPDATE_FUNC(pre_recording_update)
{
    MENU_SET_VALUE(
        pre_record ? "%d second%s" : "OFF",
        pre_record, pre_record == 1 ? "" : "s"
    );

    if (rec_trigger == REC_TRIGGER_HALFSHUTTER_PRE_ONLY && !pre_record)
    {
        MENU_SET_VALUE("1 frame");
        MENU_SET_ENABLED(1);
        MENU_SET_WARNING(MENU_WARN_INFO, "Half-shutter trigger uses pre-recording internally.");
    }

    int slot_count = valid_slot_count;
    if (slot_count)
    {
        int max_frames = pre_record_calc_max_frames(slot_count);
        int pre_frames = pre_record_calc_num_frames(slot_count, max_frames);
        if (pre_frames == max_frames)
        {
            int fps = fps_get_current_x1000();
            if (fps != 0)
            {
                int total_sec = (slot_count * 1000 * 10 + fps/2) / fps;
                int pre_sec   = (pre_frames * 1000 * 10 + fps/2) / fps;
                MENU_SET_RINFO("max %d.%d", pre_sec/10, pre_sec%10);
                MENU_SET_WARNING(
                    MENU_WARN_INFO,
                    "Using %d.%ds (%d frames) out of %d.%ds (%d frames) for pre-recording.",
                    pre_sec/10, pre_sec%10, pre_frames,
                    total_sec/10, total_sec%10, slot_count
                );
            }
        }
    }
}

static MENU_UPDATE_FUNC(h264_proxy_update)
{

    if (h264_proxy_menu)
    {
        if (lv_dispsize == 5)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not compatible with x5 zoom.");
        }

        /* fixme: duplicate code */
        int default_width  = 2080;
        int default_height = video_mode_fps <= 30 ? 2080 : 692;

        if (raw_info.width > default_width)
        {
            MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not working in video modes with broken preview.");
        }

        if (raw_info.height > default_height)
        {
            MENU_SET_WARNING(MENU_WARN_ADVICE, "Framing in H.264 is not accurate in modes with higher vertical resolution.");
        }

        if (get_shooting_card()->drive_letter[0] == 'A')
        {
            MENU_SET_WARNING(MENU_WARN_ADVICE, "For best performance, record H.264 on SD. RAW is always saved on CF.");
        }
    }
}

static inline int use_h264_proxy()
{
    if (!h264_proxy_menu)
    {
        return 0;
    }

    if (lv_dispsize == 5)
    {
        return 0;
    }

    int default_width  = 2080;
    if (raw_info.width > default_width)
    {
        return 0;
    }

    /* no known contraindications */
    return 1;
}

static void * alloc_fullsize_buffer(struct memSuite * mem_suite, int fullres_buf_size)
{
    void * best_buffer = 0;
    int min_wasted_space = INT_MAX;

    if(mem_suite)
    {
        /* use all chunks larger than max_frame_size for recording */
        struct memChunk * chunk = GetFirstChunkFromSuite(mem_suite);
        while(chunk)
        {
            int size = GetSizeOfMemoryChunk(chunk);
            intptr_t ptr = (intptr_t) GetMemoryAddressOfMemoryChunk(chunk);

            /* pick the buffer with the least amount of wasted space */
            if (size >= fullres_buf_size)
            {
                int wasted = (size - fullres_buf_size - 64) % max_frame_size;
                if (wasted < min_wasted_space)
                {
                    /* found a better one */ 
                    best_buffer = (void *) ptr;
                    min_wasted_space = wasted;
                }
            }

            /* next chunk */
            chunk = GetNextMemoryChunk(mem_suite, chunk);
        }
    }

    if (best_buffer)
    {
        printf("Using double-buffering (frame size %s", format_memory_size(max_frame_size));
        printf(", wasted %s).\n", format_memory_size(min_wasted_space));
    }

    return best_buffer;
}

static REQUIRES(settings_sem)
void add_reserved_slots(void * ptr, int dram_ch, int n)
{
    /* each group has some additional (empty) slots,
     * to be used when frames are compressed
     * (we don't know the compressed size in advance,
     * so we'll resize them on the fly) */
    for (int i = 0; i < n && total_slot_count < COUNT(slots); i++)
    {
        slots[total_slot_count].ptr = ptr;
        slots[total_slot_count].dram_ch = dram_ch;
        slots[total_slot_count].size = 0;
        slots[total_slot_count].is_meta = 0;
        slots[total_slot_count].status = SLOT_RESERVED;
        total_slot_count++;
    }
}

/* fill one contiguous block of memory with frame slots
 * (ptr: CPU address, or bus address on DRAM channel dram_ch) */
static REQUIRES(settings_sem)
void add_slots(intptr_t ptr, int size, int dram_ch, int max_frame_size)
{
    /* align pointer at 64 bytes (DRAM Ch3: 512) */
    intptr_t ptr_raw = ptr;
    intptr_t align = dram_ch ? 512 : 64;
    ptr   = (ptr + align - 1) & ~(align - 1);
    size -= (ptr - ptr_raw);

    /* fit as many frames as we can */
    int group_size = 0;
    while (size >= max_frame_size && total_slot_count < COUNT(slots))
    {
        slots[total_slot_count].ptr = (void*) ptr;
        slots[total_slot_count].dram_ch = dram_ch;
        slots[total_slot_count].status = SLOT_FREE;
        slots[total_slot_count].size = max_frame_size;
        slots[total_slot_count].is_meta = 0;

        /* fixme: duplicate code (shrink_slot, frame_size_uncompressed etc) */
        slots[total_slot_count].payload_size = 
            (OUTPUT_VARSIZE) ? max_frame_size - VIDF_HDR_SIZE - 4
                                 : frame_size_uncompressed ;
        int checked_size = (slots[total_slot_count].payload_size + VIDF_HDR_SIZE + 4 + 511) & ~511;
        ASSERT(checked_size == slots[total_slot_count].size);

        ptr += max_frame_size;
        size -= max_frame_size;
        group_size += max_frame_size;
        total_slot_count++;
        valid_slot_count++;
        //printf("slot #%d: %x\n", total_slot_count, ptr);

        /* split the group at 32M-512K */
        /* (after this number, write speed decreases) */
        /* (CFDMA can write up to FFFF sectors at once) */
        /* (FFFE just in case) */
        /* CRX: no split, large frames would leave most of each group unused;
         * the writer limits the size of each write instead */
        if (group_size + max_frame_size > MAX_WRITE_SIZE && !OUTPUT_CRX)
        {
            /* insert a small gap to split the group here
             * (DRAM Ch3: keep 512-byte alignment for the card DMA, like the test used) */
            int gap = dram_ch ? 512 : 64;
            add_reserved_slots((void*)ptr, dram_ch, group_size / max_frame_size);
            ptr += gap;
            size -= gap;
            group_size = 0;
        }
    }
    
    if (OUTPUT_CRX && group_size)
    {
        /* one reserved slot takes the space left at the end of this block;
         * with two more for each full slot, frames compressed to 1/3 still fill the memory
         * (C-RAW: six, 1/7) */
        int first = total_slot_count;
        add_reserved_slots((void*)ptr, dram_ch, 1);
        if (total_slot_count > first)
        {
            slots[first].size = size & ~511;
            add_reserved_slots((void*)ptr + slots[first].size, dram_ch, group_size / max_frame_size * (OUTPUT_CRAW ? 6 : 2) - 1);
        }
        return;
    }

    add_reserved_slots((void*)ptr, dram_ch, group_size / max_frame_size);
}

/* FULL_4K: take the buffers, and the memory for the .CRM header, from the start of the blocks */
static REQUIRES(settings_sem)
void full_4k_alloc(struct memSuite * mem_suite)
{
    struct memChunk * chunk = mem_suite ? GetFirstChunkFromSuite(mem_suite) : 0;
    for (; chunk; chunk = GetNextMemoryChunk(mem_suite, chunk))
    {
        intptr_t block = (intptr_t) GetMemoryAddressOfMemoryChunk(chunk);
        int size = GetSizeOfMemoryChunk(chunk);
        intptr_t ptr = (block + 63) & ~63;
        intptr_t end = block + size;
        full_4k_largest = MAX(full_4k_largest, size);

        while (full_4k_buffers < F4K_MAX_BUFFERS && ptr + F4K_BUFFER <= end && f4k_usable((void *) ptr))
        {
            full_4k_buffer[full_4k_buffers++] = (void *) ptr;
            ptr += F4K_BUFFER;
        }
        if (OUTPUT_CRM && !crm_mem && ptr + CRM_REC_MEM <= end)
        {
            crm_mem = UNCACHEABLE(ptr);
            ptr += CRM_REC_MEM;
        }

        for (int i = 0; ptr - block >= 64 && i < COUNT(full_4k_used); i++)
        {
            if (full_4k_used[i].block) continue;
            full_4k_used[i].block = (void *) block;
            full_4k_used[i].size = ptr - block;
            break;
        }
    }
}

static int full_4k_used_size(void * block)
{
    for (int i = 0; i < COUNT(full_4k_used); i++)
        if (block && full_4k_used[i].block == block) return full_4k_used[i].size;
    return 0;
}

static REQUIRES(settings_sem)
int add_mem_suite(struct memSuite * mem_suite, int chunk_index, int max_frame_size, int fullres_buf_size)
{
    if(mem_suite)
    {
        /* use all chunks larger than max_frame_size for recording */
        struct memChunk * chunk = GetFirstChunkFromSuite(mem_suite);
        while(chunk)
        {
            int size = GetSizeOfMemoryChunk(chunk);
            intptr_t ptr = (intptr_t) GetMemoryAddressOfMemoryChunk(chunk);

            /* already used for a full-size buffer? */
            if ((void*)ptr == fullsize_buffers[0])
            {
                ptr += fullres_buf_size;
                size -= fullres_buf_size;
                printf("%x: %s after full-res buffer.\n", ptr, format_memory_size(size));
            }
            else if (full_4k)
            {
                int used = full_4k_used_size((void*)ptr);
                ptr += used;
                size -= used;
            }

            add_slots(ptr, size, 0, max_frame_size);

            /* next chunk */
            chunk = GetNextMemoryChunk(mem_suite, chunk);
        }
    }
    
    return chunk_index;
}

/* DIGIC X: frame slots in DRAM Ch3, after all CPU slots */
static REQUIRES(settings_sem)
void add_dram3_slots(int max_frame_size)
{
    if (!dram3_mem)
    {
        return;
    }

    int before = valid_slot_count;
    for (int k = 0; k < dram3_mem->count; k++)
    {
        uint64_t ibus = dram3_mem->range[k].ibus;
        add_slots((intptr_t)(uint32_t)ibus, dram3_mem->range[k].size, (int)(ibus >> 32), max_frame_size);
    }
    printf("%d slots from DRAM Ch3.\n", valid_slot_count - before);
}

/* DIGIC X: take DRAM Ch3 for this recording. Uncompressed and CRX output only:
 * lossless JPEG is not ported to DIGIC X, and its output path
 * needs a CPU address (CreateMemorySuite). */
static REQUIRES(settings_sem)
void alloc_dram3()
{
    if (dram3_mem || !use_dram3_memory || OUTPUT_COMPRESSION)
    {
        return;
    }

    dram3_mem = exmem_dram3_alloc();
    if (dram3_mem && !dram3_mem->cpu_access)
    {
        printf("DRAM Ch3: no CPU access, not used.\n");
        exmem_dram3_free();
        dram3_mem = 0;
    }
    if (dram3_mem)
    {
        printf("DRAM Ch3 memory: %s\n", format_memory_size(dram3_mem->total));
        configured_max_frame_size = 0;      /* setup_buffers must add the new slots */
    }
}

static REQUIRES(settings_sem)
void free_buffers()
{
    if (crx_stuck) return;      /* the encoder or the DMA may still write to them */

    /* invalidate current buffers */
    configured_max_frame_size = 0;
    configured_fullres_buf_size = 0;
    configured_pre_recording_settings = 0;
    total_slot_count = 0;
    valid_slot_count = 0;

    /* this buffer is allocated from one of the suites -> nothing to do */
    fullsize_buffers[0] = 0;
    full_4k_buffers = 0;
    crm_mem = 0;

    if (fullsize_buffers[1] && raw_info.buffer)
    {
        ASSERT(fullsize_buffers[1] == UNCACHEABLE(raw_info.buffer));
    }
    fullsize_buffers[1] = fullsize_buffers[2] = 0;

    if (shoot_mem_suite)
    {
        shoot_free_suite(shoot_mem_suite);
        shoot_mem_suite = 0;
    }
    if (srm_mem_suite)
    {
        srm_free_suite(srm_mem_suite);
        srm_mem_suite = 0;
    }
    if (dram3_mem)
    {
        exmem_dram3_free();
        dram3_mem = 0;
    }
}

static REQUIRES(settings_sem)
void realloc_buffers()
{
    /* reallocate all memory from Canon */
    if (crx_stuck) return;
    info_led_on();
    free_buffers();

    /* allocate the entire memory, but only use large chunks */
    /* yes, this may be a bit wasteful, but at least it works */
    /* note: full memory allocation is very slow (1-2 seconds) */
    shoot_mem_suite = shoot_malloc_suite(0);
    srm_mem_suite = use_srm_memory ? srm_malloc_suite(0) : 0;
    info_led_off();

    printf("Shoot memory: %s\n", shoot_mem_suite ? format_memory_size(shoot_mem_suite->size) : "N/A");
    printf("SRM memory: %s\n", srm_mem_suite ? format_memory_size(srm_mem_suite->size) : "N/A");
}

/* internal memory management - allocate frame slots and fullsize raw buffers
 * from memory suites already allocated from Canon with realloc_buffers
 * this routine is fast and will get called every time we refresh the raw parameters */
// Returns 0 on failure.
// Returns 2 if no changes required (a form of success).
// Returns 1 for "normal" success.
//
// SJE no current code checks the return status.
// We do check valid_slot_count and total_slot_count, globals updated by this function.
static REQUIRES(settings_sem)
int setup_buffers()
{
    /* allocate memory for double buffering */
    /* (we need a single large contiguous chunk) */

    /* the EDMAC on old models might copy a little more,
     * depending on how the EDMAC size was interpreted back then
     * todo: double-check (for now, allocate a bit more, just in case)
     */
    int fullres_buf_size = raw_info.width * (raw_info.height + 2) * BPP/8;

    if (OUTPUT_CRM)
    {
        /* the memory for the .CRM header is at the end of the full-size buffer */
        fullres_buf_size = ((fullres_buf_size + 63) & ~63) + 64 + CRM_REC_MEM;
    }

    if (full_4k)
    {
        /* own buffers, see full_4k_alloc; the value is only compared with the last one */
        fullres_buf_size = F4K_MAX_BUFFERS * F4K_BUFFER + (OUTPUT_CRM ? CRM_REC_MEM : 0);
    }

    int pre_recording_settings = pre_record | (rec_trigger << 8);

    if (configured_max_frame_size == max_frame_size &&
        configured_fullres_buf_size == fullres_buf_size &&
        configured_pre_recording_settings == pre_recording_settings)
    {
        /* current configuration still valid, nothing to do */
        return 2;
    }

    // We expect these to get incremented when we add memory suites.
    // See code in add_mem_suite() and add_reserved_slots()
    total_slot_count = 0;
    valid_slot_count = 0;

    if (!shoot_mem_suite && !srm_mem_suite)
    {
        printf("No memory suites.\n");
        return 0;
    }

    printf("Setting up buffers (frame size %s, ", format_memory_size(max_frame_size));
    printf("fullres size %s)\n", format_memory_size(fullres_buf_size));

    /* discard old full-size buffers */
    fullsize_buffers[0] = fullsize_buffers[1] = fullsize_buffers[2] = 0;
    crm_mem = 0;
    full_4k_buffers = 0;
    full_4k_largest = 0;
    memset(full_4k_used, 0, sizeof(full_4k_used));

    if (full_4k)
    {
        full_4k_alloc(shoot_mem_suite);
        full_4k_alloc(srm_mem_suite);
        printf("4K full width: %d buffers.\n", full_4k_buffers);
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);     /* not used */
    }

    if (fullres_buf_size > 20 * 1024 * 1024 - 1024 && !OUTPUT_VARSIZE)
    {
        /* large buffers? assume single-buffering is safe for uncompressed output */
        printf("Using single buffering (check with Show EDMAC).\n");
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);
    }

    /* allocate a full-size buffer, if we haven't one already */
    if (!fullsize_buffers[0])
    {
        printf("Trying double buffering (shoot, full size %s)...\n", format_memory_size(fullres_buf_size));
        fullsize_buffers[0] = alloc_fullsize_buffer(shoot_mem_suite, fullres_buf_size);
    }
    if (!fullsize_buffers[0])
    {
        printf("Trying double buffering (SRM)...\n");
        fullsize_buffers[0] = alloc_fullsize_buffer(srm_mem_suite, fullres_buf_size);
    }
    if (!fullsize_buffers[0])
    {
        /* still unsuccessful? */
        printf("Falling back to single buffering (check with Show EDMAC).\n");
        fullsize_buffers[0] = UNCACHEABLE(raw_info.buffer);
    }

    /* reuse Canon's buffer */
    fullsize_buffers[1] = UNCACHEABLE(raw_info.buffer);

    /* anything wrong? */
    if(fullsize_buffers[0] == 0 || fullsize_buffers[1] == 0)
    {
        /* buffers will be freed by caller in the cleanup section */
        printf("Could not allocate full-size buffers.\n");
        return 0;
    }

    if (OUTPUT_CRM && fullsize_buffers[0] != fullsize_buffers[1])
    {
        uint32_t end = (uint32_t) fullsize_buffers[0] + fullres_buf_size;
        crm_mem = UNCACHEABLE((end - CRM_REC_MEM) & ~63);
    }

    /* allocate frame slots from the two memory suites */
    int chunk_index = 0;
    chunk_index = add_mem_suite(shoot_mem_suite, chunk_index, max_frame_size, fullres_buf_size);
    printf("%d slots from shoot_malloc.\n", valid_slot_count);
    chunk_index = add_mem_suite(srm_mem_suite, chunk_index, max_frame_size, fullres_buf_size);
    add_dram3_slots(max_frame_size);

    if (0)
    {
        /* keeping SRM allocated will block the half-shutter
         * and may show BUSY on the screen. */
        /* assuming no other task will allocate during recording, 
         * this intentional use-after-free should be fine */
        srm_free_suite(srm_mem_suite);
        srm_mem_suite = 0;
    }

    printf("Allocated %d slots.\n", valid_slot_count);

    /* we need at least 2 slots */
    if (valid_slot_count < 2)
    {
        return 0;
    }

    /* note: rec_trigger is implemented via pre_recording
     * even if pre_record is turned off, we still reuse its state machine
     * for the rec_trigger feature - with an empty pre-recording buffer
     */
    if (pre_record || rec_trigger)
    {
        /* how much should we pre-record? */
        int max_frames = pre_record_calc_max_frames(valid_slot_count);
        pre_record_num_frames = pre_record_calc_num_frames(valid_slot_count, max_frames);
        printf("Pre-rec: %d frames (max %d)\n", pre_record_num_frames, max_frames);
    }

    configured_max_frame_size = max_frame_size;
    configured_fullres_buf_size = fullres_buf_size;
    configured_pre_recording_settings = pre_recording_settings;
    return 1;
}

#define BUFFER_DISPLAY_X 30
#define BUFFER_DISPLAY_Y 50

static void show_buffer_status()
{
    if (!liveview_display_idle()) return;
    
    if (show_graph == 1)
    {
        int y = BUFFER_DISPLAY_Y + 50;
        uint32_t chunk_start = (uint32_t) slots[0].ptr;

        for (int i = 0; i < total_slot_count; i++)
        {
            if (i > 0 && !slots_contiguous(i-1, i))
            {
                /* new chunk */
                chunk_start = (uint32_t) slots[i].ptr;
                y += 10;
                if (y > 400) return;
            }

            int color = slots[i].status == SLOT_FREE      ? COLOR_GRAY(10) :
                        slots[i].is_meta                  ? COLOR_BLUE :
                        slots[i].status == SLOT_WRITING   ? COLOR_GREEN1 :
                        slots[i].status == SLOT_FULL      ? COLOR_LIGHT_BLUE :
                        slots[i].status == SLOT_RESERVED  ? COLOR_GRAY(50) :
                        slots[i].status == SLOT_LOCKED    ? COLOR_YELLOW :
                                                            COLOR_RED ;

            uint32_t x1 = (uint32_t) slots[i].ptr - chunk_start;
            uint32_t x2 = x1 + slots[i].size;
            x1 = 650 * (x1/1024) / (32*1024) + BUFFER_DISPLAY_X;
            x2 = 650 * (x2/1024) / (32*1024) + BUFFER_DISPLAY_X;
            x1 = COERCE(x1, 0, 720);
            x2 = COERCE(x2, 0, 720);

            for (uint32_t x = x1; x < x2; x++)
            {
                draw_line(x, y, x, y+7, color);
            }
            draw_line(x1, y, x1, y+7, COLOR_BLACK);
            draw_line(x2, y, x2, y+7, COLOR_BLACK);
        }
    }
    else
    {
        int free = count_free_slots();
        int x = frame_count % 720;
        int ymin = 120;
        int ymax = 400;
        int y = ymin + free * (ymax - ymin) / valid_slot_count;
        fill_circle(x, y, 3, COLOR_BLACK);
        static int prev_x = 0;
        static int prev_y = 0;
        if (prev_x && prev_y && prev_x < x)
        {
            draw_line(prev_x, prev_y, x, y, COLOR_BLACK);
        }
        prev_x = x;
        prev_y = y;
        bmp_draw_rect(COLOR_BLACK, 0, ymin, 720, ymax-ymin);

        /* absolute estimation of number of frames, with current write speed */
        int xp = predict_frames(
            measured_write_speed * 1024 / 100 * 1024,
            valid_slot_count
        ) % 720;
        draw_line(xp, ymax, xp, ymin, COLOR_RED);

        /* relative estimation, from now on*/
        int xr = predict_frames(
            measured_write_speed * 1024 / 100 * 1024,
            free
        ) % 720;

        draw_line(x, y, x+xr, ymin, COLOR_YELLOW);
    }
}

static REQUIRES(LiveViewTask)
void panning_update()
{
    if (!FRAMING_PANNING) return;

    int sx = raw_info.active_area.x1 + (max_res_x - res_x) / 2;
    int sy = raw_info.active_area.y1 + (max_res_y - res_y) / 2;

    frame_offset_x = COERCE(
        frame_offset_x + frame_offset_delta_x, 
        raw_info.active_area.x1 - sx,
        raw_info.active_area.x1 + max_res_x - res_x - sx
    );
    
    frame_offset_y = COERCE(
        frame_offset_y + frame_offset_delta_y, 
        raw_info.active_area.y1 - sy,
        raw_info.active_area.y1 + max_res_y - res_y - sy
    );

    update_cropping_offsets();
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
void raw_video_enable()
{
    take_semaphore(settings_sem, 0);

    /* toggle the lv_save_raw flag from raw.c */
    raw_lv_request();
    
    msleep(50);

    give_semaphore(settings_sem);
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
void raw_video_disable()
{
    take_semaphore(settings_sem, 0);
    restore_bit_depth();
    raw_lv_release();
    give_semaphore(settings_sem);
}

static REQUIRES(ShootTask)
void raw_lv_request_update()
{
    static int raw_lv_requested = 0;

    if (raw_video_enabled && lv && is_movie_mode())
    {
        if (!raw_lv_requested)
        {
            raw_video_enable();
            raw_lv_requested = 1;
        }
    }
    else if (RAW_IS_IDLE)
    {
        if (raw_lv_requested)
        {
            raw_video_disable();
            raw_lv_requested = 0;
        }
    }
}

/* returns color */
static int update_status(char * buffer, int buffer_size)
{
    /* Calculate the stats */
    int fps = fps_get_current_x1000();  /* FPS x1000 */
    int p = pre_recorded_frames();      /* pre-recorded frames */

    if (fps == 0)
    {
        return COLOR_DARK_RED;
    }

    int r = (frame_count - 1 - p);      /* recorded frames */
    int t = (r * 1000) / fps;           /* recorded time - truncated */

    /* estimate how many number of frames we can record from now on */
    int predicted_frames_left = predict_frames(
        measured_write_speed * 1024 / 105 * 1024,
        count_free_slots()
    );

    /* estimate time left */
    int time_left = predicted_frames_left * 1000 / fps;

    /* string length */
    int len = 0;

    if (!buffer_full) 
    {
        /* time display while recording */
        len = snprintf(buffer, buffer_size, "%02d:%02d", t/60, t%60);

        /* special display for pre-recording */
        if (raw_recording_state == RAW_PRE_RECORDING)
        {
            /* display as recorded + pre-recorded (optionally with frames) */
            /* sequence at 7.4 fps: 0.0, 0.1 ... 0.7, 1.0, 1.1 ... 1.6, 2.0, 2.1 ... 2.7, 3.0 ... */
            /* (full seconds considered at 0, 8, 15, 23, 30, 37, 45, 52, 60, 67, 74...) */
            int P = (p * 1000) / fps;
            int R = (r * 1000) / fps;
            int rm = R / 60;
            int rs = R % 60;
            int rf = r - ((rs + rm * 60) * fps + 999) / 1000;
            int ps = P % 60;
            int pf = p - (ps * fps + 999) / 1000;

            /* show decimals? */
            /* recorded time: only for very short times (otherwise it's visual clutter) */
            /* pre-recorded: only when buffer is limited by available memory */
            int rd = rf && R < 5;
            int pd = pf && pre_recording_buffer_full();

            /* build the string */
            len = 0;
            if (1)  len += snprintf(buffer + len, buffer_size - len, "%02d:%02d", rm, rs);
            if (rd) len += snprintf(buffer + len, buffer_size - len, ".%df", rf);
            if (1)  len += snprintf(buffer + len, buffer_size - len, " + %02d", ps);
            if (pd) len += snprintf(buffer + len, buffer_size - len, ".%df", pf);

            /* display in blue */
            return COLOR_BLUE;
        }
        else if (predicted_frames_left > 10000)
        {
            /* assume continuous recording */
            return COLOR_GREEN1;
        }
        else if (RAW_IS_RECORDING)
        {
            if (time_left < 100)
            {
                len += snprintf(buffer + len, buffer_size - len, " ~ %02d", time_left);
            }

            /* warning - recording not continuous */
            return (time_left < 10) ? COLOR_DARK_RED : COLOR_ORANGE;
        }
        else
        {
            /* preparing, finishing */
            return COLOR_YELLOW;
        }
    } 
    else 
    {
        /* recording stopped - show number of frames */ 
        len = snprintf(buffer, buffer_size, "%d frames", frame_count - 1);
        return COLOR_DARK_RED;
    }
}

/* Display recording status in top info bar */
static LVINFO_UPDATE_FUNC(recording_status)
{
    static int aux = 0;
    static int prev_color = 0;
    if (!should_run_polling_action(800, &aux))
    {
        /* don't update much more often than 1 second */
        item->color_bg = prev_color;
        return;
    }

    LVINFO_BUFFER(24);
    
    if ((indicator_display != INDICATOR_IN_LVINFO) || RAW_IS_IDLE) return;
    if (!measured_write_speed) return;

    prev_color = item->color_bg = update_status(buffer, sizeof(buffer));
}

/* bytes and ms -> MiB/s x100 */
static int write_speed_mib_x100(int64_t bytes, int ms)
{
    return ms > 0 ? (int) (bytes * 1000 / 1024 * 100 / 1024 / ms) : 0;
}

/* Display the 'Recording...' icon and status */
static REQUIRES(ShootTask)
void show_recording_status()
{
    static int auxrec = INT_MIN;
    int redraw_interval = (show_graph == 2) ? 50 : 1000;
    if (!should_run_polling_action(redraw_interval, &auxrec))
    {
        /* don't update very often */
        return;
    }

    /* update average write speed */
    int speed[CARD_COUNT] = {0};
    int idle_percent[CARD_COUNT] = {0};
    int num_tasks = (card_spanning) ? CARD_COUNT : 1;
    if (RAW_IS_RECORDING && !buffer_full)
    {
        measured_write_speed = 0;
        for (int i = 0; i < num_tasks; ++i)
        {
            if (writing_time[i])
            {
                speed[i] = write_speed_mib_x100(written_total[i], writing_time[i]);
                idle_percent[i] = idle_time[i] * 100 / (writing_time[i] + idle_time[i]);
                measured_write_speeds[i] = speed[i];
                measured_write_speed += measured_write_speeds[i];
                speed[i] /= 10;
            }
        }
    }

    /* Determine if we should redraw */
    if (!RAW_IS_IDLE && liveview_display_idle())
    {
        switch (indicator_display)
        {
            case INDICATOR_IN_LVINFO:
                /* If displaying in the info bar, force a refresh */
                lens_display_set_dirty();
                break;

            case INDICATOR_RAW_BUFFER:
                show_buffer_status();
                /* fall-through */
                break;

            case INDICATOR_ON_SCREEN:
            {
                /* Position the Recording Icon */
                int rl_x = 500;
                int rl_y = 40;
                int rl_icon_width=0;

                /* Use the same status as the LVInfo indicator */
                char status[16];
                int rl_color = update_status(status, sizeof(status));
                int len = strlen(status);
                snprintf(status + len, sizeof(status) - len, "               ");

                /* Draw the movie camera icon */
                rl_icon_width = bfnt_draw_char(
                    ICON_ML_MOVIE,
                    rl_x, rl_y,
                    rl_color, NO_BG_ERASE
                );

                /* Display the Status */
                bmp_printf(
                    FONT(FONT_MED, COLOR_WHITE, COLOR_BG_DARK),
                    rl_x+rl_icon_width+5, rl_y+5,
                    status
                );

                /* Additional info over the LVInfo indicator */
                /* (recording speed etc) */
                for (int i = 0; i < num_tasks; ++i)
                {
                    if (writing_time[i])
                    {
                        char msg[64];
                        snprintf(msg, sizeof(msg), "%d.%01dMB/s", speed[i]/10, speed[i]%10);
                        if (idle_time[i])
                        {
                            if (idle_percent[i])
                            {
                                STR_APPEND(msg, ", %d%% idle", idle_percent[i]);
                            }
                            else
                            {
                                STR_APPEND(msg,", %dms idle", idle_time[i]);
                            }
                        }
                        bmp_printf(FONT(FONT_SMALL, COLOR_WHITE, COLOR_BG_DARK),
                                   rl_x + rl_icon_width + 5,
                                   rl_y + 5 + font_med.height + font_small.height * i,
                                   "%s  ", msg);
                    }
                }
            }
        }
    }
}

static void compress_task();
static void crx_status_task(void * unused);

/* Menu entries are looked up by priv instead of by index: inserting an entry (as
 * "Max area" did) silently shifted the hardcoded [2] onto "Aspect ratio". */
static struct menu_entry * raw_menu_entry_by_priv(struct menu_entry *arr, void *priv)
{
    for (struct menu_entry *e = arr; !MENU_IS_EOL(e); e++)
        if ((void *)e->priv == priv) return e;
    return 0;
}

static struct menu_entry raw_video_menu[];
static struct menu_entry raw_recording_menu[];
static struct menu_entry raw_memory_menu[];
static struct menu_entry raw_format_menu[];

/* R8: no task/queue/semaphore creation in MODULE_INIT (it stalls module_load_all()).
 * Do it once, from ShootTask, after the module has loaded. */
static int raw_rec_runtime_inited = 0;

static void raw_rec_runtime_init()
{
    if (raw_rec_runtime_inited) return;


    /* SD scans / card warm-up must not run in MODULE_INIT (skill rule 20):
     * defer to ShootTask, first time raw video is enabled. */
    if ((cam_5d3 || cam_7d2) && is_dir("A:/") && is_dir("B:/"))
    {
        is_card_spanning_possible = 1;
    }
    for (struct menu_entry *e = raw_recording_menu; !MENU_IS_EOL(e); e++)
    {
        if (!is_card_spanning_possible && streq(e->name, "Card Spanning"))
        {
            e->shidden = 1;
            card_spanning = 0;
        }
    }

    if (warm_up)
    {
        NotifyBox(100000, "Card warming up...");
        char warmup_filename[100];
        snprintf(warmup_filename, sizeof(warmup_filename), "%s/warmup.raw", get_dcim_dir());
        FILE* f = FIO_CreateFile(warmup_filename);
        if (f)
        {
            FIO_WriteFile(f, (void*)0x40000000, 8*1024*1024 * (1 << warm_up));
            FIO_CloseFile(f);
            FIO_RemoveFile(warmup_filename);
        }
        NotifyBoxHide();
    }

    /* allocate queue that other modules will fill with blocks to write to the current file */
    mlv_block_queue = msg_queue_create("mlv_block_queue", 100);

    lossless_init();

    settings_sem = create_named_semaphore(NULL, SEM_CREATE_UNLOCKED);
    if (is_card_spanning_possible)
        write_queue_sem = create_named_semaphore("queue_sem", SEM_CREATE_UNLOCKED);

    /* DIGIC X: 0x0F preempts Canon ISP tasks; 0x1C would wait for our writer task (0x19),
     * and frames have to be compressed before the next one arrives */
    ASSERT(((uint32_t)task_create("compress_task", get_digic_version() >= 10 ? 0x18 : 0x1C, 0x1000, compress_task, (void*)0) & 1) == 0);

    static void * status_stack;
    task_create_own_stack("crx_status", 0x1b, 0x2000, crx_status_task, 0, &status_stack);
    raw_rec_runtime_inited = 1;
}

#ifndef PROP_MOVIE_POWER_SAVE_STANDBY_SETTING       /* see raw_standby_lowres_select */
#define PROP_MOVIE_POWER_SAVE_STANDBY_SETTING 0x800000D8
#endif
extern int prop_write_int(unsigned property, int value);

/* FULL_4K after power-on: LiveView was set up before the module could patch it. Switch Canon's
 * "Standby: Low res." on and off: that is another sensor readout, so LiveView is set up twice. If
 * it doesn't help, f4k_why() tells the user to do it with the movie size. */
static REQUIRES(ShootTask)
void f4k_prepare()
{
    static int tried = 0;
    if (!FULL_4K || !RAW_IS_IDLE || RECORDING || gui_menu_shown() || gui_state != GUISTATE_IDLE) return;
    if (!f4k_patched() || !f4k_right_mode()) return;
    if (tried || f4k_ready()) return;

    msleep(1000);       /* LiveView may just be starting */
    if (f4k_ready() || !f4k_right_mode() || !RAW_IS_IDLE || RECORDING || gui_menu_shown()) return;
    tried = 1;

    NotifyBox(8000, "4K full width: LiveView restarts...");
    if (prop_write_int(PROP_MOVIE_POWER_SAVE_STANDBY_SETTING, 1))
    {
        for (int ms = 0; ms < 2000 && !video_mode_standby_low_res; ms += 50) msleep(50);
        msleep(1000);
        prop_write_int(PROP_MOVIE_POWER_SAVE_STANDBY_SETTING, 0);
        for (int ms = 0; ms < 4000 && !f4k_ready(); ms += 50) msleep(50);
    }
    NotifyBox(f4k_ready() ? 3000 : 10000, "4K full width: %s", f4k_ready() ? "ready" : f4k_why());
}

static REQUIRES(ShootTask) EXCLUDES(settings_sem)
unsigned int raw_rec_polling_cbr(unsigned int unused)
{
    extern int ml_started;
    if (raw_video_enabled && ml_started)
    {
        raw_rec_runtime_init();
    }

    if (!compress_mq) return 0;

    if (raw_video_enabled && lv && is_movie_mode()) f4k_prepare();

    raw_lv_request_update();

    /* auto-disable raw video in photo mode or outside LiveView */
    int raw_video_active = raw_video_enabled && lv && is_movie_mode();

    /* when Canon state changes, their memory layout may change too
     * reallocate the memory when this happens */
    static int prev_state = -1;
    static int realloc = 0;
    int current_state =
        (raw_video_active   ? 1 : 0) |      /* force realloc when re-enabling */
        (RECORDING_H264     ? 2 : 0) ;      /* this one can be tricky */
      //(lv_dispsize == 1   ? 4 : 0) ;      /* needed? */

    /* changing video mode or picture quality
     * may also require reallocation
     * squeeze everything here (a bit hackish) */
    current_state ^= (pic_quality << 4);
    current_state ^= (video_mode_resolution << 8);
    current_state ^= (video_mode_fps << 16);
    current_state ^= (video_mode_crop << 24);

    if (current_state != prev_state)
    {
        realloc = 1;
    }
    prev_state = current_state;

    /* caveat: we may get out of LiveView before recording fully stops
     * don't free the resources if the raw video task is still active */
    if (!raw_video_active && RAW_IS_IDLE)
    {
        /* raw video turned off? free any resources we might have got */
        if (shoot_mem_suite || srm_mem_suite)
        {
            gui_uilock(UILOCK_EVERYTHING);
            take_semaphore(settings_sem, 0);
            free_buffers();
            give_semaphore(settings_sem);
            gui_uilock(UILOCK_NONE);
        }
        return 0;
    }

    /* reallocate if no buffer is allocated while idle. This happens on camera when PROP_LV_ACTION isn't defined after stopping recording ("No memory suites" keeps screaming) */
    if (!shoot_mem_suite && !srm_mem_suite && (RAW_IS_IDLE || RAW_IS_PREPARING))
    {
        realloc = 1;
    }

    /* reallocate buffers if needed (only if not recording) */
    if (realloc && (RAW_IS_IDLE || RAW_IS_PREPARING) && gui_state == GUISTATE_IDLE)
    {
        gui_uilock(UILOCK_EVERYTHING);
        take_semaphore(settings_sem, 0);
        realloc_buffers();
        realloc = 0;
        give_semaphore(settings_sem);
        gui_uilock(UILOCK_NONE);
    }

    /* update settings when changing video modes (outside menu) */
    if (RAW_IS_IDLE && !gui_menu_shown())
    {
        refresh_raw_settings(0);
    }
    
    /* update status messages */
    show_recording_status();

    return 0;
}

static void unhack_liveview_vsync(int unused);

static REQUIRES(LiveViewTask)
void FAST hack_liveview_vsync()
{
    if (cam_5d2 || cam_50d)
    {
        /* try to fix pink preview in zoom mode (5D2/50D) */
        if (lv_dispsize > 1 && !get_halfshutter_pressed())
        {
            if (RAW_IS_IDLE)
            {
                /**
                 * This register seems to be raw type on digic 4; digic 5 has it at c0f37014
                 * - default is 5 on 5D2 with lv_save_raw, 0xB without, 4 is lv_af_raw
                 * - don't record this: you will have lots of bad pixels (no big deal if you can remove them)
                 * - don't record lv_af_raw: you will have random colored dots that contain focus info; their position is not fixed, so you can't remove them
                 * - use half-shutter heuristic for clean silent pics
                 * 
                 * Reason for overriding here:
                 * - if you use lv_af_raw, you can no longer restore it when you start recording.
                 * - if you override here, image quality is restored as soon as you stop overriding
                 * - but pink preview is also restored, you can't have both
                 */
                
                *(volatile uint32_t*)0xc0f08114 = 0;
            }
            else
            {
                /**
                 * While recording, we will have pink image
                 * Make it grayscale and bring the shadows down a bit
                 * (these registers will only touch the preview, not the recorded image)
                 */
                *(volatile uint32_t*)0xc0f0f070 = 0x01000100;
                //~ *(volatile uint32_t*)0xc0f0e094 = 0;
                *(volatile uint32_t*)0xc0f0f1c4 = 0xFFFFFFFF;
            }
        }
    }
    
    if (!PREVIEW_HACKED) return;
    
    if (RAW_IS_RECORDING && frame_count == 0)
    {
        for (int channel = 0; channel < 32; channel++)
        {
            /* silence out the EDMACs used for HD and LV buffers */
            int pitch = edmac_get_length(channel) & 0xFFFF;
            if (pitch == vram_lv.pitch || pitch == vram_hd.pitch)
            {
                uint32_t reg = edmac_get_base(channel);
                //printf("Hack %d %x %dx%d\n", channel, reg, shamem_read(reg + 0x10) & 0xFFFF, shamem_read(reg + 0x10) >> 16);
                *(volatile uint32_t *)(reg + 0x10) = shamem_read(reg + 0x10) & 0xFFFF;
            }
        }
    }

    /* note: we are pausing and resuming LiveView at the end anyway
     * so undoing this hack is no longer needed */
}

static REQUIRES(RawRecTask)
void hack_liveview(int unhack)
{
    if (small_hacks)
    {
        /* disable canon graphics (gains a little speed) */
        static int canon_gui_was_enabled;
        if (!unhack)
        {
            canon_gui_was_enabled = !canon_gui_front_buffer_disabled();
            canon_gui_disable_front_buffer();
        }
        else if (canon_gui_was_enabled)
        {
            canon_gui_enable_front_buffer(0);
            canon_gui_was_enabled = 0;
        }

        /* disable auto exposure and auto white balance */
        call("aewb_enableaewb", unhack ? 1 : 0);  /* for new cameras */
        call("lv_ae",           unhack ? 1 : 0);  /* for old cameras */
        call("lv_wb",           unhack ? 1 : 0);
        
        /* change dialog refresh timer from 50ms to 8192ms */
        uint32_t dialog_refresh_timer_addr = /* in StartDialogRefreshTimer */
            cam_50d ? 0xffa84e00 :
            cam_5d2 ? 0xffaac640 :
            cam_5d3_113 ? 0xff4acda4 :
            cam_5d3_123 ? 0xFF4B7648 :
            cam_550d ? 0xFF2FE5E4 :
            cam_600d ? 0xFF37AA18 :
            cam_650d ? 0xFF527E38 :
            cam_6d   ? 0xFF52C684 :
            cam_eos_m ? 0xFF539C1C :
            cam_700d ? 0xFF52BB60 :
            cam_70d ? 0xff558ff0 :
            cam_7d  ? 0xFF345788 :
            cam_60d ? 0xff36fa3c :
            cam_100d ? 0xFF542580 :
            cam_500d ? 0xFF2ABEF8 :
            cam_1100d ? 0xFF373384 :
            /* ... */
            0;
        uint32_t dialog_refresh_timer_orig_instr = 0xe3a00032; /* mov r0, #50 */
        uint32_t dialog_refresh_timer_new_instr  = 0xe3a00a02; /* change to mov r0, #8192 */

        if (dialog_refresh_timer_addr)
        {
            if (!unhack) /* hack */
            {
                struct patch patch =
                {
                    .addr = (uint8_t *)dialog_refresh_timer_addr,
                    .old_value = dialog_refresh_timer_orig_instr,
                    .new_value = dialog_refresh_timer_new_instr,
                    .size = 4,
                    .description = "raw_rec: slow down Canon dialog refresh timer",
                    .is_instruction = 1
                };
                int err = apply_patches(&patch, 1);
                
                if (err)
                {
                    NotifyBox(1000, "Hack error at %x:\nexpected %x, got %x", dialog_refresh_timer_addr, dialog_refresh_timer_orig_instr, *(volatile uint32_t*)dialog_refresh_timer_addr);
                    beep_custom(1000, 2000, 1);
                }
            }
            else /* unhack */
            {
                unpatch_memory(dialog_refresh_timer_addr);
            }
        }
    }
}

static REQUIRES(LiveViewTask) FAST
int choose_next_capture_slot()
{
    /* keep on rolling? */
    /* O(1) */
    if (
        capture_slot >= 0 && 
        capture_slot + 1 < total_slot_count && 
        slots_contiguous(capture_slot, capture_slot + 1) && 
        slots[capture_slot + 1].status == SLOT_FREE &&
        !force_new_buffer
       )
        return capture_slot + 1;

    /* choose a new buffer? */
    /* choose the largest contiguous free section */
    /* O(n), n = total_slot_count */
    int len = 0;
    int prev = -1;              /* previous slot, if it was free */
    int best_len = 0;
    int best_index = -1;
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_FREE)
        {
            if (prev >= 0 && slots_contiguous(prev, i))
            {
                len++;
                if (len > best_len)
                {
                    best_len = len;
                    best_index = i - len + 1;
                }
            }
            else
            {
                len = 1;
                if (len > best_len)
                {
                    best_len = len;
                    best_index = i;
                }
            }
            prev = i;
        }
        else
        {
            len = 0;
            prev = -1;
        }
    }

    /* fixme: */
    /* avoid 32MB writes, they are slower (they require two DMA calls) */
    /* go back a few K and the speed is restored */
    //~ best_len = MIN(best_len, (32*1024*1024 - 8192) / max_frame_size);
    
    force_new_buffer = 0;

    return best_index;
}

static NO_THREAD_SAFETY_ANALYSIS    /* fixme */
void shrink_slot(int slot_index, int new_frame_size)
{
    int i = slot_index;
    if (i < 0)
        return;

    uint32_t old_int = cli();

    /* round to 512 multiples for file write speed - see frame_size_padded */
    int new_size = (VIDF_HDR_SIZE + new_frame_size + 4 + 511) & ~511;
    int dif_size = slots[i].size - new_size;
    ASSERT(dif_size >= 0);

    void * old_end = slots[i].ptr + slots[i].size;
    slots[i].size = new_size;
    slots[i].payload_size = new_frame_size;
    slot_write32(i, offsetof(mlv_vidf_hdr_t, blockSize), new_size);

    /* give the space to the next slots from the same chunk: those already free
     * are shifted, the first reserved one grows until it can hold a full frame */
    for (i++; dif_size > 0 && i < total_slot_count; i++)
    {
        if ((slots[i].status != SLOT_FREE && slots[i].status != SLOT_RESERVED) ||
            slots[i].dram_ch != slots[slot_index].dram_ch ||
            slots[i].ptr != old_end)
        {
            break;
        }

        old_end = slots[i].ptr + slots[i].size;
        slots[i].ptr  -= dif_size;
        slots[i].size += dif_size;

        if (slots[i].size < max_frame_size)
        {
            /* still not big enough */
            break;
        }

        if (slots[i].status == SLOT_RESERVED)
        {
            slots[i].status = SLOT_FREE;
            valid_slot_count++;
        }

        dif_size = slots[i].size - max_frame_size;
        slots[i].size = max_frame_size;
        slots[i].payload_size = max_frame_size - VIDF_HDR_SIZE - 4;
    }

    sei(old_int);
}

static NO_THREAD_SAFETY_ANALYSIS    /* fixme */
void free_slot(int slot_index)
{
    /* this is called from both vsync and raw_rec_task */
    uint32_t old_int = cli();

    int i = slot_index;

    slots[i].status = SLOT_RESERVED;
    slots[i].is_meta = 0;
    valid_slot_count--;

    if (slots[i].size == max_frame_size)
    {
        slots[i].status = SLOT_FREE;
        valid_slot_count++;
        sei(old_int);
        return;
    }

    ASSERT(slots[i].size < max_frame_size);

    /* re-allocate all reserved slots from this chunk to full frames */
    /* the remaining reserved slots will be moved at the end */

    /* find first slot from this chunk */
    while ((i-1 >= 0) &&
           (slots[i-1].status == SLOT_FREE || slots[i-1].status == SLOT_RESERVED) &&
           slots_contiguous(i-1, i))
    {
        i--;
    }
    int start = i;

    /* find last slot from this chunk */
    i = slot_index;
    while ((i+1 < total_slot_count) &&
           (slots[i+1].status == SLOT_FREE || slots[i+1].status == SLOT_RESERVED) &&
           slots_contiguous(i, i+1))
    {
        i++;
    }
    int end = i;

    //printf("Reallocating slots %d...%d.\n", start, end);
    void * start_ptr = slots[start].ptr;
    void * end_ptr = slots[end].ptr + slots[end].size;
    void * ptr = start_ptr;
    for (i = start; i <= end; i++)
    {
        slots[i].ptr = ptr;
        
        if (slots[i].status == SLOT_FREE)
        {
            valid_slot_count--;
        }

        if (ptr + max_frame_size <= end_ptr)
        {
            slots[i].status = SLOT_FREE;
            slots[i].size = max_frame_size;
            valid_slot_count++;
        }
        else
        {
            /* first reserved slot will have non-zero size */
            /* all others 0 */
            slots[i].status = SLOT_RESERVED;
            slots[i].size = end_ptr - ptr;
            ASSERT(slots[i].size < max_frame_size);
        }
        ptr += slots[i].size;
    }

    sei(old_int);
}

static REQUIRES(LiveViewTask)
void FAST pre_record_discard_frame()
{
    /* discard old frames */
    /* also adjust frame_count so all frames start from 1,
     * just like the rest of the code assumes */

    for (int i = 0; i < total_slot_count; i++)
    {
        /* at the moment of this call, there should be no slots in progress */
        ASSERT(slots[i].status != SLOT_CAPTURING);

        /* first frame is "pre_record_first_frame" */
        if (slots[i].status == SLOT_FULL)
        {
            if (slots[i].frame_number == pre_record_first_frame)
            {
                free_slot(i);
                frame_count--;
            }
            else if (slots[i].frame_number > pre_record_first_frame)
            {
                slots[i].frame_number--;
                slot_write32(i, offsetof(mlv_vidf_hdr_t, frameNumber), slots[i].frame_number - 1);
            }
        }
    }
}

static REQUIRES(LiveViewTask)
void FAST pre_record_queue_frames()
{
    /* queue all captured frames for writing */
    /* (they are numbered from 1 to frame_count-1; frame 0 is skipped) */
    /* they are not ordered, which complicates things a bit */
    printf("Pre-rec: queueing frames %d to %d.\n", pre_record_first_frame, frame_count-1);

    int i = 0;
    for (int current_frame = pre_record_first_frame; current_frame < frame_count; current_frame++)
    {
        /* consecutive frames tend to be grouped, 
         * so this loop will not run every time */
        while (slots[i].status != SLOT_FULL || slots[i].frame_number != current_frame)
        {
            INC_MOD(i, total_slot_count);
        }
        
        writing_queue[writing_queue_tail] = i;
        INC_MOD(writing_queue_tail, COUNT(writing_queue));
        INC_MOD(i, total_slot_count);

    }
}

static REQUIRES(LiveViewTask)
void pre_record_discard_frame_if_no_free_slots()
{
    for (int i = 0; i < total_slot_count; i++)
    {
        if (slots[i].status == SLOT_FREE)
        {
            return;
        }
    }

    pre_record_discard_frame();
}

static REQUIRES(LiveViewTask)
void FAST pre_record_vsync_step()
{
    if (raw_recording_state == RAW_RECORDING)
    {
        if (!pre_record_triggered)
        {
            /* return to pre-recording state */
            pre_record_first_frame = frame_count;
            raw_recording_state = RAW_PRE_RECORDING;
            printf("Pre-rec: back to pre-recording (frame %d).\n", pre_record_first_frame);
            /* fall through the next block */
        }
    }

    if (raw_recording_state == RAW_PRE_RECORDING)
    {
        ASSERT(pre_record_num_frames);

        if (!pre_record_first_frame)
        {
            /* start pre-recording (first attempt) */
            pre_record_first_frame = frame_count;
            printf("Pre-rec: starting from frame %d.\n", pre_record_first_frame);
        }

        if (pre_record_triggered)
        {
            /* make sure we have a free slot, no matter what */
            pre_record_discard_frame_if_no_free_slots();

            pre_record_queue_frames();
    
            if (rec_trigger != REC_TRIGGER_HALFSHUTTER_PRE_ONLY)
            {
                /* done, from now on we can just record normally */
                raw_recording_state = RAW_RECORDING;
            }
            else
            {
                /* do not resume recording; just start a new pre-recording "session" */
                /* trick to allow reusing all frames for pre-recording */
                pre_record_triggered = 0;
                pre_record_first_frame = frame_count;
            }
        }
        else if (pre_recording_buffer_full())
        {
            pre_record_discard_frame();
        }
    }
}

#define FRAME_SENTINEL 0xA5A5A5A5 /* for double-checking EDMAC operations */

/* offsets in the slot, see VIDF_HDR_SIZE */
static int frame_end_offset(int slot_index)
{
    return VIDF_HDR_SIZE + ((slots[slot_index].payload_size + 3) & ~3) - 4;
}

static REQUIRES(LiveViewTask)
void frame_add_checks(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    int frame_end = frame_end_offset(slot_index);
    int after_frame = frame_end + 4;
    int last_valid = slots[slot_index].size - 4;
    ASSERT(after_frame <= last_valid);
    slot_write32(slot_index, frame_end, FRAME_SENTINEL);    /* this will be overwritten by EDMAC */
    slot_write32(slot_index, after_frame, FRAME_SENTINEL);  /* this shalt not be overwritten */
}

static void frame_fake_edmac_check(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    slot_write32(slot_index, frame_end_offset(slot_index) + 4, FRAME_SENTINEL);
}

// Returns:
// 1 for success.
// 0 for incomplete.
// -1 for data corruption detected.
static REQUIRES(RawRecTask)
int get_frame_save_status(int slot_index)
{
    ASSERT(slots[slot_index].ptr);
    int frame_end = frame_end_offset(slot_index);
    if (slot_read32(slot_index, frame_end + 4) != FRAME_SENTINEL)
    {
        /* EDMAC overflow */
        return -1;
    }
    
    if (slot_read32(slot_index, frame_end) == FRAME_SENTINEL)
    {
        /* frame not yet complete */
        return 0;
    }
    
    /* looks alright */
    return 1;
}

/* log EDMAC state every X microseconds */
static const int LOG_INTERVAL = 500;

static uint32_t edmac_start_clock = 0;

/* from edmac-memcpy.c */
extern uint32_t edmac_read_chan;
extern uint32_t raw_write_chan;

static uint32_t edmac_read_base;
static uint32_t edmac_wraw_base;
static uint32_t edmac_frame_duration;

static volatile uint32_t edmac_spy_active = 0;

static void FAST edmac_spy_poll(int last_expiry, void* unused)
{
    if (!edmac_spy_active)
    {
        /* finished */
        return;
    }

    /* schedule next call */
    SetHPTimerNextTick(last_expiry, LOG_INTERVAL, edmac_spy_poll, edmac_spy_poll, 0);

    /* this routine requires LCLK enabled */
    // SJE FIXME this MMIO seems the same on 200D and old cams,
    // but it should still be turned into a named constant or something.
    // See usage near string "hSemSio[channel]" by both 200D and 5D3.
    if (!(MEM(0xC0400008) & 0x2))
    {
        return;
    }

    /* both pointers are operating on raw buffer */
    /* make sure read is always in advance of write */
    uint32_t rd = MEM(edmac_read_base + 8);
    uint32_t wr = MEM(edmac_wraw_base + 8);

    /* only check when the channels are operating on raw buffer */
    uint32_t buf = (uint32_t) CACHEABLE(raw_info.buffer);
    uint32_t end = (uint32_t) CACHEABLE(raw_info.buffer) + raw_info.frame_size;
    if (rd < buf || rd > end) return;
    if (wr < buf || wr > end) return;

    /* plot the read and write pointers */
    uint32_t clock = GET_DIGIC_TIMER();
    uint32_t r_active = MEM(edmac_read_base);
    uint32_t w_active = MEM(edmac_wraw_base);
    int x  = 50 + (clock - edmac_start_clock) * 512 / edmac_frame_duration;
    if (x < 0 || x > 700) return;
    int yr = 360 - ((rd - buf) / 128) * 200 / (raw_info.frame_size / 128);
    int yw = 360 - ((wr - buf) / 128) * 200 / (raw_info.frame_size / 128);
    bmp_putpixel(x, yr, r_active ? COLOR_GREEN1 : COLOR_GRAY(50));
    bmp_putpixel(x, yw, w_active ? COLOR_RED : COLOR_BLACK);
}

static void edmac_start_spy()
{
    /* double-check whether we can use single-buffering */
    /* read from raw buffer is done on edmac_read_chan (edmac-memcpy) or 8 (5D3 lossless) */
    /* write to raw buffer is always done on raw_write_chan (EDMAC_RAW_SLURP) */
    edmac_read_base = edmac_get_base(OUTPUT_COMPRESSION ? 8 : edmac_read_chan);
    edmac_wraw_base = edmac_get_base(raw_write_chan);
    int fps = fps_get_current_x1000();
    if (fps == 0)
        return;

    edmac_frame_duration = 1e9 / fps;
    if (show_edmac && !edmac_spy_active && !RAW_IS_IDLE
        && edmac_read_base != 0xffffffff && edmac_wraw_base != 0xffffffff)
    {
        edmac_spy_active = 1;
        SetHPTimerAfterNow(LOG_INTERVAL, edmac_spy_poll, edmac_spy_poll, 0);
    }
}

static void edmac_stop_spy()
{
    edmac_spy_active = 0;
}


static void edmac_cbr_r(void *ctx)
{
}

static void edmac_cbr_w(void *ctx)
{
    edmac_active = 0;
    edmac_copy_rectangle_adv_cleanup();
}

/* ---- CRX -----------------------------------------------------------------
 *
 * compress_task hands the captured frame to Canon's encoder and copies the
 * result, as one CRXV record, into the frame slot. From there it is a frame of
 * variable size like LJ92, so frames captured one after another are next to each
 * other in memory and the writer saves many of them with one large DMA.
 */

static struct
{
    int frames;             /* encoded and stored */
    int bad;                /* encoder or copy error */
    int too_big;            /* did not fit in the slot */
    int late;               /* dropped, the previous frame was still in work */
    int copy_ms_max, copy_ms_sum;
    int total_ms_max;       /* vsync -> done, all frames */
    int64_t size_sum;
    int redirect_checked, redirect_failed;
    int copy_failed[2];     /* first attempts that failed: EDMAC error, wrong data */
    int copy_recovered;     /* ... and worked when repeated */
    int unverified;         /* chunks on DRAM Ch3, the CPU cannot compare them */
    int bad_frame;          /* the first one */
    const char * bad_reason;
} crx_stat;

static int crx_clip_active = 0;     /* craw_crx_start was called for this clip */
static const char * crx_error = "none";     /* last lost frame */
static char crx_error_text[48];             /* for reasons with numbers */
static char crx_copy_error[160];            /* first failed copy of the clip */
static struct crx_status crx_status;
static struct write_log write_log;
static volatile int crx_done;               /* frames that left compress_task, good or bad */

static void crx_step(int step)
{
    crx_status.step_ms = get_ms_clock();
    crx_status.step = step;
}

static void rec_step(int step)
{
    crx_status.rec_ms = get_ms_clock();
    crx_status.rec = step;
}

static uint32_t crx_cmp1[CRAW_CRX_MAX_CMP1 / 4];    /* main header of the last frame */
static int crx_cmp1_size;

/* wait until the sensor has finished a frame */
static void crx_tail_pause()
{
    uint32_t t0 = get_us_clock();
    while ((uint32_t) get_us_clock() - t0 < 50) { }
}
#define CRX_TAIL_NOW()   ((uint32_t) get_us_clock())
#define CRX_TAIL_PAUSE() crx_tail_pause()
#include "crx_tail.h"
#include "crx_sync.h"
static struct crx_tail crx_tail;
#define CRX_MAX_TIMEOUTS 5          /* incomplete frames in a row that end the clip */

#define CRX_AL64(x) (((x) + 63) & ~63)

/* Copy one encoder buffer to `offset` in the slot. The copy may run past the end,
 * by less than CRX_COPY_LINE bytes and never past `limit`: whatever comes next in
 * the slot is written later. Returns 0 on success. */
#define CRX_COPY_LINE 4096
static int crx_cpu_copy = 0;        /* EDMAC failed the test in crx_clip_start */
static int crx_verify_all = 0;      /* compare the whole buffer, not only its ends */
static int crx_copy(int slot_index, int offset, int limit, uint64_t src, int size)
{
    uint64_t dst = slot_ibus(slot_index, offset);
    if (!slots[slot_index].dram_ch)
    {
        dst = exmem_cpu_to_ibus(slots[slot_index].ptr + offset);
    }

    if (!dst || (src & 3))
    {
        return 1;
    }

    /* the "Sub" header is in CPU memory, maybe not at a multiple of 8 */
    const volatile uint32_t *cpu = crx_cpu_copy || (src & 7) ? craw_crx_cpu(src) : 0;
    if (!cpu && (src & 7))
    {
        return 1;
    }
    if (cpu)
    {
        for (int i = 0; i < (size + 3) / 4; i++)
        {
            slot_write32(slot_index, offset + i * 4, cpu[i]);
        }
        return 0;
    }

    int lines = (size + CRX_COPY_LINE - 1) / CRX_COPY_LINE;
    if (offset + lines * CRX_COPY_LINE > limit)
    {
        lines = size / CRX_COPY_LINE;
    }

    int done = lines * CRX_COPY_LINE;
    if (lines && edmac_copy_rectangle_ibus(dst, src, CRX_COPY_LINE, 0, 0,
                                           CRX_COPY_LINE, 0, 0, CRX_COPY_LINE, lines) != 0)
    {
        return 1;
    }
    if (done >= size)
    {
        return 0;
    }

    return edmac_copy_rectangle_ibus(dst + done, src + done, 64, 0, 0,
                                     64, 0, 0, 64, CRX_AL64(size - done) / 64);
}

/* first and last word of an encoder buffer arrived in the slot? */
static int crx_copy_verify(int slot_index, int offset, uint64_t src, int size)
{
    const volatile uint32_t *cpu = craw_crx_cpu(src);
    int last = (size - 1) & ~3;
    if (!cpu)
    {
        crx_stat.unverified++;
        return 1;
    }
    if (crx_verify_all)
    {
        /* 32768 words at most; an odd step reaches all positions in a line */
        int step = (size / 4 / 32768 + 1) | 1;
        for (int i = 0; i <= last / 4; i += step)
        {
            if (slot_read32(slot_index, offset + i * 4) != cpu[i]) return 0;
        }
    }
    return slot_read32(slot_index, offset) == cpu[0] &&
           slot_read32(slot_index, offset + last) == cpu[last / 4];
}

/* Copy and check, with a second attempt: the encoder keeps its buffer until we
 * release it, so a failed transfer does not have to cost the frame. */
static int crx_copy_checked(int slot_index, int offset, int limit, uint64_t src, int size)
{
    for (int attempt = 0; attempt < 2; attempt++)
    {
        int wrong_data = 0;
        if (crx_copy(slot_index, offset, limit, src, size) == 0)
        {
            if (crx_copy_verify(slot_index, offset, src, size))
            {
                crx_stat.copy_recovered += attempt;
                return 1;
            }
            wrong_data = 1;
        }

        crx_error = wrong_data ? "copy from encoder: wrong data" : "copy from encoder: EDMAC error";
        if (attempt == 0)
        {
            crx_stat.copy_failed[wrong_data]++;
            if (!crx_copy_error[0])
            {
                const char * edmac = wrong_data ? 0 : edmac_memcpy_dx_error();
                snprintf(crx_copy_error, sizeof(crx_copy_error), "first copy error: frame %d, %s\n",
                         slots[slot_index].frame_number - 1, edmac ? edmac : crx_error);
            }
        }
    }
    return 0;
}

static void crx_count_frame(int size, int copy_start_ms)
{
    int ms = get_ms_clock() - copy_start_ms;
    crx_stat.frames++;
    crx_stat.copy_ms_sum += ms;
    crx_stat.copy_ms_max = MAX(crx_stat.copy_ms_max, ms);
    crx_stat.size_sum += size;
    measured_compression_ratio = MAX(1, (size/128) * 100 / (frame_size_uncompressed/128));
}

/* The rest of crx_compress_frame for .CRM: the slot gets the frame as it is in the file,
 * see crm_rec.h. The chunks follow each other without padding; they are multiples of 8
 * bytes, and so are all addresses. */
static int crm_store_frame(int slot_index, const struct craw_crx_frame *f, int limit)
{
    int end = CRM_FRAME_CRX;
    for (int i = 0; i < f->n; i++)
    {
        end += f->chunk_size[i];
        if (f->chunk_size[i] % 8 && i < f->n - 1)
        {
            snprintf(crx_error_text, sizeof(crx_error_text), "piece %d of %d has %d bytes", i, f->n, f->chunk_size[i]);
            crx_error = crx_error_text;
            return CRAW_CRX_BAD_FRAME;
        }
    }
    if (end > limit)
    {
        crx_error = "frame too large";
        crx_stat.too_big++;
        return CRAW_CRX_BAD_FRAME;
    }

    const void * prefix = crm_rec_prefix(slots[slot_index].frame_number - 1);
    int ok = crx_copy_checked(slot_index, 0, limit, exmem_cpu_to_ibus(prefix), CRM_FRAME_CRX);
    int offset = CRM_FRAME_CRX;
    for (int i = 0; ok && i < f->n; i++)
    {
        crx_step(CRX_STEP_COPY + i);
        ok = crx_copy_checked(slot_index, offset, limit, f->chunk_ibus[i], f->chunk_size[i]);
        offset += f->chunk_size[i];
    }
    if (!ok) return CRAW_CRX_BAD_FRAME;

    slot_crx_bytes[slot_index] = end - CRM_FRAME_CRX;
    return end - VIDF_HDR_SIZE;     /* what shrink_slot expects */
}

/* Compress the frame from a full-size buffer into a slot.
 * Returns the size of the CRXV record, or CRAW_CRX_BAD_FRAME / CRAW_CRX_DEAD. */
static int crx_compress_frame(int slot_index, void * fullsize_buffer, int timeout_ms)
{
    /* static: too big for the stack of compress_task. The other caller is crx_clip_start,
     * before the clip, when compress_task has nothing to do. */
    static struct craw_crx_frame f;
    int limit = slots[slot_index].size - 4;     /* room for the EDMAC check */

    uint64_t src = exmem_cpu_to_ibus(fullsize_buffer);
    if (!src)
    {
        crx_error = "raw buffer address";
        return CRAW_CRX_DEAD;
    }
    src += crop_y() * raw_info.pitch + crop_x() * BPP / 8;

    crx_step(CRX_STEP_ENCODE);
    int rc = craw_crx_encode(src, &f, timeout_ms);
    crx_step(CRX_STEP_RELEASE);
    if (rc != CRAW_CRX_OK)
    {
        crx_error = craw_crx_error();
        crx_stat.bad++;
        return rc;
    }

    int t1 = get_ms_clock();

    const volatile uint32_t *cmp1 = craw_crx_cpu(f.hdr_ibus);
    crx_cmp1_size = cmp1 ? f.hs : 0;
    for (int i = 0; i < crx_cmp1_size / 4; i++)
    {
        crx_cmp1[i] = cmp1[i];
    }
    int ok = cmp1 && craw_crx_check_cmp1((const uint8_t *) crx_cmp1, f.hs);
    if (!ok)
    {
        snprintf(crx_error_text, sizeof(crx_error_text), "CMP1 header %d bytes, starts %08x", f.hs, crx_cmp1[0]);
        crx_error = crx_error_text;
    }

    if (crm_clip)
    {
        if (ok && crx_verify_all && !crm_rec_set_cmp1(cmp1, f.hs))
        {
            snprintf(crx_error_text, sizeof(crx_error_text), "CMP1 header not for CRM, %d bytes", f.hs);
            crx_error = crx_error_text;
            ok = 0;
        }
        int size = ok ? crm_store_frame(slot_index, &f, limit) : CRAW_CRX_BAD_FRAME;
        crx_step(CRX_STEP_RELEASE);
        craw_crx_release();
        if (size < 0)
        {
            crx_stat.bad++;
            return size;
        }
        crx_count_frame(size, t1);
        return size;
    }

    if (f.n > CRAW_CRX_HDR_CHUNKS)
    {
        craw_crx_release();
        crx_error = "too many chunks for MLV, use .CRM";
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    int offset = VIDF_HDR_SIZE + CRAW_CRX_HDR_SIZE;
    int end = offset + CRX_AL64(f.hs);
    for (int i = 0; i < f.n; i++)
    {
        end += CRX_AL64(f.chunk_size[i]);
    }

    if (end > limit)
    {
        craw_crx_release();
        crx_error = "frame too large";
        crx_stat.too_big++;
        return CRAW_CRX_BAD_FRAME;
    }

    /* fixed header and CMP1 header with the CPU */
    uint32_t header[CRAW_CRX_HDR_SIZE / 4];
    craw_crx_pack_header(&f, header);
    for (int i = 0; i < (int) COUNT(header); i++)
    {
        slot_write32(slot_index, VIDF_HDR_SIZE + i * 4, header[i]);
    }

    for (int i = 0; ok && i < (int) CRX_AL64(f.hs) / 4; i++)
    {
        slot_write32(slot_index, offset + i * 4, i * 4 < (int) f.hs ? cmp1[i] : 0);
    }
    offset += CRX_AL64(f.hs);

    /* the bitstream with EDMAC */
    for (int i = 0; ok && i < f.n; i++)
    {
        crx_step(CRX_STEP_COPY + i);
        ok = crx_copy_checked(slot_index, offset, limit, f.chunk_ibus[i], f.chunk_size[i]);
        offset += CRX_AL64(f.chunk_size[i]);
    }

    craw_crx_release();

    if (!ok)
    {
        crx_stat.bad++;
        return CRAW_CRX_BAD_FRAME;
    }

    int size = end - VIDF_HDR_SIZE;
    crx_count_frame(size, t1);
    return size;
}

/* a word in the crop window of a full-size buffer; x and y relative to the crop */
static volatile uint32_t * crx_crop_word(int fullsize_index, int x, int y)
{
    return (volatile uint32_t *) (((uint32_t) UNCACHEABLE(fullsize_buffers[fullsize_index]) +
        (crop_y() + y) * raw_info.pitch + (crop_x() + x) * BPP / 8) & ~3);
}

/* the last word the encoder reads (res_x is a multiple of 32 pixels) */
static volatile uint32_t * crx_tail_mark(int fullsize_index)
{
    return crx_crop_word(fullsize_index, res_x, res_y - 1) - 1;
}

/* both indexes mean the same buffer without double buffering */
static int crx_tail_index(int fullsize_index)
{
    return fullsize_buffers[0] == fullsize_buffers[1] ? 0 : fullsize_index;
}

/* from vsync */
static void crx_redirect(int fullsize_index)
{
    raw_lv_redirect_edmac(fullsize_buffers[fullsize_index]);
    crx_tail_capture(&crx_tail, crx_tail_index(fullsize_index));
}

/* Double buffering relies on raw_lv_redirect_edmac. Mark the middle of our buffer
 * before the clip: if the first frame that should be there did not overwrite the
 * mark, the redirection does not work in this mode. */
static volatile uint32_t * crx_redirect_mark()
{
    return crx_crop_word(0, res_x / 2, res_y / 2);
}

static int crx_redirect_ok(int fullsize_index)
{
    if (crx_stat.redirect_checked || fullsize_index != 0 || fullsize_buffers[0] == fullsize_buffers[1])
    {
        return 1;
    }

    crx_stat.redirect_checked = 1;
    if (*crx_redirect_mark() != CRX_TAIL_MARK)
    {
        return 1;
    }

    /* go on with Canon's buffer only */
    crx_stat.redirect_failed = 1;
    crx_error = "double buffering does not work";
    fullsize_buffers[0] = fullsize_buffers[1];
    crx_tail.writes[0] = crx_tail.writes[1] = 2;
    crx_tail.timeouts_in_row = 0;
    return 0;
}

/* ---- RAW frames from the interrupt at the end of the sensor DMA, see crx_sync.h ----
 *
 * Canon's Mem1WritePath.c calls the function at state+0x70 at the end of each frame of
 * the RAW DMA (0xE0366D24) with the word at +0x3C as argument, normally the imager's
 * imagerMem1PathWrDmacCompleteCBR (0xE034DF8E). In its VD interrupt it programs the DMA
 * for the next frame from the address at +0x80 (0xE0366F4E, 0xE03671F8). The chunk of
 * memory behind that address belongs to Mem1WritePath alone and is larger than a frame.
 */
#define RAWP_STATE          0x16078
#define RAWP_ACTIVE         0x04    /* DMA set up */
#define RAWP_RING           0x44    /* Canon's own multi-frame mode */
#define RAWP_CHUNK_SIZE     0x38
#define RAWP_WIDTH          0x58
#define RAWP_DONE_CBR       0x70
#define RAWP_BASE           0x80    /* u64 IBus */
#define RAWP(ofs)           (*(volatile uint32_t *)(RAWP_STATE + (ofs)))
#define RAWP_BASE64         (*(volatile uint64_t *)(RAWP_STATE + RAWP_BASE))

#define CRX_MSG_FRAME       0x40000000  /* for compress_task: | index of the full-size buffer */

static struct crx_sync crx_sync;
static volatile int crx_sync_on;            /* frames come from the interrupt, not from vsync */
static volatile int crx_sync_hooked;
static volatile int crx_sync_accept;        /* give Canon our buffers */
static volatile int crx_sync_lost;          /* Canon has set up another buffer */
static uint64_t crx_sync_ibus[CRX_SYNC_MAX];
static volatile uint64_t crx_sync_base;     /* what we wrote last */
static void (*crx_sync_next_cbr)(void *);
static uint32_t crx_sync_seen;              /* seq of the last frame that was processed */
static uint32_t crx_sync_check_seq;         /* for crx_sync_check */
static int crx_sync_check_ms;
static const char * crx_sync_why = "not used";

/* FULL_4K: the same as crx_sync_on, but the frames come from f4k.c, which has its own buffers */
static int f4k_on;

/* from Canon's task */
static void f4k_frame_ready(int buffer)
{
    msg_queue_post(compress_mq, CRX_MSG_FRAME | buffer);
}

static void * crx_source_buffer(int i)      { return f4k_on ? f4k_buffer(i) : fullsize_buffers[i]; }
static uint32_t crx_source_frames()         { return f4k_on ? f4k_frames() : crx_sync.seq; }
static uint32_t crx_source_number(int i)    { return f4k_on ? f4k_number(i) : crx_sync.busy_seq; }

static void crx_source_release(int i)
{
    if (f4k_on) f4k_release(i);
    else crx_sync.busy = -1;
}

/* interrupt context */
static void crx_frame_done_cbr(void * arg)
{
    if (crx_sync_hooked && !crx_sync_lost)
    {
        if (RAWP_BASE64 != crx_sync_base)
        {
            crx_sync_lost = 1;
        }
        else if (crx_sync_accept)
        {
            int done = crx_sync_frame_done(&crx_sync, crx_sync_on && RAW_IS_RECORDING && !buffer_full);
            crx_sync_base = crx_sync_ibus[crx_sync.target];
            RAWP_BASE64 = crx_sync_base;
            if (done >= 0)
            {
                msg_queue_post(compress_mq, CRX_MSG_FRAME | done);
            }
        }
        else
        {
            crx_sync.seq++;
        }
    }

    if (crx_sync_next_cbr) crx_sync_next_cbr(arg);
}

static void crx_sync_wait(uint32_t frames, int timeout_ms)
{
    uint32_t seq = crx_sync.seq;
    for (int t = 0; t < timeout_ms && crx_sync.seq - seq < frames && !crx_sync_lost; t += 10)
    {
        msleep(10);
    }
}

/* Canon gets the old buffer back, and nothing is written to ours any more. */
static void crx_sync_stop()
{
    crx_sync_on = 0;
    if (f4k_on)
    {
        f4k_stop();
        f4k_on = 0;
    }
    if (!crx_sync_hooked)
    {
        return;
    }

    crx_sync_accept = 0;
    uint32_t old_int = cli();
    if (!crx_sync_lost && RAWP_BASE64 == crx_sync_base)
    {
        crx_sync_base = crx_sync_ibus[1];
        RAWP_BASE64 = crx_sync_base;
    }
    sei(old_int);

    /* two frames may still go to the old addresses */
    crx_sync_wait(3, 250);

    if (RAWP(RAWP_DONE_CBR) == (uint32_t) crx_frame_done_cbr)
    {
        RAWP(RAWP_DONE_CBR) = (uint32_t) crx_sync_next_cbr;
    }
    crx_sync_hooked = 0;
}

/* Returns 1 if the frames come from the interrupt now. If not, vsync is used as before. */
static REQUIRES(settings_sem)
int crx_sync_start()
{
    uint8_t * canon = fullsize_buffers[1];
    int frame_size = raw_info.pitch * raw_info.height;
    int n = 2;

    crx_sync_on = crx_sync_accept = crx_sync_lost = 0;
    crx_sync_seen = 0;
    crx_sync_check_ms = 0;
    fullsize_buffers[2] = 0;
    crx_sync_init(&crx_sync, n, 1);

    if (fullsize_buffers[0] == fullsize_buffers[1])
    {
        crx_sync_why = "no second buffer";
        return 0;
    }
    crx_sync_ibus[0] = exmem_cpu_to_ibus(fullsize_buffers[0]);
    crx_sync_ibus[1] = exmem_cpu_to_ibus(canon);
    if (RAWP(RAWP_ACTIVE) != 1 || RAWP(RAWP_RING) != 0 || (int) RAWP(RAWP_WIDTH) != raw_info.width ||
        !crx_sync_ibus[0] || !crx_sync_ibus[1] || RAWP_BASE64 != crx_sync_ibus[1])
    {
        crx_sync_why = "unexpected RAW DMA state";
        return 0;
    }

    /* the rest of Canon's memory, if there is room for another frame */
    int offset = (frame_size + 2 * raw_info.pitch + 63) & ~63;
    uint64_t third = exmem_cpu_to_ibus(canon + offset);
    if (offset + frame_size <= (int) RAWP(RAWP_CHUNK_SIZE) &&
        third == crx_sync_ibus[1] + offset &&
        exmem_cpu_to_ibus(canon + offset + frame_size - 1) == third + frame_size - 1)
    {
        fullsize_buffers[2] = canon + offset;
        crx_sync_ibus[2] = third;
        n = 3;
    }

    crx_sync_init(&crx_sync, n, 1);
    for (int i = 0; i < n; i++)
    {
        /* near the last line, in the black border on the left: outside of any crop */
        crx_sync.mark[i] = (volatile uint32_t *) (((uint32_t) UNCACHEABLE(fullsize_buffers[i]) +
            (raw_info.height - 4) * raw_info.pitch + 16) & ~3);
    }

    crx_sync_next_cbr = (void *) RAWP(RAWP_DONE_CBR);
    crx_sync_base = crx_sync_ibus[1];
    crx_sync_hooked = 1;
    RAWP(RAWP_DONE_CBR) = (uint32_t) crx_frame_done_cbr;

    /* no interrupt, no change of the buffers */
    crx_sync_wait(2, 300);
    if (crx_sync.seq < 2)
    {
        crx_sync_why = "no interrupt";
        crx_sync_stop();
        return 0;
    }

    crx_sync_accept = 1;
    crx_sync_wait(8, 500);
    if (crx_sync_lost || crx_sync.now + crx_sync.next < 4)
    {
        crx_sync_why = crx_sync_lost ? "buffer changed by Canon" : "buffers not used";
        crx_sync_stop();
        return 0;
    }

    crx_sync_why = "ok";
    crx_sync_on = 1;
    return 1;
}

/* from compress_task: a complete frame, choose a slot for it */
static void process_frame(int next_fullsize_buffer_pos);
static void crx_sync_process(int fullsize_index)
{
    if (crx_sync_on && RAW_IS_RECORDING && !buffer_full)
    {
        /* Lost frames leave a gap in the numbers. Pre-recorded frames have to be
         * numbered without gaps. */
        uint32_t number = crx_source_number(fullsize_index);
        int lost = crx_sync_seen ? number - crx_sync_seen - 1 : 0;
        crx_sync_seen = number;
        if (frame_count > 0 && raw_recording_state != RAW_PRE_RECORDING)
        {
            frame_count += lost;
            crx_stat.late += lost;
        }

        crx_tail.vsync_us = get_us_clock();
        process_frame(fullsize_index);
        if (edmac_active)
        {
            return;     /* the slot follows as the next message */
        }
    }
    crx_source_release(fullsize_index);
}

/* from vsync, during recording: do the frames still arrive? */
static void crx_sync_check()
{
    int now = get_ms_clock();

    /* f4k: frames that were written; LiveView alone goes on without them */
    uint32_t seq = f4k_on ? crx_sync_seen : crx_sync.seq;

    if (seq != crx_sync_check_seq || !crx_sync_check_ms)
    {
        crx_sync_check_seq = seq;
        crx_sync_check_ms = now;
    }
    else if (now - crx_sync_check_ms > 1000)
    {
        DBG_REASON(crx_sync_lost && !f4k_on ? "RAW buffer changed by Canon" : "no more RAW frames");
        crx_no_frames = 1;
        raw_recording_state = RAW_FINISHING;
    }
}

/* from compress_task: one frame, already in a slot marked as SLOT_CAPTURING */
static void crx_process_slot(int slot_index, int fullsize_index)
{
    int size = CRAW_CRX_BAD_FRAME;
    int late = crx_stat.late;
    int sync = crx_sync_on;

    /* first let the sensor finish this frame */
    int complete = sync || crx_tail_wait(&crx_tail, crx_tail_index(fullsize_index), crx_tail_mark(fullsize_index));

    if (sync || crx_redirect_ok(fullsize_index))
    {
        if (complete)
        {
            size = crx_compress_frame(slot_index, crx_source_buffer(fullsize_index), 1000);
        }
        else
        {
            crx_error = "sensor data incomplete";
            crx_stat.bad++;
            if (crx_tail.timeouts_in_row >= CRX_MAX_TIMEOUTS)
            {
                size = CRAW_CRX_DEAD;
            }
        }
    }

    if (sync)
    {
        if (!f4k_on && crx_sync.torn && size > 0)
        {
            crx_error = "overwritten by the next frame";
            crx_stat.bad++;
            size = CRAW_CRX_BAD_FRAME;
        }
    }
    else
    {
        /* The buffer is ours until edmac_active is cleared: mark it for its next frame.
         * Without double buffering, a frame that came in meanwhile is still being written
         * to it and would remove the mark too early: the mark does not count then. */
        crx_tail_arm(&crx_tail, crx_tail_index(fullsize_index), crx_tail_mark(fullsize_index));
        if (fullsize_buffers[0] == fullsize_buffers[1] && late != crx_stat.late)
        {
            crx_tail.writes[0] = 2;
        }
    }

    /* all frames, also the lost ones */
    int ms = ((uint32_t) get_us_clock() - crx_tail.vsync_us) / 1000;
    crx_stat.total_ms_max = MAX(crx_stat.total_ms_max, ms);

    crx_step(CRX_STEP_STORE);
    if (size > 0)
    {
        shrink_slot(slot_index, size);
        if (crm_clip) slot_write32(slot_index, 4, 0);   /* no VIDF header: undo blockSize */
        frame_fake_edmac_check(slot_index);
        return;
    }

    if (!crx_stat.bad_reason)
    {
        crx_stat.bad_frame = slots[slot_index].frame_number - 1;
        crx_stat.bad_reason = crx_error;
    }

    /* no image data: leave a small empty block, to be skipped by all MLV readers */
    uint32_t null_tag;
    memcpy(&null_tag, "NULL", 4);
    slots[slot_index].is_meta = 1;
    slot_write32(slot_index, 0, null_tag);
    shrink_slot(slot_index, 512 - VIDF_HDR_SIZE - 4);

    if (size == CRAW_CRX_DEAD)
    {
        NotifyBox(5000, "CRX: %s", crx_error);
        DBG_REASON(crx_error);
        buffer_full = 1;
    }
}

/* Canon's auto power off during a clip. ML's powersave_prohibit() does nothing on the R8:
 * the property is not in the port's write list. Canon's GUI sends the same values to the same
 * property (0xE08272AC): 2 prohibit, 1 permit, counted by MainFrame (0xE01433FE), which passes
 * the first and the last one on as 0x80030009. So each prohibit needs exactly one permit. */
static int r8_awake = 0;

static void r8_keep_awake(int on)
{
    if (!crx_supported || on == r8_awake) return;
    int value = on ? 2 : 1;
    prop_request_change_unfiltered(PROP_ICU_AUTO_POWEROFF, &value, 4);
    r8_awake = on;
}

/* Shows the state of a CRX clip on the LCD, and ends it if compress_task hangs. Below the
 * priority of both other tasks. It only reads their notes and never waits for them. */
static void crx_status_task(void * unused)
{
    static char stopped[96];
    struct crx_watch watch = { 0, 0 };
    int last_clip = 0;

    TASK_LOOP
    {
        msleep(200);
        int now = get_ms_clock();
        int clip = crx_clip_active && !RAW_IS_IDLE;
        if (clip && !last_clip) stopped[0] = 0;
        last_clip = clip;

        char step[8];
        int s = crx_status.step, r = crx_status.rec;
        crx_step_text(s, step);
        if (crx_watch_stuck(&watch, clip && RAW_IS_RECORDING && !buffer_full, crx_done, now))
        {
            snprintf(stopped, sizeof(stopped), "no frames for %d ms, step %s since %d ms, RAW DMA frame %d",
                     now - watch.since, step, now - crx_status.step_ms, crx_source_frames());
            DBG_REASON(stopped);
            crx_no_frames = 1;
            crx_stuck = edmac_active;
            raw_recording_state = RAW_FINISHING;
        }
        if (!clip || gui_menu_shown() || !crx_status_lcd) continue;

        bmp_printf(FONT_MED, 30, 60, "%ds DMA %d enc %d written %d free %d late %d bad %d  ",
                   (now - write_log.start_ms) / 1000, crx_source_frames(), crx_stat.frames, dbg_frames_written,
                   count_free_slots(), crx_stat.late, crx_stat.bad);
        bmp_printf(FONT_MED, 30, 80, "%s%s %d ms | %s %d KB %d ms | copy err %d  ",
                   stopped[0] ? "STOPPED " : "", step, s ? now - crx_status.step_ms : 0,
                   rec_step_name[r], crx_status.write_kb, r ? now - crx_status.rec_ms : 0,
                   crx_stat.copy_failed[0] + crx_stat.copy_failed[1]);
    }
}

static void compress_task()
{
    ASSERT(compress_mq == 0);
    compress_mq = msg_queue_create("compress_mq", 10);
    ASSERT(compress_mq);

    /* fixme: setting size 0x41a100, 0x41a200 or nearby value results in lockup, why?! */
    /* fixme: will overflow if the input data is not a valid image */

    /* run forever */
    while (1)
    {
        uint32_t msg;
        msg_queue_receive(compress_mq, (struct event**)&msg, 0);

        if (msg == (uint32_t) INT_MAX)
        {
            /* start recording */

            if (OUTPUT_COMPRESSION == 0)
            {
                /* get exclusive access to our edmac channels */
                edmac_memcpy_res_lock();
                printf("EDMAC copy resources locked.\n");
            }

            edmac_start_spy();

            continue;
        }

        if (msg == (uint32_t) INT_MIN)
        {
            /* stop_recording */

            if (OUTPUT_COMPRESSION == 0)
            {
                /* exclusive edmac access no longer needed */
                edmac_memcpy_res_unlock();
                printf("EDMAC copy resources unlocked.\n");
            }

            edmac_stop_spy();

            continue;
        }

        if ((msg & ~0xF) == CRX_MSG_FRAME)
        {
            crx_sync_process(msg & 0xF);
            continue;
        }

        int slot_index = msg & 0xFFFF;
        if (slot_index < 0)
            continue;

        int fullsize_index = msg >> 16;

        /* we must receive a slot marked as "capturing in progress" */
        ASSERT(slots[slot_index].status == SLOT_CAPTURING);
        ASSERT(slots[slot_index].ptr);

        if (OUTPUT_CRX)
        {
            crx_process_slot(slot_index, fullsize_index);
            slots[slot_index].status = SLOT_FULL;
            edmac_active = 0;
            crx_done++;
            crx_step(CRX_STEP_IDLE);
            crx_source_release(fullsize_index);
            continue;
        }

        void* out_ptr = slots[slot_index].ptr + VIDF_HDR_SIZE;
        void* fullSizeBuffer = fullsize_buffers[fullsize_index];

        edmac_start_clock = GET_DIGIC_TIMER();

        if (OUTPUT_COMPRESSION)
        {
            ASSERT(!slots[slot_index].dram_ch);     /* alloc_dram3 skips compressed output */

            /* PackMem appears to require stricter memory alignment */
            ASSERT(((uint32_t)out_ptr & 0x3F) == 0);
            ASSERT((max_frame_size & 0xFFF) == 0);
            struct memSuite * outSuite = CreateMemorySuite(out_ptr, max_frame_size, 0);
            ASSERT(outSuite);

            int compressed_size = lossless_compress_raw_rectangle(
                outSuite, fullSizeBuffer,
                raw_info.width, (skip_x + 7) & ~7, skip_y & ~1,
                res_x, res_y
            );

            /* only report compression errors while recording
             * some of them appear during video mode switches
             * unlikely to cause actual trouble - silence them for now */
            if (compressed_size < 0 && !RAW_IS_IDLE)
            {
                printf("Compression error %d at frame %d\n", compressed_size, frame_count-1);
                ASSERT(0);
            }

            DeleteMemorySuite(outSuite);

            if (1)
            {
                if (compressed_size >= frame_size_uncompressed)
                {
                    printf("\nCompressed size higher than uncompressed - corrupted frame?\n");
                    printf("Please reboot, then decrease vertical resolution in crop_rec menu.\n\n");
                    buffer_full = 1;
                    ASSERT(0);
                }
                else if (compressed_size > max_frame_size - VIDF_HDR_SIZE - 4)
                {
                    printf("Compressed size too high - too much detail or noise?\n");
                    printf("Consider using uncompressed 10/12-bit.");
                    buffer_full = 1;
                    ASSERT(0);
                }

                /* resize frame slots on the fly, to compressed size */
                if (!RAW_IS_IDLE)
                {
                    shrink_slot(slot_index, MIN(compressed_size, max_frame_size - VIDF_HDR_SIZE - 4));
                }
                
                /* our old EDMAC check assumes frame sizes known in advance - not the case here */
                frame_fake_edmac_check(slot_index);
            }

            if (compressed_size > 0)
            {
                measured_compression_ratio = (compressed_size/128) * 100 / (frame_size_uncompressed/128);
            }
        }
        else if (slots[slot_index].dram_ch)
        {
            /* DRAM Ch3 slot: same crop, IBus addresses (blocking) */
            edmac_active = 1;
            if (edmac_copy_rectangle_ibus(
                    slot_ibus(slot_index, VIDF_HDR_SIZE), exmem_cpu_to_ibus(fullSizeBuffer),
                    raw_info.pitch, (skip_x + 7)/8*BPP, skip_y/2*2,
                    res_x * BPP/8, 0, 0,
                    res_x * BPP/8, res_y) == 0)
            {
                edmac_cbr_r(NULL);
                edmac_cbr_w(NULL);
            }
            /* on error edmac_active stays set: next frame stops with "EDMAC timeout" */
        }
        else
        {
            edmac_active = 1;
            edmac_copy_rectangle_cbr_start(
                (void*)out_ptr, fullSizeBuffer,
                raw_info.pitch, (skip_x + 7)/8*BPP, skip_y/2*2,
                res_x * BPP/8, 0, 0,
                res_x * BPP/8, res_y,
                &edmac_cbr_r, &edmac_cbr_w, NULL
            );
        }
        
        /* mark it as completed */
        slots[slot_index].status = SLOT_FULL;
    }
}

static REQUIRES(LiveViewTask) FAST
void process_frame(int next_fullsize_buffer_pos)
{
    /* skip the first frame(s) */
    if (frame_count <= 0)
    {
        frame_count++;
        return;
    }

    /* some modules may do some specific stuff right when we started recording */
    if (frame_count == 1)
    {
        mlv_rec_call_cbr(MLV_REC_EVENT_STARTED, NULL);
    }

    /* other modules can ask for some frames to skip, e.g. for syncing audio */
    if (skip_frames > 0)
    {
        skip_frames--;
        return;
    }
    
    if (edmac_active)
    {
        /* EDMAC too slow */
        NotifyBox(2000, "EDMAC timeout.");
        DBG_REASON("EDMAC timeout");
        buffer_full = 1;
        return;
    }
    
    pre_record_vsync_step();
    
    /* where to save the next frame? */
    capture_slot = choose_next_capture_slot(capture_slot);

    if (capture_slot < 0 && raw_recording_state == RAW_PRE_RECORDING)
    {
        /* pre-recording? we can just discard frames as needed */
        do
        {
            pre_record_discard_frame();
            capture_slot = choose_next_capture_slot();
            skipped_frames++;
        }
        while (capture_slot < 0);
        bmp_printf(FONT_MED, 50, 50, "Skipped %d frames", skipped_frames);
    }

    if (capture_slot >= 0)
    {
        /* okay */
        slots[capture_slot].frame_number = frame_count;
        slots[capture_slot].status = SLOT_CAPTURING;
        frame_add_checks(capture_slot);

        if (raw_recording_state == RAW_PRE_RECORDING)
        {
            /* pre-recording before trigger? don't queue frames for writing */
            /* (do nothing here) */
        }
        else
        {
            /* send it for saving, even if it isn't done yet */
            /* (the recording thread will wait until it's done) */
            writing_queue[writing_queue_tail] = capture_slot;
            INC_MOD(writing_queue_tail, COUNT(writing_queue));
        }
    }
    else
    {
        /* card too slow */
        DBG_REASON("no free slot (card too slow or no slots allocated)");
        buffer_full = 1;
        return;
    }

    /* set VIDF metadata for this frame */
    vidf_hdr.frameNumber = slots[capture_slot].frame_number - 1;
    mlv_set_timestamp((mlv_hdr_t*)&vidf_hdr, mlv_start_timestamp);
    if (!audio_first_vidf) audio_first_vidf = vidf_hdr.timestamp;
    vidf_hdr.cropPosX = crop_x();
    vidf_hdr.cropPosY = crop_y();
    vidf_hdr.panPosX = skip_x;
    vidf_hdr.panPosY = skip_y;
    slot_write_vidf_hdr(capture_slot, &vidf_hdr);

    //~ printf("saving frame %d: slot %d ptr %x\n", frame_count, capture_slot, ptr);

    /* copy current frame to our buffer and crop it to its final size */
    /* for some reason, compression cannot be started from vsync */
    /* let's delegate it to another task */
    if (!compress_mq) { DBG_REASON("compress_mq missing"); buffer_full = 1; return; }
    if (OUTPUT_CRX) edmac_active = 1;       /* cleared by compress_task */
    msg_queue_post(compress_mq, capture_slot | (next_fullsize_buffer_pos << 16));
    dbg_frames_queued++;

    /* advance to next frame */
    frame_count++;

    return;
}

static REQUIRES(LiveViewTask)
unsigned int FAST raw_rec_vsync_cbr(unsigned int unused)
{
    if (!raw_video_enabled) return 0;
    if (!compress_mq) return 0;
    if (!is_movie_mode()) return 0;

    hack_liveview_vsync();
 
    /* panning window is updated when recording, but also when not recording */
    panning_update();

    if (!RAW_IS_RECORDING) return 0;
    dbg_vsync_calls++;
    if (!raw_lv_settings_still_valid())
    {
        DBG_REASON("LV settings changed during clip (raw_lv_settings_still_valid=0)");
        raw_recording_state = RAW_FINISHING;
        return 0;
    }
    if (buffer_full) return 0;

    if (crx_sync_on)
    {
        crx_sync_check();       /* the frames come from crx_frame_done_cbr */
        return 0;
    }

    if (OUTPUT_CRX && edmac_active)
    {
        /* The previous frame is still being compressed: drop this one, and let the next
         * capture overwrite it instead of the buffer in use. The missing frame number
         * shows the gap (pre-recorded frames have to be numbered without gaps). */
        crx_redirect((fullsize_buffer_pos + 1) % 2);
        if (raw_recording_state != RAW_PRE_RECORDING) frame_count++;
        crx_stat.late++;
        return 0;
    }

    /* double-buffering */
    if (OUTPUT_CRX)
    {
        crx_tail.vsync_us = get_us_clock();
        crx_redirect(fullsize_buffer_pos % 2);
    }
    else
    {
        raw_lv_redirect_edmac(fullsize_buffers[fullsize_buffer_pos % 2]);
    }

    /* advance to next buffer for the upcoming capture */
    int next_fullsize_buffer_pos = (fullsize_buffer_pos + 1) % 2;

    process_frame(next_fullsize_buffer_pos);

    fullsize_buffer_pos = next_fullsize_buffer_pos;

    return 0;
}

static REQUIRES(LiveViewTask)
unsigned int FAST raw_rec_vsync_setparam_cbr(unsigned int unused)
{
    if (use_h264_proxy() && (RAW_IS_PREPARING || RAW_IS_FINISHING))
    {
        /* blacken the H.264 frames that won't end up in the RAW clip */
        /* H.264 might contain a few more frames; important? */
        /* note: the new setting applies to next LiveView frame
         * so the first RAW frame would also end up black;
         * to skip it, we initialize frame_count with -1 */
        set_frame_shutter_timer(0);
        return CBR_RET_STOP;
    }

    return CBR_RET_CONTINUE;
}

static const char* get_cf_dcim_dir()
{
    static char dcim_dir[FIO_MAX_PATH_LENGTH];
    struct card_info * card = get_shooting_card();
    if (is_dir("A:/")) card = get_card(CARD_A);
    snprintf(dcim_dir, sizeof(dcim_dir), "%s:/DCIM/%03d%s", card->drive_letter, card->folder_number, get_dcim_dir_suffix());
    return dcim_dir;
}

static char* get_next_raw_movie_file_name()
{
    static char filename[100];
    const char * ext = crm_clip ? "CRM" : "MLV";

    struct tm now;
    LoadCalendarFromRTC(&now);

    for (int number = 0 ; number < 100; number++)
    {
        if (use_h264_proxy())
        {
            /**
             * Try to match Canon movie file names
             * Use the file number from the H.264 card; increment if there are duplicates
             */
            snprintf(filename, sizeof(filename), "%s/%s%04d.%s", get_cf_dcim_dir(), get_file_prefix(), MOD(get_shooting_card()->file_number + number, 10000), ext);
        }
        else
        {
            /**
             * Get unique file names from the current date/time
             * last field gets incremented if there's another video with the same name
             */
            snprintf(filename, sizeof(filename), "%s/M%02d-%02d%02d.%s", get_cf_dcim_dir(), now.tm_mday, now.tm_hour, COERCE(now.tm_min + number, 0, 99), ext);
        }
        
        /* already existing file? */
        uint32_t size;
        if( FIO_GetFileSize( filename, &size ) != 0 ) break;
        if (size == 0) break;
    }
    
    return filename;
}

static void get_next_chunk_file_name(char *base_name, int chunk, char *filename_out, int card_index)
{
    /* change file extension, according to chunk number: RAW, R00, R01 and so on */
    if (base_name == NULL)
    {
        return;
    }
    if (filename_out == NULL)
    {
        return;
    }

    snprintf(filename_out, FIO_MAX_PATH_LENGTH, "%s", base_name);
    int len = strlen(filename_out);
    snprintf(filename_out + len - 2, 3, "%02d", chunk - 1);

    if (card_spanning)
    {
        if (card_index)
            filename_out[0] = 'B';
        else
            filename_out[0] = 'A';
    }
}

/* this tells the audio backend that we are going to record sound */
static ml_cbr_action h264_proxy_snd_rec_cbr (const char *event, void *data)
{
    uint32_t *status = (uint32_t*)data;
    
    if (use_h264_proxy() && sound_recording_enabled_canon())
    {
        *status = 1;
        return ML_CBR_STOP;
    }
    
    return ML_CBR_CONTINUE;
}

static REQUIRES(RawRecTask)
void init_mlv_chunk_headers(struct raw_info *raw_info)
{
    mlv_start_timestamp = mlv_set_timestamp(NULL, 0);
    if (raw_info == NULL)
        return;
    
    uint64_t file_guid = mlv_generate_guid();
    for (int i = 0; i < CARD_COUNT; ++i)
    {
        memset(&file_hdr[i], 0, sizeof(mlv_file_hdr_t));
        mlv_init_fileheader(&file_hdr[i]);
        file_hdr[i].fileGuid = file_guid;
        file_hdr[i].fileNum = 0;
        file_hdr[i].fileCount = 0; //autodetect
        file_hdr[i].fileFlags = 4;
        file_hdr[i].videoClass = MLV_VIDEO_CLASS_RAW |
            (OUTPUT_COMPRESSION ? MLV_VIDEO_CLASS_FLAG_LJ92 : 0) |
            (OUTPUT_CRX ? MLV_VIDEO_CLASS_FLAG_CRX : 0);   /* CRX: VIDF payload is CRXV */
        file_hdr[i].audioClass = 0;
        file_hdr[i].videoFrameCount = 0; //autodetect
        file_hdr[i].audioFrameCount = 0;
        int fps = fps_get_current_x1000();
        if (fps == 0)
            file_hdr[i].sourceFpsNom = 1;
        else
            file_hdr[i].sourceFpsNom = fps;
        file_hdr[i].sourceFpsDenom = 1000;
    }

    memset(&rawi_hdr, 0, sizeof(mlv_rawi_hdr_t));
    mlv_set_type((mlv_hdr_t *)&rawi_hdr, "RAWI");
    mlv_set_timestamp((mlv_hdr_t *)&rawi_hdr, mlv_start_timestamp);
    rawi_hdr.blockSize = sizeof(mlv_rawi_hdr_t);
    rawi_hdr.xRes = res_x;
    rawi_hdr.yRes = res_y;
    rawi_hdr.raw_info = *raw_info;

    memset(&rawc_hdr, 0, sizeof(mlv_rawc_hdr_t));
    mlv_set_type((mlv_hdr_t *)&rawc_hdr, "RAWC");
    mlv_set_timestamp((mlv_hdr_t *)&rawc_hdr, mlv_start_timestamp);
    rawc_hdr.blockSize = sizeof(mlv_rawc_hdr_t);

    /* copy all fields from raw_capture_info */
    rawc_hdr.sensor_res_x = raw_capture_info.sensor_res_x;
    rawc_hdr.sensor_res_y = raw_capture_info.sensor_res_y;
    rawc_hdr.sensor_crop  = raw_capture_info.sensor_crop;
    rawc_hdr.reserved     = raw_capture_info.reserved;
    rawc_hdr.binning_x    = raw_capture_info.binning_x;
    rawc_hdr.skipping_x   = raw_capture_info.skipping_x;
    rawc_hdr.binning_y    = raw_capture_info.binning_y;
    rawc_hdr.skipping_y   = raw_capture_info.skipping_y;
    rawc_hdr.offset_x     = raw_capture_info.offset_x;
    rawc_hdr.offset_y     = raw_capture_info.offset_y;

    /* overwrite bpp relevant information */
    rawi_hdr.raw_info.bits_per_pixel = BPP;
    rawi_hdr.raw_info.pitch = rawi_hdr.raw_info.width * BPP / 8;

    /* scale black and white levels, minimizing the roundoff error */
    int black14 = rawi_hdr.raw_info.black_level;
    int white14 = rawi_hdr.raw_info.white_level;
    int bpp_scaling = (1 << (14 - BPP));
    rawi_hdr.raw_info.black_level = (black14 + bpp_scaling/2) / bpp_scaling;
    rawi_hdr.raw_info.white_level = (white14 + bpp_scaling/2) / bpp_scaling;

    mlv_fill_idnt(&idnt_hdr, mlv_start_timestamp);
    mlv_fill_expo(&expo_hdr, mlv_start_timestamp);
    mlv_fill_lens(&lens_hdr, mlv_start_timestamp);
    mlv_fill_rtci(&rtci_hdr, mlv_start_timestamp);
    mlv_fill_wbal(&wbal_hdr, mlv_start_timestamp);
    
    /* init MLV header for each frame (VIDF) */
    memset(&vidf_hdr, 0, sizeof(mlv_vidf_hdr_t));
    mlv_set_type((mlv_hdr_t*)&vidf_hdr, "VIDF");
    vidf_hdr.blockSize  = max_frame_size;
    vidf_hdr.frameSpace = VIDF_HDR_SIZE - sizeof(mlv_vidf_hdr_t);
}

static REQUIRES(RawRecTask)
int write_mlv_chunk_headers(FILE *f, int chunk, int card_index)
{
    /* looks a bit cleaner not to have several return points */
    int fail = 0;
    
    /* all chunks contain the MLVI header */
    fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&file_hdr[card_index]);
    
    /* only the first chunk contains this information if nothing changes */
    if(chunk == 0)
    {
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rawi_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rawc_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&idnt_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&expo_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&lens_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&rtci_hdr);
        fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&wbal_hdr);
        if (audio_clip)
        {
            fail |= !mlv_write_hdr(f, (mlv_hdr_t *)&wavi_hdr);
        }
        fail |= mlv_write_vers_blocks(f, mlv_start_timestamp);
    }
    
    /* write all queued blocks, if any */
    uint32_t msg_count = 0;
    msg_queue_count(mlv_block_queue, &msg_count);
    
    for(uint32_t msg = 0; msg < msg_count; msg++)
    {
        mlv_hdr_t *block = NULL;

        /* there is a block in the queue, try to get that block */
        if(!msg_queue_receive(mlv_block_queue, &block, 0))
        {
            fail |= !mlv_write_hdr(f, block);
            free(block);
        }
    }
    
    /* any of the above writes failed, exit */
    if(fail)
    {
        return 0;
    }
    
    int hdr_size = FIO_SeekSkipFile(f, 0, SEEK_CUR);
    
    /* insert a null block so the header size is multiple of 512 bytes */
    mlv_hdr_t nul_hdr;
    mlv_set_type(&nul_hdr, "NULL");
    int padded_size = (hdr_size + sizeof(nul_hdr) + 511) & ~511;
    nul_hdr.blockSize = padded_size - hdr_size;
    if (FIO_WriteFile(f, &nul_hdr, nul_hdr.blockSize) != (int)nul_hdr.blockSize) return 0;
    
    return padded_size;
}

static GUARDED_BY(RawRecTask) int file_size_limit = 0;         /* have we run into the 4GB limit? */
static GUARDED_BY(RawRecTask) int mlv_chunk = 0;               /* MLV chunk index from header */

/* For a new file that could not be used. */
static REQUIRES(RawRecTask)
void drop_clip_file(FILE * f, const char * filename)
{
    if (f) FIO_CloseFile(f);
    FIO_RemoveFile(filename);
}

/* update the frame count and close the chunk */
static REQUIRES(RawRecTask)
void finish_chunk(FILE *f, int card_index)
{
    file_hdr[card_index].videoFrameCount = chunk_frame_count[card_index];
    file_hdr[card_index].audioFrameCount = chunk_audio_count;
    chunk_audio_count = 0;
    
    /* call the CBRs which may update fields */
    mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, (mlv_hdr_t *)&file_hdr[card_index]);
    
    if (f)
    {
        FIO_SeekSkipFile(f, 0, SEEK_SET);
        FIO_WriteFile(f, &file_hdr[card_index], file_hdr[card_index].blockSize);
        FIO_CloseFile(f);
    }
    chunk_frame_count[card_index] = 0;
}

/* This saves a group of frames, also taking care of file splitting if required.
   Parameter num_frames is meant for counting the VIDF blocks for updating MLVI header.
 */
/* ptr: CPU address, or bus address on DRAM channel dram_ch (DRAM Ch3 slots) */
static int write_buffer(FILE *f, void *ptr, int dram_ch, int size)
{
    dbg_writes++;
    if (dram_ch)
    {
        return FIO_WriteFileIBus(f, ((uint64_t)dram_ch << 32) | (uint32_t)ptr, size);
    }
    return FIO_WriteFile(f, ptr, size);
}

static REQUIRES(RawRecTask)
int write_frames(FILE **pf, void *ptr, int dram_ch, int group_size, int num_frames, int card_index)
{
    FILE *f = *pf;

    
    /* if we know there's a 4GB file size limit and we're about to exceed it, go ahead and make a new chunk */
    if (file_size_limit && written_chunk[card_index] + group_size > 0xFFFFFFFF)
    {
        finish_chunk(f, card_index);
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);

        printf("About to reach 4GB limit.\n");
        printf("Creating new chunk: %s\n", chunk_filename[card_index]);
        FILE* g = FIO_CreateFile(chunk_filename[card_index]);

        if (!g)
            return 0;

        file_hdr[card_index].fileNum = mlv_chunk;
        written_chunk[card_index] = write_mlv_chunk_headers(g, mlv_chunk, card_index);
        written_total[card_index] += written_chunk[card_index];

        if (written_chunk[card_index])
        {
            printf("Success!\n");
            *pf = f = g;
        }
        else
        {
            printf("New chunk didn't work. Card full?\n");
            drop_clip_file(g, chunk_filename[card_index]);
            mlv_chunk--;
            return 0;
        }
    }
    
    int r = write_buffer(f, ptr, dram_ch, group_size);

    if (r != group_size) /* 4GB limit or card full? */
    {
        printf("Write error.\n");
        
        /* failed, but not at 4GB limit, card must be full */
        if (written_chunk[card_index] + group_size < 0xFFFFFFFF)
        {
            printf("Failed before 4GB limit. Card full?\n");
            /* don't try and write the remaining frames, the card is full */
            if (card_spanning)
                take_semaphore(write_queue_sem, 0);

            writing_queue_head = writing_queue_tail;
            if (card_spanning)
                give_semaphore(write_queue_sem);

            return 0;
        }

        file_size_limit = 1;
        
        /* 5D2 does not write anything if the call failed, but 5D3 writes exactly 4294967295 */
        /* We need to write a null block to cover to the end of the file if anything was written */
        /* otherwise the file could end in the middle of a block */
        int64_t pos = FIO_SeekSkipFile(f, 0, SEEK_CUR);
        if (pos > written_chunk[card_index] + 1)
        {
            printf("Covering incomplete block.\n");
            FIO_SeekSkipFile(f, written_chunk[card_index], SEEK_SET);
            mlv_hdr_t nul_hdr;
            mlv_set_type(&nul_hdr, "NULL");
            nul_hdr.blockSize = MAX(sizeof(nul_hdr), pos - written_chunk[card_index]);
            FIO_WriteFile(f, &nul_hdr, sizeof(nul_hdr));
        }
        
        finish_chunk(f, card_index);
        /* try to create a new chunk */
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);
        printf("Creating new chunk: %s\n", chunk_filename[card_index]);
        FILE *g = FIO_CreateFile(chunk_filename[card_index]);
        if (!g) return 0;
        
        file_hdr[card_index].fileNum = mlv_chunk;
        written_chunk[card_index] = write_mlv_chunk_headers(g, mlv_chunk, card_index);
        written_total[card_index] += written_chunk[card_index];
        
        int r2 = written_chunk[card_index] ? write_buffer(g, ptr, dram_ch, group_size) : 0;
        if (r2 == group_size) /* new chunk worked, continue with it */
        {
            printf("Success!\n");
            *pf = f = g;
            written_total[card_index] += group_size;
            written_chunk[card_index] += group_size;
            chunk_frame_count[card_index] += num_frames;
            dbg_frames_written += num_frames;
        }
        else /* new chunk didn't work, card full */
        {
            printf("New chunk didn't work. Card full?\n");
            drop_clip_file(g, chunk_filename[card_index]);
            mlv_chunk--;
            return 0;
        }
    }
    else
    {
        /* all fine */
        written_total[card_index] += group_size;
        written_chunk[card_index] += group_size;
        chunk_frame_count[card_index] += num_frames;
        dbg_frames_written += num_frames;
    }
    
    return 1;
}

/* ---- .CRM files, see crm_rec.h ---- */

/* The clip itself: metadata from the MLV headers, which are filled in for every clip. */
static REQUIRES(RawRecTask)
const char * crm_clip_init()
{
    if (full_4k && !crx_size_fits) return f4k_why();
    if (full_4k && (full_4k_buffers < F4K_MIN_BUFFERS || !crm_mem))
    {
        static char reason[64];
        snprintf(reason, sizeof(reason), "memory: %d buffers, header %s, largest block %d MB",
                 full_4k_buffers, crm_mem ? "ok" : "none", full_4k_largest >> 20);
        return reason;
    }
    if (card_spanning) return "not with Card Spanning";
    if (pre_record || rec_trigger) return "not with Pre-record / Rec trigger";
    if (squeeze_factor != 1.0f) return "squeezed image, set Standby low res OFF";

    struct tm now;
    memset(&now, 0, sizeof(now));
    LoadCalendarFromRTC(&now);
    int full_year = now.tm_year >= 1900;        /* newer cameras: full year and month 1-12 */

    mlv_fill_expo(&expo_hdr, 0);
    mlv_fill_lens(&lens_hdr, 0);
    char lens_name[33];
    memcpy(lens_name, lens_hdr.lensName, 32);
    lens_name[32] = 0;

    struct crm_rec_info info = {
        .width = res_x,
        .height = res_y,
        .fps_x1000 = fps_get_current_x1000(),
        .iso = expo_hdr.isoValue,
        .shutter_us = (int) expo_hdr.shutterValue,
        .aperture_x100 = lens_hdr.aperture,
        .focal_len = lens_hdr.focalLength,
        .lens_id = lens_hdr.lensID,
        .lens_name = lens_name,
        .year = now.tm_year + (full_year ? 0 : 1900),
        .month = now.tm_mon + (full_year ? 0 : 1),
        .day = now.tm_mday,
        .hour = now.tm_hour,
        .min = now.tm_min,
        .sec = now.tm_sec,
    };
    return crm_rec_init(crm_mem, &info);
}

/* Write the header and close the file. A file without frames is removed. */
static REQUIRES(RawRecTask)
void crm_close_file(FILE **pf)
{
    /* a failed write may have left something after the last frame */
    int64_t end = FIO_SeekSkipFile(*pf, 0, SEEK_CUR);
    if (*pf)
    {
        crm_rec_finish(*pf, MAX(end, written_chunk[0]));
        FIO_CloseFile(*pf);
    }
    else
    {
        DBG_REASON("file not opened again, no CRM header");
    }
    *pf = 0;

    if (!chunk_frame_count[0])
    {
        FIO_RemoveFile(chunk_filename[0]);
    }
    chunk_frame_count[0] = 0;
}

static int crm_audio_write(FILE **pf, int *more, int which);

/* This file is full: close it, continue in the next one. The clip keeps its name in
 * raw_movie_filename, for the log. */
static REQUIRES(RawRecTask)
int crm_next_file(FILE **pf)
{
    char first[FIO_MAX_PATH_LENGTH];

    /* The sound of the last frames; the next file starts with the sound of its first frame.
     * Canon delivers it in blocks of half a second: wait for the block with the end. */
    int more;
    for (int ms = 0; ms < 1500 && audio_active && !crm_rec_sound_complete(); ms += more ? 0 : 20)
    {
        if (!crm_audio_write(pf, &more, CRM_SOUND_FILE)) break;
        if (!more) msleep(20);
    }

    crm_close_file(pf);

    snprintf(first, sizeof(first), "%s", raw_movie_filename);
    snprintf(chunk_filename[0], sizeof(chunk_filename[0]), "%s", get_next_raw_movie_file_name());
    snprintf(raw_movie_filename, sizeof(first), "%s", first);       /* the same static buffer */

    FILE * f = FIO_CreateFile(chunk_filename[0]);
    if (!f) return 0;

    written_chunk[0] = crm_rec_open(f);
    written_total[0] += written_chunk[0];
    if (!written_chunk[0])
    {
        drop_clip_file(f, chunk_filename[0]);
        return 0;
    }
    *pf = f;
    return 1;
}

#define CRM_FAILED  (-1)
#define CRM_LATER   (-2)        /* sound: goes into the next file, which starts with a frame */

/* Returns the offset of the data in the file, or CRM_FAILED / CRM_LATER. */
static REQUIRES(RawRecTask)
int64_t crm_write(FILE **pf, void *ptr, int dram_ch, int size, int is_sound)
{
    /* Canon's write stops at this size on the R8, with part of the data written (M24-1216,
     * M24-1341). So don't run into it, start the next file before. */
    const int64_t max_size = 0xFFFFFFFF;
    int64_t reserve = is_sound ? 0 : 1024 * 1024;       /* sound that comes before the next frames */

    if (!*pf) return CRM_FAILED;

    if (written_chunk[0] + size + reserve > max_size || (!is_sound && crm_rec_full()))
    {
        if (is_sound) return CRM_LATER;
        if (!crm_next_file(pf))
        {
            DBG_REASON("next file could not be started (card full?)");
            writing_queue_head = writing_queue_tail;
            return CRM_FAILED;
        }
    }

    int64_t offset = written_chunk[0];
    if (write_buffer(*pf, ptr, dram_ch, size) == size)
    {
        written_chunk[0] += size;
        written_total[0] += size;
        return offset;
    }
    DBG_REASON("write error (card full?)");

    writing_queue_head = writing_queue_tail;    /* give up on the remaining frames */
    return CRM_FAILED;
}

/* Save the slots from writing_queue[first] up to, not including, writing_queue[end]. */
static REQUIRES(RawRecTask)
int write_slots_now(FILE **pf, int first, int end, int group_size, int num_frames, int card_index)
{
    int slot = writing_queue[first];
    if (!crm_clip)
    {
        return write_frames(pf, slots[slot].ptr, slots[slot].dram_ch, group_size, num_frames, card_index);
    }

    int64_t offset = crm_write(pf, slots[slot].ptr, slots[slot].dram_ch, group_size, 0);
    if (offset < 0) return 0;

    for (int i = first; i != end; INC_MOD(i, COUNT(writing_queue)))
    {
        slot = writing_queue[i];
        if (slot < 0) continue;
        if (!slots[slot].is_meta)
        {
            crm_rec_add_frame(slots[slot].frame_number - 1, offset, slot_crx_bytes[slot]);
        }
        offset += slots[slot].size;
    }
    dbg_frames_written += num_frames;
    chunk_frame_count[0] += num_frames;
    return 1;
}

static REQUIRES(RawRecTask)
int write_slots(FILE **pf, int first, int end, int group_size, int num_frames, int card_index)
{
    int before = crx_status.rec;
    int dram3 = slots[writing_queue[first]].dram_ch;
    crx_status.write_kb = group_size / 1024;
    rec_step(REC_STEP_WRITE);
    int t0 = get_ms_clock();
    int ok = write_slots_now(pf, first, end, group_size, num_frames, card_index);
    if (card_index == 0) write_log_add(&write_log, t0, get_ms_clock(), group_size / 1024, dram3);
    rec_step(before);
    return ok;
}

/* one line for the clip log */
static REQUIRES(RawRecTask)
int write_log_text(char * buf, int size)
{
    const struct write_log * w = &write_log;
    int len = snprintf(buf, size, "write speed (0.1 MiB/s) per %d s:", WRITE_LOG_PERIOD_MS / 1000);
    int last = WRITE_LOG_PERIODS - 1;
    while (last > 0 && !w->ms[last]) last--;
    for (int i = 0; i <= last && len < size - 1; i++)
    {
        len += snprintf(buf + len, size - len, " %d", write_log_speed(w->kb[i], w->ms[i]));
    }
    len = MIN(len, size - 1);
    len += snprintf(buf + len, size - len,
        "; from normal memory %d MB at %d, DRAM Ch3 %d MB at %d; slowest write %d KB in %d ms, %d ms after the start\n",
        w->mem_kb[0] / 1024, write_log_speed(w->mem_kb[0], w->mem_ms[0]),
        w->mem_kb[1] / 1024, write_log_speed(w->mem_kb[1], w->mem_ms[1]),
        w->slowest_kb, w->slowest_ms, w->slowest_at);
    return MIN(len, size - 1);
}

/* after REC: add to ML/LOGS/M23-1136.LOG, named after the clip. Append, as names repeat
 * every month. Clips that did not start have no name and are only in RAWREC.LOG. */
static void log_append(const char * path, const char * text, int len)
{
    FILE * f = FIO_CreateFileOrAppend(path);
    if (f)
    {
        FIO_WriteFile(f, text, len);
        FIO_CloseFile(f);
    }
}

static REQUIRES(RawRecTask)
const char * clip_name()
{
    static char name[16];
    const char * p = raw_movie_filename;
    if (!p || !p[0]) return "(no clip)";

    for (const char * q = p; *q; q++)
    {
        if (*q == '/') p = q + 1;
    }
    int len = 0;
    while (p[len] && p[len] != '.' && len < (int) sizeof(name) - 1)
    {
        name[len] = p[len];
        len++;
    }
    name[len] = 0;
    return name;
}

static REQUIRES(RawRecTask)
void clip_log_write(const char * text, int len)
{
    char path[48];
    int has_clip = raw_movie_filename && raw_movie_filename[0];
    snprintf(path, sizeof(path), "ML/LOGS/%s.LOG", has_clip ? clip_name() : "RAWREC");
    log_append(path, text, len);
}

static const char * audio_refused()
{
    if (!audio_supported) return "not available on this camera";
    if (use_h264_proxy() || RECORDING_H264) return "sound is in the H.264 file";
    if (card_spanning) return "not with Card Spanning";
    /* these leave out frames; the sound would go on */
    if (pre_record || rec_trigger) return "not with Pre-record / Rec trigger";
    return r8_audio_check();
}

/* After init_mlv_chunk_headers (time 0 is set there), before the headers are written.
 * If there is no sound, the video is recorded anyway. */
static REQUIRES(RawRecTask)
void audio_start()
{
    audio_clip = 0;
    audio_active = 0;
    audio_first_vidf = 0;
    chunk_audio_count = 0;

    if (!mlv_audio)
        return;

    const char * why = audio_refused();
    if (!why) why = r8_audio_start(mlv_start_timestamp);
    if (why)
    {
        char msg[80];
        int len = snprintf(msg, sizeof(msg), "AUDIO off: %s\n", why);
        clip_log_write(msg, MIN(len, (int) sizeof(msg) - 1));
        NotifyBox(5000, "MLV without sound:\n%s", why);
        return;
    }
    audio_clip = audio_active = 1;

    memset(&wavi_hdr, 0, sizeof(wavi_hdr));
    mlv_set_type((mlv_hdr_t *)&wavi_hdr, "WAVI");
    mlv_set_timestamp((mlv_hdr_t *)&wavi_hdr, mlv_start_timestamp);
    wavi_hdr.blockSize = sizeof(mlv_wavi_hdr_t);
    wavi_hdr.format = 1;        /* PCM */
    wavi_hdr.channels = 2;
    wavi_hdr.samplingRate = 48000;
    wavi_hdr.bytesPerSecond = 48000 * 4;
    wavi_hdr.blockAlign = 4;
    wavi_hdr.bitsPerSample = 16;

    for (int i = 0; i < CARD_COUNT; i++)
        file_hdr[i].audioClass = 1;     /* WAV */
}

/* 1 = written, 0 = has to wait for the next file, -1 = writing failed */
static REQUIRES(RawRecTask)
int crm_write_sound(FILE **pf, void *chunk, int bytes)
{
    int t0 = get_ms_clock();
    int64_t offset = crm_write(pf, chunk, 0, bytes, 1);
    if (offset < 0) return offset == CRM_LATER ? 0 : -1;
    writing_time[0] += get_ms_clock() - t0;
    crm_rec_sound_written(offset);
    return 1;
}

/* audio_write for .CRM: chunks of sound between the frames.
 * which: CRM_SOUND_FULL during the clip, _FILE at the end of a file, _ALL at the end of the clip */
static REQUIRES(RawRecTask)
int crm_audio_write(FILE **pf, int *more, int which)
{
    *more = 0;
    if (!audio_active || !crm_rec_sound_ready())
        return 1;

    while (1)
    {
        /* what is left of the last block, before r8_audio_block() reuses its memory */
        int bytes;
        void * chunk;
        while ((chunk = crm_rec_sound_chunk(&bytes, which == CRM_SOUND_FILE ? CRM_SOUND_FILE : CRM_SOUND_FULL)))
        {
            int rc = crm_write_sound(pf, chunk, bytes);
            if (rc <= 0) { *more = 0; return rc == 0; }
        }
        if (*more || (which == CRM_SOUND_FILE && crm_rec_sound_complete())) return 1;

        int size;
        mlv_audf_hdr_t * block = r8_audio_block(&size);
        if (!block)
        {
            if (which != CRM_SOUND_FULL && (chunk = crm_rec_sound_chunk(&bytes, CRM_SOUND_ALL)))
                return crm_write_sound(pf, chunk, bytes) >= 0;
            return 1;
        }

        int skip = sizeof(mlv_audf_hdr_t) + block->frameSpace;
        int us = (int)((int64_t) block->timestamp - (int64_t) audio_first_vidf);
        crm_rec_sound_put((void *) block + skip, size - skip, us);
        chunk_audio_count++;
        *more = 1;
    }
}

/* write one block of sound, if there is one. Returns 0 if writing failed. */
static REQUIRES(RawRecTask)
int audio_write(FILE **pf, int *more, int end)
{
    if (crm_clip)
        return crm_audio_write(pf, more, end ? CRM_SOUND_ALL : CRM_SOUND_FULL);

    int size;
    void * block = audio_active ? r8_audio_block(&size) : 0;
    *more = block != 0;
    if (!block)
        return 1;

    int t0 = get_ms_clock();
    if (!write_frames(pf, block, 0, size, 0, 0))
        return 0;
    writing_time[0] += get_ms_clock() - t0;
    chunk_audio_count++;
    return 1;
}

/* Stop the sound and write what is left (f = NULL: throw it away). Can be called again.
 * Before PauseLiveView: Canon switches its level meter off there. */
static REQUIRES(RawRecTask)
void audio_finish(FILE **pf)
{
    if (!audio_active)
        return;

    r8_audio_stop();
    int more = 1;
    while (pf && more)
    {
        if (!audio_write(pf, &more, 1))
            break;
    }
    r8_audio_end();
    audio_active = 0;
}

static int crx_refuse(const char * reason)
{
    static char msg[64];
    snprintf(msg, sizeof(msg), "CRX refused: %s", reason);
    DBG_REASON(msg);
    NotifyBox(6000, "%s", msg);
    return 0;
}

/* Before the clip, with all buffers allocated and the bit depth set: take the encoder and
 * compress one LiveView frame into the first slot, to be sure that everything works. This
 * also gets the slow first encode and the compression ratio out of the way. */
static REQUIRES(settings_sem)
int crx_clip_start()
{
    static const uint32_t pack_ctrl[] = { 0x01, 0x11, 0x21 };   /* 10, 12, 14 bits */

    memset(&crx_stat, 0, sizeof(crx_stat));
    crx_error = "none";
    crx_copy_error[0] = 0;
    crx_cmp1_size = 0;
    crx_tail_reset(&crx_tail);

    if (!crx_supported)
        return crx_refuse("camera not supported");
    if (crx_stuck)
        return crx_refuse("restart the camera");
    if (full_4k && !crx_size_fits)
        return crx_refuse(BPP != 12 ? "4K full width needs a 12-bit format" : f4k_why());
    if (!crx_size_fits)
    {
        static char reason[40];
        int i = crx_size_valid(crx_size_index);
        snprintf(reason, sizeof(reason), "%dx%d, sensor gives %dx%d",
                 crx_sizes[i].w, crx_sizes[i].h, max_res_x, max_res_y);
        return crx_refuse(reason);
    }
    if (valid_slot_count < 2)
        return crx_refuse("no memory");

    /* did the sensor DMA really switch to this bit depth? */
    int hw_pitch = raw_lv_hw_stride() & 0x3FFFE;
    if (raw_lv_hw_pack_ctrl() != pack_ctrl[(BPP - 10) / 2] || hw_pitch != (int) raw_info.pitch)
        return crx_refuse("sensor data has another bit depth");

    crx_clip_active = 1;
    if (craw_crx_start(res_x, res_y, BPP, full_4k ? F4K_WIDTH : raw_info.width, OUTPUT_CRAW) != 0)
        return crx_refuse(craw_crx_error());

    void * first = fullsize_buffers[1];     /* the frame for the test */
    if (full_4k)
    {
        f4k_on = 1;
        int buffer = f4k_start(full_4k_buffer, full_4k_buffers);
        if (buffer < 0) return crx_refuse(f4k_why());
        first = f4k_buffer(buffer);
    }

    /* .CRM frames are copied to addresses that are only multiples of 8: does EDMAC do that? */
    crx_cpu_copy = 0;
    crx_verify_all = crm_clip;
    slots[0].frame_number = 1;
    int size = crx_compress_frame(0, first, 5000);
    if (crm_clip && size == CRAW_CRX_BAD_FRAME && crx_stat.copy_failed[0] + crx_stat.copy_failed[1])
    {
        crx_cpu_copy = 1;
        size = crx_compress_frame(0, first, 5000);
    }
    /* the same for the slots on DRAM Ch3 */
    for (int i = 1; crm_clip && size > 0 && !crx_cpu_copy && i < total_slot_count; i++)
    {
        if (slots[i].dram_ch && slots[i].status == SLOT_FREE)
        {
            slots[i].frame_number = 1;
            size = crx_compress_frame(i, first, 5000);
            if (size == CRAW_CRX_BAD_FRAME && crx_stat.copy_failed[0] + crx_stat.copy_failed[1])
            {
                crx_cpu_copy = 1;
                size = crx_compress_frame(i, first, 5000);
            }
            break;
        }
    }
    crx_verify_all = 0;
    if (size < 0)
        return crx_refuse(crx_error);

    /* statistics are for the recorded frames */
    memset(&crx_stat, 0, sizeof(crx_stat));
    if (full_4k)
    {
        crx_sync_seen = 0;
        crx_sync_check_ms = 0;
        f4k_run(f4k_frame_ready);
        crx_sync_on = 1;
        return 1;
    }
    if (!crx_sync_start() && fullsize_buffers[0] != fullsize_buffers[1])
    {
        *crx_redirect_mark() = CRX_TAIL_MARK;
        /* Canon is still writing to the other one: no mark there yet */
        crx_tail_arm(&crx_tail, 0, crx_tail_mark(0));
    }
    return 1;
}

/* after the clip, also if it did not start */
static REQUIRES(RawRecTask)
void crx_clip_stop()
{
    if (!crx_clip_active)
    {
        return;
    }
    crx_clip_active = 0;

    /* compress_task may still be waiting for the encoder (1 second at most) */
    for (int i = 0; i < 20 && edmac_active; i++)
    {
        msleep(100);
    }
    crx_stuck = edmac_active;
    int synced = crx_sync_on;
    int f4k_used = f4k_on;
    crx_sync_stop();
    if (!crx_stuck)
    {
        craw_crx_stop();
    }

    static char log[2048];
    int frames = MAX(crx_stat.frames, 1);
    int avg = crx_stat.size_sum / frames;
    int bpp100 = (int64_t) avg * 800 / (res_x * res_y);
    int len = snprintf(log, sizeof(log),
        "CRX %dx%d %d-bit, raw %dx%d, crop %d,%d; %d KB/frame, %d.%02d bits/pixel\n"
        "frames %d, bad %d, too big %d, late %d; first bad: %d %s; last error: %s\n"
        "sensor wait: %d checked, %d waited, avg %d max %d us, timeouts %d, without mark %d; double buffering %s\n"
        "copy errors: EDMAC %d, wrong data %d, repaired %d, not verified %d\n%s"
        "ms: vsync to done max %d of %d, copy avg %d max %d, ",
        res_x, res_y, BPP, f4k_used ? F4K_WIDTH : raw_info.width, f4k_used ? F4K_HEIGHT : raw_info.height, crop_x(), crop_y(),
        avg / 1024, bpp100 / 100, bpp100 % 100,
        crx_stat.frames, crx_stat.bad, crx_stat.too_big, crx_stat.late,
        crx_stat.bad_frame, crx_stat.bad_reason ? crx_stat.bad_reason : "none", crx_error,
        crx_tail.frames, crx_tail.waited, (int) (crx_tail.sum_us / MAX(crx_tail.frames, 1)), crx_tail.max_us,
        crx_tail.timeouts, crx_tail.unmarked,
        crx_stat.redirect_failed ? "FAILED" : crx_stat.redirect_checked ? "ok" : "not used",
        crx_stat.copy_failed[0], crx_stat.copy_failed[1], crx_stat.copy_recovered, crx_stat.unverified, crx_copy_error,
        crx_stat.total_ms_max, 1000000 / MAX(fps_get_current_x1000(), 1),
        crx_stat.copy_ms_sum / frames, crx_stat.copy_ms_max);
    len = MIN(len, (int) sizeof(log) - 1);
    if (f4k_used)
    {
        log[len++] = '\n';
        len += f4k_report(log + len, sizeof(log) - len);
    }
    else
    {
        len += snprintf(log + len, sizeof(log) - len,
            "\nRAW DMA interrupt: %s; %d buffers, %d frames, address used at once %d, one frame later %d, not written %d, dropped %d; "
            "Canon memory %d KB, state %d %d\n",
            synced ? "used" : crx_sync_why, crx_sync.n, crx_sync.seq, crx_sync.now, crx_sync.next,
            crx_sync.missed, crx_sync.dropped, RAWP(RAWP_CHUNK_SIZE) >> 10, RAWP(RAWP_ACTIVE), RAWP(RAWP_RING));
    }
    len = MIN(len, (int) sizeof(log) - 1);
    len += craw_crx_report(log + len, sizeof(log) - len);
    if (crx_cpu_copy)
    {
        len += snprintf(log + len, sizeof(log) - len, "EDMAC test failed, frames copied by the CPU\n");
        len = MIN(len, (int) sizeof(log) - 1);
    }
    len += snprintf(log + len, sizeof(log) - len, "CMP1 %d bytes:", crx_cmp1_size);
    len = MIN(len, (int) sizeof(log) - 1);
    for (int i = 0; i < crx_cmp1_size / 4 && len < (int) sizeof(log) - 12; i++)
    {
        const uint8_t * b = (const uint8_t *) &crx_cmp1[i];
        len += snprintf(log + len, sizeof(log) - len, " %02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
    }
    log[len++] = '\n';

    clip_log_write(log, len);

    if (crx_stat.frames + crx_stat.bad)
    {
        NotifyBox(8000, "%dx%d: %d frames, %d bad, %d late\n%s: %s",
            res_x, res_y, crx_stat.frames, crx_stat.bad, crx_stat.late,
            f4k_used ? "4K full width" : "RAW DMA interrupt", synced ? "used" : f4k_used ? f4k_why() : crx_sync_why);
    }
}

extern thunk ErrCardForLVApp_handler;

/* note: called from raw_video_rec_task */
/* vsync does not run at this time, so we can take its role momentarily */
static REQUIRES(LiveViewTask)
void init_vsync_vars()
{
    frame_count = use_h264_proxy() ? -1 : 0;    /* see setparam_cbr */
    capture_slot = -1;
    fullsize_buffer_pos = 0;
    edmac_active = 0;
    skipped_frames = 0;
}

static REQUIRES(RawRecTask) EXCLUDES(settings_sem)
void raw_video_rec_task(uint32_t card_index)
{
    //~ console_show();
    /* locals */
    FILE *f = 0;
    int last_block_size = 0; /* for detecting early stops */
    int liveview_hacked = 0;
    int last_write_timestamp = 0; /* last FIO_WriteFile call */
    int last_processed_frame = 0;
    int fps = 1;

    written_total[card_index] = 0; /* in bytes */
    writing_time[card_index] = 0;
    idle_time[card_index] = 0;
    measured_write_speeds[card_index] = 0;

    if (card_index == 0)
    {
        // We are main task, do init
        crm_clip = 0;

        /* raw_movie_filename still points at the PREVIOUS clip's static buffer until the
         * file is created below, and every `goto cleanup` before that calls
         * FIO_RemoveFile(raw_movie_filename) - i.e. a refused start deleted an older,
         * perfectly good clip from the card (review B2). Clear it first. */
        raw_movie_filename = NULL;

        // Make sure preview or raw updates are not running.
        // (they won't start in RAW_PREPARING, but we might catch them running)
        take_semaphore(settings_sem, 0);
        raw_recording_state = RAW_PREPARING;
        give_semaphore(settings_sem);

        mlv_rec_call_cbr(MLV_REC_EVENT_PREPARING, NULL);
        dbg_vsync_calls = 0;
        dbg_frames_queued = 0;
        dbg_frames_written = 0;
        dbg_writes = 0;
        memset(&write_log, 0, sizeof(write_log));
        write_log.start_ms = get_ms_clock();
        crx_status.write_kb = 0;
        crx_no_frames = 0;
        rec_step(REC_STEP_WAIT);
        dbg_reason_set = 0;
        dbg_reason_txt = "none (loop ended normally)";

        /* globals - updated by vsync hook */
        NO_THREAD_SAFETY_CALL(init_vsync_vars)();

        /* globals - updated by RawRecTask or shared */
        for (int t = 0; t < CARD_COUNT; ++t) {
            chunk_frame_count[t] = 0;
        }
        mlv_chunk = 0;
        buffer_full = 0;

        if (lv_dispsize == 10)
        {
            /* assume x10 is for focusing */
            /* todo: detect x5 preset in crop_rec? */
            set_lv_zoom(1);
        }

        /* note: rec_trigger is implemented via pre_recording */
        pre_record_triggered = !pre_record && !rec_trigger;
        pre_record_first_frame = 0;

        if (video_mode_fps > 30)
        {
            /* Raw/CRX recording on this port requires <=30p: at 50p Canon's
             * image schedule asserts as soon as the raw path is live
             * (CRASH01.LOG, SensorDriverState.c:2841 ImgSche, row 6). */
            DBG_REASON("refused: video_mode_fps > 30");
            NotifyBox(5000, "RAW: 50p/60p chua ho tro\nDoi sang 24/25/30p");
            printf("raw: refused, video_mode_fps=%d (>30)\n", video_mode_fps);
            goto cleanup;
        }
        if (res_x <= 0 || res_y <= 0)
        {
            /* Geometry is only computed by refresh_raw_settings() when LiveView
             * is up. Recording with res_x/res_y == 0 wrote an MLV containing just
             * the file header plus a null block and then stalled (the 1536-byte
             * M10-2322.MLV on the card). Refuse instead of writing that. */
            DBG_REASON("refused: geometry res_x/res_y <= 0 (not in LiveView?)");
            NotifyBox(6000, "RAW: chua co thong so hinh\n"
                            "Vao LiveView (movie mode) roi TAT/BAT lai RAW video");
            printf("raw: refused, geometry %dx%d (enable RAW video in LiveView)\n",
                   res_x, res_y);
            goto cleanup;
        }
        if (OUTPUT_CRX && (use_h264_proxy() || RECORDING_H264))
        {
            /* Canon's movie recording uses the same encoder manager */
            DBG_REASON("refused: CRX with H.264");
            NotifyBox(5000, "CRX: turn OFF H.264 proxy");
            goto cleanup;
        }

        if (use_h264_proxy())
        {
            /* Canon's memory layout WILL change - free our buffers now */
            free_buffers();
            /* start H.264 recording */
            printf("Starting H.264...\n");
            ASSERT(!RECORDING_H264);
            movie_start();

            /* wait until our buffers are reallocated */
            while (shoot_mem_suite == 0 && srm_mem_suite == 0)
            {
                msleep(100);
            }
        }

        /* disable Canon's powersaving (30 min in LiveView) */
        powersave_prohibit();
        r8_keep_awake(1);
        /* wait for two frames to be sure everything is refreshed */
        wait_lv_frames(2);

        /* detect raw parameters (geometry, black level etc) */
        raw_set_dirty();
        if (!raw_update_params())
        {
            DBG_REASON("raw_update_params() failed (Raw detect error)");
            NotifyBox(5000, "Raw detect error");
            goto cleanup;
        }
        take_semaphore(settings_sem, 0);
        update_resolution_params();
        alloc_dram3();          /* DIGIC X: only held while recording */
        setup_buffers();
        setup_bit_depth();
        crm_clip = OUTPUT_CRM;
        const char * crm_why = crm_clip ? crm_clip_init() : 0;
        int crx_failed = crm_why ? !crx_refuse(crm_why) : OUTPUT_CRX && !crx_clip_start();
        give_semaphore(settings_sem);
        if (crx_failed)
        {
            goto cleanup;
        }

        /* create output file */
        /* Repair the PREVIOUS clip's trailing partial VIDF here: this point is a user action
         * long after Canon's boot/sensor-init window, whereas running the same FIO from the
         * first shoot task hit an INT-10h crash right after boot (CRASH80..82). */
        mlv_tail_repair();
        raw_movie_filename = get_next_raw_movie_file_name();
        if (raw_movie_filename && !crm_clip)
        {
            /* remember the name for the tail repair on the next module load */
            FILE *lf = FIO_CreateFile("ML/LOGS/LAST_MLV.TXT");
            if (lf) { FIO_WriteFile(lf, raw_movie_filename, strlen(raw_movie_filename)); FIO_CloseFile(lf); }
        }
        if (raw_movie_filename == NULL)
        {
            DBG_REASON("no output file name (get_next_raw_movie_file_name)");
            goto cleanup;
        }
        snprintf(chunk_filename[card_index], sizeof(chunk_filename[card_index]), "%s", raw_movie_filename);
        f = FIO_CreateFile(raw_movie_filename);
        if (!f)
        {
            DBG_REASON("FIO_CreateFile failed");
            NotifyBox(5000, "File create error");
            goto cleanup;
        }

        /* Need to start the recording of audio before the init of the mlv chunk */
        mlv_rec_call_cbr(MLV_REC_EVENT_STARTING, NULL);

        init_mlv_chunk_headers(&raw_info);
        audio_start();
        written_total[card_index] = written_chunk[card_index] =
            crm_clip ? crm_rec_open(f) : write_mlv_chunk_headers(f, mlv_chunk, card_index);
        if (!written_chunk[card_index])
        {
            DBG_REASON("file headers: wrote 0 bytes");
            NotifyBox(5000, "Card Full");
            goto cleanup;
        }
        hack_liveview(0);
        liveview_hacked = 1;

        /* try a sync beep (not very precise, but better than nothing) */
        if(sync_beep)
        {
            beep();
        }

        fps = fps_get_current_x1000();
        if (fps == 0)
        {
            DBG_REASON("fps_get_current_x1000()==0 (clip aborted right after header)");
            goto cleanup;
        }

        /* signal start of recording to the compression task */
        // FIXME SJE let's not use INT_MAX as a signal with meaning,
        // it's lazy and deceptive.  We should probably use an enum instead.
        msg_queue_post(compress_mq, INT_MAX);

        /* fake recording status, to integrate with other ml stuff (e.g. hdr video */
        set_recording_custom(CUSTOM_RECORDING_RAW);

        /* this will enable the vsync CBR and the other task(s) */
        write_log.start_ms = get_ms_clock();
        raw_recording_state = pre_record ? RAW_PRE_RECORDING : RAW_RECORDING;
    }
    else if (card_index == 1)
    {
        // Here we are the SD card task, wait for the main one to prepare everything
        while (raw_recording_state == RAW_PREPARING)
        {
            msleep(10);
        }
        get_next_chunk_file_name(raw_movie_filename, ++mlv_chunk, chunk_filename[card_index], card_index);
        f = FIO_CreateFile(chunk_filename[card_index]);
        if (!f)
        {
            NotifyBox(5000, "File create error");
            goto cleanup;
        }
        written_total[card_index] = written_chunk[card_index] = write_mlv_chunk_headers(f, mlv_chunk, card_index);
    }


    /* main recording loop */
    while (RAW_IS_RECORDING && lv)
    {
        if (buffer_full)
        {
            goto abort_and_check_early_stop;
        }

        if (card_index == 0 && audio_active)
        {
            int more;
            if (!audio_write(&f, &more, 0))
            {
                goto abort;
            }
        }
        
        if (use_h264_proxy())
        {
            if (raw_movie_filename != NULL
                && get_shooting_card()->drive_letter[0] == raw_movie_filename[0])
            {
                /* both H.264 and RAW on the same card? */
                /* throttle the raw recording task to make sure H.264 is not starving */
                /* fixme: this is open loop */
                msleep(20);
            }

            /* fixme: not very portable */
            if (get_current_dialog_handler() == &ErrCardForLVApp_handler)
            {
                /* emergency stop - free all resources ASAP to prevent crash */
                /* the video will be incomplete */
                NotifyBox(5000, "Emergency Stop");
                raw_recording_state = RAW_FINISHING;
                wait_lv_frames(2);

                if (card_spanning)
                    take_semaphore(write_queue_sem, 0);

                writing_queue_head = writing_queue_tail;

                if (card_spanning)
                    give_semaphore(write_queue_sem);
                break;
            }
        }

        if (card_spanning)
            take_semaphore(write_queue_sem, 0);

        int w_tail = writing_queue_tail; /* this one can be modified outside the loop, so grab it here, just in case */
        int w_head = writing_queue_head; /* this one is modified only here, but use it just for the shorter name */

        /* writing queue empty? nothing to do */ 
        if (w_head == w_tail)
        {
            if (card_spanning)
                give_semaphore(write_queue_sem);
            msleep(10);
            continue;
        }

        int first_slot = writing_queue[w_head];

        /* check whether the first frame was filled by EDMAC (it may be sent in advance) */
        /* we need at least one valid frame */
        
        if (slots[first_slot].status != SLOT_FULL)
        {
            if (card_spanning)
                give_semaphore(write_queue_sem);
            msleep(20);
            continue;
        }

        /* group items from the queue in a contiguous block - as many as we can */
        int last_grouped = w_head;
        
        int group_size = 0;
        for (int i = w_head; i != w_tail; INC_MOD(i, COUNT(writing_queue)))
        {
            int slot_index = writing_queue[i];
            if (slot_index < 0)
            {
                if (card_spanning)
                    give_semaphore(write_queue_sem);
                continue;
            }

            if (slots[slot_index].status != SLOT_FULL)
            {
                /* frame not yet ready - stop here */
                ASSERT(i != w_head);
                break;
            }

            /* consistency checks for VIDF slots */
            if (!slots[slot_index].is_meta && !crm_clip)
            {
                ASSERT(slot_read32(slot_index, offsetof(mlv_vidf_hdr_t, blockSize)) == (uint32_t) slots[slot_index].size);
                ASSERT(slot_read32(slot_index, offsetof(mlv_vidf_hdr_t, frameNumber)) == (uint32_t) slots[slot_index].frame_number - 1);
                
                if (OUTPUT_COMPRESSION)
                {
                    ASSERT(slots[slot_index].size < max_frame_size);
                }
            }

            if (group_size && group_size + slots[slot_index].size > MAX_WRITE_SIZE)
            {
                /* larger writes need two DMA calls */
                break;
            }

            /* TBH, I don't care if these are part of the same group or not,
             * as long as pointers are ordered correctly */
            if (slots[slot_index].dram_ch == slots[first_slot].dram_ch &&
                slots[slot_index].ptr == slots[first_slot].ptr + group_size)
            {
                last_grouped = i;
            }
            else
            {
                break;
            }
            
            group_size += slots[slot_index].size;
        }

        /* grouped frames from w_head to last_grouped (including both ends) */
        int num_frames = MOD(last_grouped - w_head + 1, COUNT(writing_queue));
        int free_slots = count_free_slots();
        
        /* if we are about to overflow, save a smaller number of frames, so they can be freed quicker */
        if (measured_write_speeds[card_index])
        {
            /* measured_write_speed unit: 0.01 MiB/s */
            /* FPS unit: 0.001 Hz */
            /* float: these numbers overflow 32-bit integers with DRAM Ch3 memory or fast cards */
            float avg_frame_size = (float) group_size / num_frames;
            float overflow_time = (float) free_slots * max_frame_size / avg_frame_size * 1000 / fps;
            /* better underestimate write speed a little */
            float write_speed = measured_write_speeds[card_index] * 0.85f * 1024 * 1024 / 100;
            int frame_limit = (int) MIN(overflow_time * write_speed / avg_frame_size, 1e6f);

            if (frame_limit >= 0 && frame_limit < num_frames)
            {
                //printf("will overflow in %d.%d seconds; writing %d/%d frames\n", overflow_time/10, overflow_time%10, frame_limit, num_frames);
                num_frames = MAX(1, frame_limit);
            }
        }
        
        int after_last_grouped = MOD(w_head + num_frames, COUNT(writing_queue));

        // remove these frames from the queue
        writing_queue_head = after_last_grouped;

        if (card_spanning)
            give_semaphore(write_queue_sem);

        /* write queue empty? better search for a new larger buffer */
        if (after_last_grouped == writing_queue_tail)
        {
            force_new_buffer = 1;
        }

        /* mark these frames as "writing" */
        /* also recompute group_size, as the group might be smaller than initially selected */
        group_size = 0;
        int meta_slots = 0;     /* non-VIDF blocks */
    
        for (int i = w_head; i != after_last_grouped; INC_MOD(i, COUNT(writing_queue)))
        {
            int slot_index = writing_queue[i];
            if (slot_index < 0)
                continue;

            if (OUTPUT_COMPRESSION && !slots[slot_index].is_meta)
            {
                ASSERT(slots[slot_index].size < max_frame_size);
            }

            if (slots[slot_index].status != SLOT_FULL)
            {
                bmp_printf(FONT_LARGE, 30, 70, "Slot check error");
                beep();
            }

            slots[slot_index].status = SLOT_WRITING;
            group_size += slots[slot_index].size;
            meta_slots += slots[slot_index].is_meta ? 1 : 0;
        }

        int t0 = get_ms_clock();
        if (!last_write_timestamp) last_write_timestamp = t0;
        idle_time[card_index] += t0 - last_write_timestamp;

        /* save a group of frames and measure execution time */
        if (!write_slots(&f, w_head, after_last_grouped, group_size, num_frames - meta_slots, card_index))
        {
            goto abort;
        }
        
        last_write_timestamp = get_ms_clock();
        writing_time[card_index] += last_write_timestamp - t0;

        /* for detecting early stops */
        last_block_size = MOD(after_last_grouped - w_head, COUNT(writing_queue));

        /* mark these frames as "free" so they can be reused */
        for (int i = w_head; i != after_last_grouped; INC_MOD(i, COUNT(writing_queue)))
        {
            if (i == writing_queue_tail)
            {
                bmp_printf( FONT_MED, 30, 110,
                    "Queue overflow"
                );
                beep();
            }

            int slot_index = writing_queue[i];
            if (slot_index < 0)
                continue;

            if (!slots[slot_index].is_meta)
            {
                int frame_status = get_frame_save_status(slot_index);
                if (frame_status == -1)
                { // next frame shows signs of overflow writing this frame
                    bmp_printf( FONT_MED, 30, 110,
                        "Data corruption at slot %d, frame %d, err %d ",
                        slot_index, slots[slot_index].frame_number, frame_status
                    );
                    beep();
                }
                else if (frame_status == 0)
                { // frame not yet saved
                    bmp_printf( FONT_MED, 30, 110,
                        "Frame incomplete at slot %d, frame %d ", slot_index, slots[slot_index].frame_number
                    );
                }
                
                if (slots[slot_index].frame_number != last_processed_frame + 1)
                {
                    /* FIXME: Frame order error is always presented when using Card Spanning, does frame order matter in this case? */
                    /* CRX: frames dropped by the encoder stage leave gaps */
                    if (!card_spanning && !OUTPUT_CRX)
                    {
                        bmp_printf(FONT_MED, 30, 110,
                                   "Frame order error: slot %d, frame %d, expected %d ",
                                   slot_index,
                                   slots[slot_index].frame_number,
                                   last_processed_frame + 1);
                        beep();
                    }
                }
                last_processed_frame++;
            }

            free_slot(slot_index);
        }
        
        /* remove these frames from the queue */
        writing_queue_head = after_last_grouped;

        /* error handling */
        if (0)
        {
abort:
            last_block_size = 0; /* ignore early stop check */
            if (card_index == 0)
            {
                audio_finish(NULL);     /* can't write any more */
            }

abort_and_check_early_stop:

            if (card_index == 0)
            {
                audio_finish(&f);
            }

            if (!RECORDING_H264 && card_index == 0 && !crx_no_frames)
            {
                /* faster writing speed that way */
                rec_step(REC_STEP_PAUSE_LV);
                PauseLiveView();
            }

            if (last_block_size > 3)
            {
                bmp_printf( FONT_MED, 30, 90, 
                    "Early stop (%d). Should have recorded a few more frames.", last_block_size
                );
                beep_times(last_block_size);
            }
            else
            {
                bmp_printf( FONT_MED, 30, 90, 
                    "Movie recording stopped automagically         "
                );
                /* this is error beep, not audio sync beep */
                beep_times(2);
            }
            break;
        }
    }

    if (!lv) DBG_REASON("LiveView went off");

    /* make sure the user doesn't rush to turn off the camera or something */
    gui_uilock(UILOCK_EVERYTHING);
    
    /* done, this will stop the vsync CBR and the copying task */
    raw_recording_state = RAW_FINISHING;
    if (card_index == 0) rec_step(REC_STEP_END);
    if (card_index == 0)
    {
        audio_finish(&f);
    }
    mlv_rec_call_cbr(MLV_REC_EVENT_STOPPING, NULL);

    /* wait until the other tasks calm down */
    wait_lv_frames(2);

    /* signal end of recording to the compression task */
    msg_queue_post(compress_mq, INT_MIN);

    set_recording_custom(CUSTOM_RECORDING_NOT_RECORDING);

    /* not if the encoder or the RAW frames stopped: Canon may wait for the same thing, and
     * the frames that are already in memory would never be saved */
    if (!RECORDING_H264 && card_index == 0 && !crx_no_frames)
    {
        /* faster writing speed that way */
        rec_step(REC_STEP_PAUSE_LV);
        PauseLiveView();

        /* PauseLiveView breaks UI locks - why? */
        gui_uilock(UILOCK_EVERYTHING);
    }

    /* write all queued blocks, if any */
    uint32_t msg_count = 0;
    msg_queue_count(mlv_block_queue, &msg_count);
    
    for(uint32_t msg = 0; msg < msg_count; msg++)
    {
        mlv_hdr_t *block = NULL;
        /* there is a block in the queue, try to get that block */
        if(!msg_queue_receive(mlv_block_queue, &block, 0))
        {
            if (!crm_clip)
            {
                /* when this block will get written, call the CBR */
                mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, block);

                /* use the write func to write the block */
                write_frames(&f, block, 0, block->blockSize, 0, card_index);
            }
            
            /* free the block */
            free(block);
        }
    }

    if (card_index == 0)
    {
        /* write remaining frames */
        /* H.264: we will be recording black frames during this time,
         * so there shouldn't be any starving issues - at least in theory */
        int flush_size = 0;
        int flush_frames = 0;
        int flush_head = writing_queue_head;
        rec_step(REC_STEP_FLUSH);
        for (; writing_queue_head != writing_queue_tail; INC_MOD(writing_queue_head, COUNT(writing_queue)))
        {
            bmp_printf( FONT_MED, 30, 110, 
                "Flushing buffers... %d frames left  ", MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue))
            );

            int slot_index = writing_queue[writing_queue_head];
            if (slot_index < 0)
                continue;

            /* the last frame may still be in the encoder, which gives up after 1 s */
            for (int i = 0; OUTPUT_CRX && slots[slot_index].status != SLOT_FULL && i < 150; i++)
            {
                msleep(10);
            }
            if (OUTPUT_CRX && slots[slot_index].status != SLOT_FULL)
            {
                /* compress_task hangs: this frame is the last one, and has no data */
                writing_queue_head = writing_queue_tail;
                break;
            }

            if (slots[slot_index].status != SLOT_FULL)
            {
                bmp_printf( FONT_MED, 30, 110, 
                    "Slot %d: frame %d not saved ", slot_index, slots[slot_index].frame_number
                );
                beep();
            }

            /* video frame consistency checks only for VIDF */
            if(!slots[slot_index].is_meta)
            {
                int frame_status = get_frame_save_status(slot_index);
                if (frame_status == -1)
                { // next frame shows signs of overflow writing this frame
                    bmp_printf( FONT_MED, 30, 110, 
                        "Data corruption at slot %d, frame %d, err %d ",
                        slot_index, slots[slot_index].frame_number, frame_status
                    );
                    beep();
                }
                else if (frame_status == 0)
                { // frame not yet saved
                    bmp_printf( FONT_MED, 30, 110,
                        "Frame incomplete at slot %d, frame %d ", slot_index, slots[slot_index].frame_number
                    );
                }

                if (slots[slot_index].frame_number != last_processed_frame + 1
                    && !card_spanning && !OUTPUT_CRX)
                {
                    bmp_printf( FONT_MED, 30, 110, 
                        "Frame order error: slot %d, frame %d, expected %d ", slot_index, slots[slot_index].frame_number, last_processed_frame + 1
                    );
                    beep();
                }
                last_processed_frame++;

                /* if it's a VIDF, then it should be smaller than the max frame size when compression is enabled */
                if (OUTPUT_COMPRESSION)
                {
                    ASSERT(slots[slot_index].size < max_frame_size);
                }
            }

            slots[slot_index].status = SLOT_WRITING;

            if (!flush_size)
            {
                flush_head = writing_queue_head;    /* first slot of the current group */
            }
            flush_size += slots[slot_index].size;
            flush_frames += slots[slot_index].is_meta ? 0 : 1;

            /* write this slot together with the next one? */
            int next = MOD(writing_queue_head + 1, COUNT(writing_queue));
            int next_slot = (next != writing_queue_tail) ? writing_queue[next] : -1;
            if (next_slot >= 0 && slots_contiguous(slot_index, next_slot) &&
                (!OUTPUT_CRX || slots[next_slot].status == SLOT_FULL) &&
                flush_size + slots[next_slot].size <= MAX_WRITE_SIZE)
            {
                continue;
            }

            if (indicator_display == INDICATOR_RAW_BUFFER) show_buffer_status();
            int t0 = get_ms_clock();
            if (!write_slots(&f, flush_head, next, flush_size, flush_frames, card_index))
            {
                DBG_REASON("write_frames failed (card full / write error)");
                NotifyBox(5000, (card_index == 0) ? "Card Full" : "SD Card Full");
                beep();
                break;
            }
            writing_time[card_index] += get_ms_clock() - t0;

            for (int i = flush_head; ; INC_MOD(i, COUNT(writing_queue)))
            {
                if (writing_queue[i] >= 0) free_slot(writing_queue[i]);
                if (i == writing_queue_head) break;
            }
            flush_size = flush_frames = 0;
        }
    }

    if (!written_total[card_index] || !f)
    {
        bmp_printf( FONT_MED, 30, 110, 
            "Nothing saved, card full maybe."
        );
        beep_times(3);
        msleep(2000);
    }

cleanup:
    if (card_index == 0)
    {
        audio_finish(NULL);     /* only if the clip did not start */
    }
    if (card_index == 0) rec_step(REC_STEP_HEADER);
    if (f && crm_clip)
        crm_close_file(&f);
    else if (f)
        finish_chunk(f, card_index);
    if (crm_clip && !crm_rec_frames(0) && raw_movie_filename != NULL)
        raw_movie_filename[0] = '\0';       /* already removed */
    if (!written_total[card_index]
        && raw_movie_filename != NULL && raw_movie_filename[0])
    {
        FIO_RemoveFile(raw_movie_filename);
        raw_movie_filename[0] = '\0';
    }

    if (card_index == 0) // avoid cleaning up twice on dual slot cams
    {
        /* post-mortem, written only now that REC has stopped */
        {
            char pm[640];
            int speed = write_speed_mib_x100(written_total[0], writing_time[0]);
            int n = snprintf(pm, sizeof(pm),
                "RAWREC: clip=%s reason=%s | fmt=%d fps=%d res=%dx%d vsync_calls=%d queued=%d "
                "written_frames=%d KB=%d skipped=%d buffer_full=%d slots=%d/%d dram3=%d "
                "req_bpp=%d hw_pack=0x%02X hw_xb=%d "
                "writes=%d KB_per_write=%d write_ms=%d idle_ms=%d write_speed=%d.%02d MiB/s\n",
                clip_name(), dbg_reason_txt, output_format, video_mode_fps, res_x, res_y,
                dbg_vsync_calls, dbg_frames_queued,
                dbg_frames_written, (int)(written_total[0] >> 10), skipped_frames,
                buffer_full, valid_slot_count, total_slot_count, dram3_mem ? 1 : 0,
                BPP, (unsigned)raw_lv_hw_pack_ctrl(), (int)(raw_lv_hw_stride() & 0x3FFFE),
                dbg_writes, dbg_writes ? (int)(written_total[0] / dbg_writes / 1024) : 0,
                writing_time[0], idle_time[0], speed / 100, speed % 100);
            if (n > (int)sizeof(pm) - 1) n = (int)sizeof(pm) - 1;   /* snprintf may truncate */
            log_append("ML/LOGS/RAWREC.LOG", pm, n);        /* one line per clip */
            if (raw_movie_filename && raw_movie_filename[0]) clip_log_write(pm, n);
            static char al[1024];
            rec_step(REC_STEP_LOG);
            if (dbg_writes && raw_movie_filename && raw_movie_filename[0])
            {
                clip_log_write(al, write_log_text(al, sizeof(al)));
            }
            n = audio_clip ? r8_audio_report(al, sizeof(al), audio_first_vidf) : 0;
            if (n && raw_movie_filename && raw_movie_filename[0]) clip_log_write(al, n);
            if (crm_clip && raw_movie_filename && raw_movie_filename[0])
            {
                n = crm_rec_report(al, sizeof(al));
                clip_log_write(al, n);
            }
            if (dbg_frames_written == 0)
                NotifyBox(8000, "RAW: 0 frames saved\n%s", dbg_reason_txt);
        }
        crx_clip_stop();
        take_semaphore(settings_sem, 0);
        free_buffers();
        restore_bit_depth();
        give_semaphore(settings_sem);

        /* everything saved, we can unlock the buttons */
        gui_uilock(UILOCK_NONE);

        if (liveview_hacked)
        {
            hack_liveview(1);
        }

        /* re-enable powersaving  */
        powersave_permit();
        r8_keep_awake(0);

        if (use_h264_proxy() && RECORDING_H264 &&
            get_current_dialog_handler() != &ErrCardForLVApp_handler)
        {
            /* stop H.264 recording */
            printf("Stopping H.264...\n");
            movie_end();
            while (RECORDING_H264) msleep(100);
            printf("H.264 stopped.\n");
        }

        ResumeLiveView();
        redraw();
        if (crm_clip && dbg_frames_written)
        {
            int lost, frames = crm_rec_frames(&lost);
            NotifyBox(10000, "%s.CRM: %d frames, %d lost\n%d KB/frame, %s\n%s", clip_name(), frames, lost,
                      (int)(crx_stat.size_sum / MAX(crx_stat.frames, 1) / 1024),
                      crm_rec_error() ? crm_rec_error() : "header OK", dbg_reason_txt);
        }
        raw_recording_state = RAW_IDLE;
        mlv_rec_call_cbr(MLV_REC_EVENT_STOPPED, NULL);
    }
}

static REQUIRES(GuiMainTask)
void raw_start_stop()
{
    if (!RAW_IS_IDLE)
    {
        printf("Stopping raw recording...\n");
        DBG_REASON("REC pressed");
        raw_recording_state = RAW_FINISHING;
        beep();
    }
    else
    {
        printf("Starting raw recording...\n");
        /* raw_rec_task will change state to RAW_PREPARING */
        gui_stop_menu();
        task_create("raw_rec_task1", 0x19, 0x1200, raw_video_rec_task, (void*)0);

        if (card_spanning)
        { // Create second task for SD card
            task_create("raw_rec_task2", 0x1a, 0x1200, raw_video_rec_task, (void*)1);
        }
    }
}

static MENU_SELECT_FUNC(raw_playback_start)
{
    if (RAW_IS_IDLE)
    {
        if (raw_movie_filename == NULL
            || raw_movie_filename[0] == '\0')
        {
            bmp_printf(FONT_MED, 20, 50, "Please record a movie first.");
            return;
        }
        if (crm_clip)
        {
            bmp_printf(FONT_MED, 20, 50, "CRM can't be played in the camera.");
            return;
        }
        mlv_play_file(raw_movie_filename);
    }
}

static MENU_UPDATE_FUNC(dram3_memory_update)
{
    if (!exmem_dram3_available())
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not available on this camera.");
    }
    else if (OUTPUT_COMPRESSION)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not used with lossless JPEG.");
    }
}

/* property.h defines this inside #ifdef CONFIG_R8, but -DCONFIG_R8 is passed to
 * the core build only, never to modules. Same ID, verified on R8 1.5.0
 * (see the PROP_HANDLER in src/propvalues.c). */
#ifndef PROP_MOVIE_POWER_SAVE_STANDBY_SETTING
#define PROP_MOVIE_POWER_SAVE_STANDBY_SETTING 0x800000D8
#endif

/* Sensor readout selector. Canon's "Standby: Low res." toggle lives in its own
 * movie menu; ML can flip the same property (PROP_MOVIE_POWER_SAVE_STANDBY_SETTING
 * = 0x800000D8) so the RAW resolution can be picked from here.
 * Write path is double-gated: CONFIG_PROP_REQUEST_CHANGE in features.h and
 * prop_write_allow[] in platform/R8.150/property_whitelist.h. */
static void raw_standby_lowres_select(void *priv, int delta)
{
    int *value = priv;
    int v;

    if (RECORDING)
    {
        NotifyBox(3000, "Stop recording first");
        return;
    }
    {
        /* CONFIG_PROP_REQUEST_CHANGE is off on this port: writing the property
         * would be a silent no-op, so say so instead of faking the toggle. */
        extern int prop_write_available(void);
        if (!prop_write_available())
        {
            NotifyBox(4000, "Prop writes disabled in this build\nSet Standby Low res in Canon menu");
            return;
        }
    }
    /* 0 = full readout (FHD 2064x1168 / 4K 6192x3496), 1 = low res (2064x688) */
    *value = COERCE(*value + delta, 0, 1);
    v = *value;
    {
        /* Length-safe write: Canon reports the length, we never guess it. */
        extern int prop_write_int(unsigned property, int value);
        extern int prop_len_of(unsigned property);
        if (!prop_write_int(PROP_MOVIE_POWER_SAVE_STANDBY_SETTING, v))
        {
            NotifyBox(4000, "Standby low res: write refused\n(prop len=%d)",
                      prop_len_of(PROP_MOVIE_POWER_SAVE_STANDBY_SETTING));
            return;
        }
    }
    NotifyBox(3000, "Standby low res: %s", v ? "ON (light RAW)" : "OFF (FHD/6K RAW)");
}

static MENU_UPDATE_FUNC(raw_readout_update)
{
    int rw = raw_info.width;
    int rh = raw_info.height;
    int rx = raw_capture_info.binning_x + raw_capture_info.skipping_x;
    int ry = raw_capture_info.binning_y + raw_capture_info.skipping_y;

    if (rw <= 0 || rh <= 0)
    {
        MENU_SET_VALUE("Enable RAW first");
        return;
    }

    if (rw <= 2100 && rh <= 720)
    {
        MENU_SET_VALUE("%dx%d (LowRes %dx%d)", rw, rh, rx, ry);
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Low res standby: flip the item above to OFF.");
    }
    else if (rw <= 2100)
    {
        MENU_SET_VALUE("%dx%d (FHD %dx%d)", rw, rh, rx, ry);
    }
    else if (rh >= 4000)
    {
        MENU_SET_VALUE("%dx%d (3:2 1:1)", rw, rh);
    }
    else
    {
        MENU_SET_VALUE("%dx%d (6K 1:1)", rw, rh);
    }
}

static MENU_UPDATE_FUNC(raw_playback_update)
{
    if ((thunk)mlv_play_file == (thunk)ret_0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "You need to load the mlv_play module.");
    
    if (raw_movie_filename != NULL
        && raw_movie_filename[0])
        MENU_SET_VALUE(raw_movie_filename + 17);
    else
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Record a video clip first.");
}

static struct menu_entry raw_format_menu[] =
{
    {
        .name = "Resolution",
        .priv = &resolution_index_x,
        /* The pickbox filters to the tested widths, plus 3840/6016 when
         * raw.tested_only = 0 (C-RAW 4K/6K test clips). */
        .max = COUNT(resolution_presets_x) - 1,
        .select = resolution_change_fine_value,
        .update = resolution_update,
        .choices = RESOLUTION_CHOICES_X,
    },
    {
        .name = "CRX size",
        .priv = &crx_size_index,
        .max = CRX_SIZE_COUNT - 1,
        .update = crx_size_update,
        .choices = CRX_SIZE_CHOICES,
        .help = "Width and height of CRX clips. Nothing else to set.",
        .help2 = "Full HD, 16:9.\n"
                 "16:9. Needs Canon 4K or movie crop, Standby low res OFF.\n"
                 "16:9. Needs Canon 4K or movie crop, Standby low res OFF.\n"
                 "Full sensor width, short bursts. Canon 4K, Standby low res OFF.\n"
                 "CinemaScope, short bursts. Canon 4K, Standby low res OFF.\n"
                 "Same view as Canon 4K, needs a 12-bit format. Canon 4K, no crop.\n"
                 "3:2 from the middle of the sensor. Canon 4K, Standby low res OFF.\n"
                 "4K UHD from the middle of the sensor, 1.6x crop. Canon 4K.\n",
    },
    {
        .name = "Max area",
        .priv = &max_area_mode,
        .max = 1,
        .help = "Use the largest window this video mode allows.",
        .help2 = "Overrides Resolution/Aspect: res_x = max, res_y = max.\n"
                 "Switch the camera to a 4K mode to see how big its raw tap is.",
    },
    {
        .name = "Aspect ratio",
        .priv = &aspect_ratio_index,
        .max = COUNT(aspect_ratio_choices) - 1,
        .update = aspect_ratio_update,
        .choices = aspect_ratio_choices,
    },
    {
        .name       = "Data format",
        .priv       = &output_format,
        .max        = 10,
        .select     = output_format_select,
        .update     = output_format_update,
        .choices    = CHOICES(
                        "14-bit",
                        "12-bit",
                        "10-bit",
                        "14-bit lossless",
                        "12-bit lossless",
                        "11...8-bit lossless",
                        "14-bit CRX lossless",
                        "12-bit CRX lossless",
                        "10-bit CRX lossless",
                        "12-bit C-RAW MLV",
                        "12-bit CRM (lossy)",
                      ),
        .help       = "Choose the output format (bit depth, compression) for the raw stream:",
        .help2      = "14-bit: native uncompressed format used in Canon firmware.\n"
                      "12-bit: uncompressed, 2 LSB trimmed (nearly lossless on current sensor).\n"
                      "10-bit: uncompressed, 4 LSB trimmed (small loss of detail in shadows).\n"
                      "14-bit compressed with Canon's Lossless JPEG. Recommended ISO < 100.\n"
                      "Signal divided by 4 before compression. Recommended ISO 100-1600.\n"
                      "Signal divided by 8/16/32/64 before compression, depending on ISO.\n"
                      "Canon's lossless CR3 encoder, 14-bit sensor data.\n"
                      "2 LSB trimmed by the sensor DMA, then lossless CR3.\n"
                      "4 LSB trimmed by the sensor DMA, then lossless CR3.\n"
                      "Canon's lossy C-RAW, 12-bit sensor data. Experimental.\n"
                      "Canon's lossy C-RAW in a .CRM file (Cinema RAW Light). Experimental.\n"
    },
    MENU_EOL,
};

static MENU_UPDATE_FUNC(mlv_audio_update)
{
    const char * why = audio_refused();
    if (!audio_supported)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not available on this camera.");
    }
    else if (mlv_audio && why && RAW_IS_IDLE)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "No sound now: %s.", why);
    }
}

static struct menu_entry raw_recording_menu[] =
{
    {
        .name = "Preview",
        .priv = &preview_mode,
        .max = 3,
        .choices = CHOICES("Auto", "Real-time", "Framing", "Frozen LV"),
        .help  = "Raw video preview (long half-shutter press to override):",
        .help2 = "Auto: ML chooses what's best for each video mode\n"
                 "Plain old LiveView (color and real-time). Framing is not always correct.\n"
                 "Slow (not real-time) and low-resolution, but has correct framing.\n"
                 "Freeze LiveView for more speed; uses 'Framing' preview if Global Draw ON.\n",
        .depends_on = DEP_GLOBAL_DRAW,
    },
    {
        .name    = "Sound in MLV",
        .priv    = &mlv_audio,
        .max     = 1,
        .update  = mlv_audio_update,
        .help    = "Record 48 kHz 16-bit stereo into the MLV. EXPERIMENTAL, not tested yet.",
        .help2   = "Levels and microphone: Canon menu, Sound recording.",
    },
    {
        .name    = "Pre-record",
        .priv    = &pre_record,
        .max     = 10,
        .update  = pre_recording_update,
        .help    = "Pre-records a few seconds of video into memory, discarding old frames.",
        .help2   = "Press REC twice: 1 - to start pre-recording, 2 - for normal recording.",
    },
    {
        .name    = "Rec trigger",
        .priv    = &rec_trigger,
        .max     = 3,
        .choices = CHOICES("OFF", "Half-shutter: start/pause", "Half-shutter: hold", "Half-shutter: pre only"),
        .help    = "Use external trigger to start/pause recording within a video clip.",
        .help2   = "Disabled (press REC as usual).\n"
                   "Press half-shutter to start/pause recording within the current clip.\n"
                   "Press and hold the shutter halfway to record (e.g. for short events).\n"
                   "Half-shutter to save only the pre-recorded frames (at least 1 frame).\n",
    },
    {
        .name = "Card Spanning",
        .priv = &card_spanning,
        .max = 1,
        .help  = "Span video file over SD + CF cards.",
        .help2 = "Can increase write speed.",
    },
    {
        .name = "Digital dolly",
        .priv = &dolly_mode,
        .max = 1,
        .help = "Smooth panning of the recording window (software dolly).",
        .help2 = "Use arrow keys (joystick) to move the window.",
    },
    MENU_EOL,
};

static struct menu_entry raw_memory_menu[] =
{
    {
        .name = "Use SRM memory",
        .priv = &use_srm_memory,
        .max = 1,
        .help = "Allocate memory from SRM job buffers (normally used for still capture).",
        .help2 = "Side effect: will show BUSY on the screen and might affect other functions.",
    },
    {
        .name = "Use DRAM3 memory",
        .priv = &use_dram3_memory,
        .max = 1,
        .update = dram3_memory_update,
        .help = "Record into DRAM channel 3 (DIGIC X), taken only while recording.",
        .help2 = "Canon can't use this memory until recording stops.",
    },
    {
        .name = "Small hacks",
        .priv = &small_hacks,
        .max = 1,
        .help  = "Slow down Canon GUI, disable auto exposure, white balance...",
    },
    {
        .name = "Card warm-up",
        .priv = &warm_up,
        .max = 7,
        .choices = CHOICES("OFF", "16 MB", "32 MB", "64 MB", "128 MB", "256 MB", "512 MB", "1 GB"),
        .help  = "Write a large file on the card at camera startup.",
        .help2 = "Some cards seem to get a bit faster after this.",
    },
    MENU_EOL,
};

static struct menu_entry raw_debug_menu[] =
{
    {
        .name = "CRX status on LCD",
        .priv = &crx_status_lcd,
        .max = 1,
        .help  = "CRX and CRM clips: frames, encoder step and card writes, 5 times per second.",
        .help2 = "OFF: nothing is drawn, the clip log still has everything.",
        .shidden = 1,   /* R8 only, see raw_rec_init */
    },
    {
        .name = "Show graph",
        .priv = &show_graph,
        .choices = CHOICES("OFF", "Buffers", "Buffer usage"),
        .max = 2,
        .help = "Displays a graph of the current buffer usage and expected frames.",
    },
    {
        .name = "Sync beep",
        .priv = &sync_beep,
        .max    = 1,
        .help = "Beeps on recording start for better sync.",
    },
    {
        .name   = "Show EDMAC",
        .priv   = &show_edmac,
        .max    = 1,
        .help   = "Plots the EDMAC read/write pointers within the source raw buffer.",
        .help2  = "If green (RD) is always above red (WR), it's safe to use single-buffering.",
    },
    {
        .name = "Standby low res",
        .priv = &standby_low_res,
        .max = 1,
        .select = raw_standby_lowres_select,
        .choices = CHOICES("OFF (FHD/6K RAW)", "ON (light RAW)"),
        .help = "Flip Canon's Standby: Low res. so the RAW readout matches your card.",
        .help2 = "OFF: FHD=2064x1168 (3x3), 4K=6192x3496 (1:1) - heavy, short bursts.\n"
                 "ON: 2064x688 (3x6) - light, long takes at 43 MB/s.",
    },
    {
        .name = "Sensor readout",
        .update = raw_readout_update,
        .icon_type = IT_ALWAYS_ON,
        .help = "Current Canon sensor readout & binning.",
        .help2 = "Read-only; changes when Standby low res or Canon movie mode changes.",
    },
    {
        .name = "Playback",
        .select = raw_playback_start,
        .update = raw_playback_update,
        .icon_type = IT_ACTION,
        .help = "Play back the last raw video clip.",
    },
    MENU_EOL,
};

static struct menu_entry raw_video_menu[] =
{
    {
        .name = "RAW video",
        .priv = &raw_video_enabled,
        .max = 1,
        .update = raw_main_update,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Record RAW video (MLV format, basic metadata). Sound: see RAW setting.",
        .help2 = "Press LiveView to start recording.",
    },
    {
        .name = "Format",
        .select = menu_open_submenu,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Resolution, aspect ratio, data format.",
        .children = raw_format_menu,
    },
    {
        .name = "RAW setting",
        .select = menu_open_submenu,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Preview, pre-record, Rec trigger, Card Spanning, Digital dolly.",
        .children = raw_recording_menu,
    },
    {
        .name = "Memory",
        .select = menu_open_submenu,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "SRM / DRAM3 buffers, small hacks, card warm-up.",
        .children = raw_memory_menu,
    },
    {
        .name = "RAW debug",
        .select = menu_open_submenu,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Graph, beep, EDMAC, standby low res, readout, playback.",
        .children = raw_debug_menu,
    },
    {
        .name   = "H.264 proxy",
        .priv   = &h264_proxy_menu,
        .max    = 1,
        .update = h264_proxy_update,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help   = "Record a H.264 video at the same time.",
        .help2  = "With the proxy, sound is in the H.264 file, not in the MLV.\n"
                  "Only fits the card in low-res standby (1920x540 RAW + 1080p H.264).",
    },
};


static REQUIRES(GuiMainTask)
unsigned int raw_rec_keypress_cbr(unsigned int key)
{
    if (!raw_video_enabled)
        return 1;

    if (!is_movie_mode())
        return 1;

    /* keys are only hooked in LiveView */
    if (!liveview_display_idle() && !RECORDING_RAW)
        return 1;

    /* if you somehow managed to start recording H.264, let it stop */
    if (RECORDING_H264 && !use_h264_proxy())
        return 1;
    
    /* block the zoom key while recording */
    if (!RAW_IS_IDLE && key == MODULE_KEY_PRESS_ZOOMIN)
        return 0;

    /* start/stop recording with the LiveView key */
    int rec_key_pressed = (key == MODULE_KEY_LV || key == MODULE_KEY_REC);
    
    /* ... or SET on 5D2/50D */
    if (cam_50d || cam_5d2) rec_key_pressed = (key == MODULE_KEY_PRESS_SET);
    
    if (rec_key_pressed)
    {
        printf("REC key pressed.\n");

        if (!compress_mq)
        {
            /* not initialized; block the event */
            return 0;
        }

        switch(raw_recording_state)
        {
            case RAW_IDLE:
            case RAW_RECORDING:
                raw_start_stop();
                break;
            
            case RAW_PRE_RECORDING:
            {
                if (rec_trigger) {
                    /* use the external trigger for pre-recording */
                    raw_start_stop();
                } else {
                    /* use REC key to trigger pre-recording */
                    pre_record_triggered = 1;
                }
                break;
            }
        }
        return 0;
    }

    /* half-shutter trigger keys */
    if (RAW_IS_RECORDING)
    {
        if (key == MODULE_KEY_PRESS_HALFSHUTTER)
        {
            switch (rec_trigger)
            {
                case REC_TRIGGER_HALFSHUTTER_START_STOP:
                {
                    pre_record_triggered = !pre_record_triggered;
                    break;
                }

                case REC_TRIGGER_HALFSHUTTER_HOLD:
                case REC_TRIGGER_HALFSHUTTER_PRE_ONLY:
                {
                    pre_record_triggered = 1;
                    break;
                }
            }
        }
        
        if (key == MODULE_KEY_UNPRESS_HALFSHUTTER)
        {
            switch (rec_trigger)
            {
                case REC_TRIGGER_HALFSHUTTER_HOLD:
                    pre_record_triggered = 0;
                    break;
            }
        }
    }
    
    /* panning (with arrow keys) */
    if (FRAMING_PANNING)
    {
        switch (key)
        {
            case MODULE_KEY_PRESS_LEFT:
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_RIGHT:
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_PRESS_UP:
                frame_offset_delta_y -= 2;
                return 0;
            case MODULE_KEY_PRESS_DOWN:
                frame_offset_delta_y += 2;
                return 0;
            case MODULE_KEY_PRESS_DOWN_LEFT:
                frame_offset_delta_y += 2;
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_DOWN_RIGHT:
                frame_offset_delta_y += 2;
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_PRESS_UP_LEFT:
                frame_offset_delta_y -= 2;
                frame_offset_delta_x -= 8;
                return 0;
            case MODULE_KEY_PRESS_UP_RIGHT:
                frame_offset_delta_y -= 2;
                frame_offset_delta_x += 8;
                return 0;
            case MODULE_KEY_JOY_CENTER:
                /* first click stop the motion, second click center the window */
                if (frame_offset_delta_x || frame_offset_delta_y)
                {
                    frame_offset_delta_y = 0;
                    frame_offset_delta_x = 0;
                }
                else
                {
                    frame_offset_y = 0;
                    frame_offset_x = 0;
                }
        }
    }
    
    return 1;
}

static REQUIRES(GuiMainTask)
unsigned int raw_rec_keypress_cbr_raw(unsigned int raw_event)
{
    struct event * event = (struct event *) raw_event;

    if (use_h264_proxy())
    {
        if (RAW_IS_PREPARING || RAW_IS_FINISHING)
        {
            /* some of these events are for starting/stopping H.264 */
            /* fixme: which ones exactly? */
            printf("Pass event %d %s\n", event->param, IS_FAKE(event) ? "(fake)" : "");
            return 1;
        }
    }

    int key = module_translate_key(event->param, MODULE_KEY_PORTABLE);
    return raw_rec_keypress_cbr(key);
}

static int preview_dirty = 0;

static int raw_rec_should_preview(void)
{
    if (!raw_video_enabled) return 0;
    if (!is_movie_mode()) return 0;

    /* keep x10 mode unaltered, for focusing */
    if (lv_dispsize == 10) return 0;

    /* framing is incorrect in modes with high resolutions
     * (e.g. x5 zoom, crop_rec) */
    int raw_active_width = raw_info.active_area.x2 - raw_info.active_area.x1;
    int raw_active_height = raw_info.active_area.y2 - raw_info.active_area.y1;
    int framing_incorrect =
        raw_active_width > 2000 ||
        raw_active_height > (video_mode_fps <= 30 ? 1300 : 720);

    /* some modes have Canon preview totally broken */
    int preview_broken = (lv_dispsize == 1 && raw_active_width > 2000);
    if (full_4k && lv_dispsize == 1) framing_incorrect = preview_broken = 0;    /* the picture of Canon's 4K */

    int prefer_framing_preview = 
        (full_4k)                    ? 0 :
        (res_x < max_res_x * 80/100) ? 1 :  /* prefer correct framing instead of large black bars */
        (res_x*9 < res_y*16)         ? 1 :  /* tall aspect ratio -> prevent image hiding under info bars*/
        (framing_incorrect)          ? 1 :  /* use correct framing in modes where Canon preview is incorrect */
                                       0 ;  /* otherwise, use plain LiveView */

    /* only override on long half-shutter press, when not autofocusing */
    /* todo: move these in core, with a proper API */
    static int long_halfshutter_press = 0;
    static int last_hs_unpress = 0;
    static int autofocusing = 0;

    if (!get_halfshutter_pressed())
    {
        autofocusing = 0;
        long_halfshutter_press = 0;
        last_hs_unpress = get_ms_clock();
    }
    else
    {
        if (lv_focus_status == 3)
        {
            autofocusing = 1;
        }
        if (get_ms_clock() - last_hs_unpress > 500)
        {
            long_halfshutter_press = 1;
        }
    }

    if (autofocusing)
    {
        /* disable our preview during autofocus */
        return 0;
    }

    if (PREVIEW_AUTO)
    {
        /* half-shutter overrides default choice */
        if (preview_broken) return 1;
        return prefer_framing_preview ^ long_halfshutter_press;
    }
    else if (PREVIEW_CANON)
    {
        return long_halfshutter_press;
    }
    else if (PREVIEW_ML)
    {
        return !long_halfshutter_press;
    }
    else if (PREVIEW_HACKED)
    {
        if (preview_broken) return 1;
        return (RAW_IS_RECORDING || prefer_framing_preview)
            ^ long_halfshutter_press;
    }
    
    return 0;
}

static REQUIRES(LiveVHiPrioTask) EXCLUDES(settings_sem)
unsigned int raw_rec_update_preview(unsigned int ctx)
{
    if (!compress_mq) return 0;

    /* just say whether we can preview or not */
    if (ctx == 0)
    {
        int enabled = raw_rec_should_preview();
        if (!enabled && preview_dirty)
        {
            /* cleanup the mess, if any */
            raw_set_dirty();
            preview_dirty = 0;
        }
        return enabled;
    }

    /* only consider speed when the recorder is actually busy */
    int queued_frames = MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue));
    int need_for_speed = (RAW_IS_RECORDING) && (
        (PREVIEW_HACKED && queued_frames > valid_slot_count / 8) ||
        (queued_frames > valid_slot_count / 4)
    );

    struct display_filter_buffers * buffers = (struct display_filter_buffers *) ctx;

    /* fixme: any call to raw_update_params() from another task
     * will reset the preview window (possibly during our preview)
     * resulting in some sort of flicker.
     * We'll take care of our own updates with settings_sem.
     * Raw overlays (histogram etc) seem to be well-behaved. */
    take_semaphore(settings_sem, 0);

    raw_set_preview_rect(skip_x, skip_y, full_4k ? F4K_SENSOR_W : res_x, full_4k ? F4K_SENSOR_H : res_y, 1);
    raw_force_aspect_ratio(0, 0);

    /* when recording, preview both full-size buffers,
     * to make sure it's not recording every other frame */
    static int fi = 0; fi = !fi;
    raw_preview_fast_ex(
        RAW_IS_RECORDING && !full_4k ? fullsize_buffers[fi] : (void*)-1,
        PREVIEW_HACKED && RAW_IS_RECORDING ? (void*)-1 : buffers->dst_buf,
        -1,
        -1,
        (need_for_speed && !get_halfshutter_pressed())
            ? RAW_PREVIEW_GRAY_ULTRA_FAST
            : RAW_PREVIEW_COLOR_HALFRES
    );

    give_semaphore(settings_sem);

    /* be gentle with the CPU, save it for recording (especially if the buffer is almost full) */
    msleep(
        (need_for_speed)
            ? ((queued_frames > valid_slot_count / 2) ? 1000 : 500)
            : 50
    );

    preview_dirty = 1;
    return 1;
}

static struct lvinfo_item info_items[] = {
    /* Top bar */
    {
        .name = "Rec. Status",
        .which_bar = LV_TOP_BAR_ONLY,
        .update = recording_status,
        .preferred_position = 50,
        .priority = 10,
    }
};

static unsigned int raw_rec_init()
{
    cam_eos_m = is_camera("EOSM", "2.0.2");
    cam_5d2   = is_camera("5D2",  "2.1.2");
    cam_50d   = is_camera("50D",  "1.0.9");
    cam_550d  = is_camera("550D", "1.0.9");
    cam_6d    = is_camera("6D",   "1.1.6");
    cam_600d  = is_camera("600D", "1.0.2");
    cam_650d  = is_camera("650D", "1.0.4");
    cam_7d    = is_camera("7D",   "2.0.3");
    cam_7d2   = is_camera("7D2",  "1.1.2");
    cam_70d   = is_camera("70D",  "1.1.2");
    cam_700d  = is_camera("700D", "1.1.5");
    cam_60d   = is_camera("60D",  "1.1.1");
    cam_100d  = is_camera("100D", "1.0.1");
    cam_500d  = is_camera("500D", "1.1.1");
    cam_1100d = is_camera("1100D", "1.0.5");

    cam_5d3_113 = is_camera("5D3",  "1.1.3");
    cam_5d3_123 = is_camera("5D3",  "1.2.3");
    cam_5d3 = (cam_5d3_113 || cam_5d3_123);

    if (cam_5d2 || cam_50d)
    {
       raw_video_menu[0].help = "Record RAW video. Press SET to start.";
    }

    int version = get_digic_version();
    if (version > 5)
    { // hide features unsupported on modern cams
        raw_memory_menu[2].shidden = 1; // Hide "Small hacks"
        small_hacks = 0;
    }

    crx_supported = is_camera("R8", "1.5.0");       /* ROM addresses in craw_crx.c */
    struct menu_entry *sc = raw_menu_entry_by_priv(raw_debug_menu, &crx_status_lcd);
    if (sc) sc->shidden = !crx_supported;
    audio_supported = is_camera("R8", "1.5.0");     /* ROM addresses in r8_audio.c */
    output_format_max =
        crx_supported ? OUTPUT_12BIT_CRM :
        version == 5  ? OUTPUT_AUTO_BIT_LOSSLESS :  // so far, only Digic 5 has working lossless JPEG
                        OUTPUT_10BIT_UNCOMPRESSED;

    if (output_format > output_format_max || (OUTPUT_COMPRESSION && version != 5))
    {
        output_format = OUTPUT_14BIT_NATIVE;
    }

    struct menu_entry *df = raw_menu_entry_by_priv(raw_format_menu, &output_format);
    if (df) df->max = output_format_max;

    crx_size_index = crx_size_valid(crx_size_index);
    size_menus_update();

    /* only when it will be used; later choices need a restart */
    if (crx_supported && FULL_4K) f4k_patch();

    menu_add("Movie", raw_video_menu, COUNT(raw_video_menu));

    /* hack: force proper alignment in menu */
    if (raw_format_menu[0].parent_menu) raw_format_menu[0].parent_menu->split_pos = 15;
    if (raw_recording_menu[0].parent_menu) raw_recording_menu[0].parent_menu->split_pos = 15;
    if (raw_memory_menu[0].parent_menu) raw_memory_menu[0].parent_menu->split_pos = 15;
    if (raw_debug_menu[0].parent_menu) raw_debug_menu[0].parent_menu->split_pos = 15;

    lvinfo_add_items(info_items, COUNT(info_items));

    return 0;
}

static unsigned int raw_rec_deinit()
{
    f4k_unpatch();
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(raw_rec_init)
    MODULE_DEINIT(raw_rec_deinit)
MODULE_INFO_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_VSYNC, raw_rec_vsync_cbr, 0)
    MODULE_CBR(CBR_VSYNC_SETPARAM, raw_rec_vsync_setparam_cbr, 0)
    MODULE_CBR(CBR_KEYPRESS_RAW, raw_rec_keypress_cbr_raw, 0)
    MODULE_CBR(CBR_SHOOT_TASK, raw_rec_polling_cbr, 0)
    MODULE_CBR(CBR_DISPLAY_FILTER, raw_rec_update_preview, 0)
    MODULE_NAMED_CBR("snd_rec_enabled", h264_proxy_snd_rec_cbr)
MODULE_CBRS_END()

MODULE_CONFIGS_START()
    /* Do NOT persist raw_video_enabled across reboots on R8: leaving RAW video
     * ON at boot blocks normal Canon H.264 movie modes and Open Gate. */
    MODULE_CONFIG(resolution_index_x)
    MODULE_CONFIG(res_x_fine)
    MODULE_CONFIG(max_area_mode)
    MODULE_CONFIG(aspect_ratio_index)
    MODULE_CONFIG(crx_size_index)
    MODULE_CONFIG(measured_write_speed)
    MODULE_CONFIG(pre_record)
    MODULE_CONFIG(rec_trigger)
    MODULE_CONFIG(card_spanning)
    MODULE_CONFIG(dolly_mode)
    MODULE_CONFIG(preview_mode)
    MODULE_CONFIG(use_srm_memory)
    MODULE_CONFIG(use_dram3_memory)
    MODULE_CONFIG(small_hacks)
    MODULE_CONFIG(crx_status_lcd)
    MODULE_CONFIG(warm_up)
    MODULE_CONFIG(sync_beep)
    MODULE_CONFIG(mlv_audio)
    MODULE_CONFIG(output_format)
    MODULE_CONFIG(standby_low_res)
    MODULE_CONFIG(h264_proxy_menu)
MODULE_CONFIGS_END()
