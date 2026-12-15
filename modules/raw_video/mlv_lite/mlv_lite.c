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
/* 3840 and 6016 are appended so the meaning of existing cfg indices does not change: they
 * are the C-RAW test widths (4K and full-sensor 6K). */
#define  RESOLUTION_CHOICES_X CHOICES("640","960","1280","1600","1920","2240","2560","2880","3072","3520","4096","5796","6200","3840","6016")

static const int aspect_ratio_presets_num[]      = {   5,    4,    3,       8,      25,     239,     235,      22,    2,     185,     16,    5,    3,    4,    12,    1175,    1,    1 };
static const int aspect_ratio_presets_den[]      = {   1,    1,    1,       3,      10,     100,     100,      10,    1,     100,      9,    3,    2,    3,    10,    1000,    1,    2 };
static const char * aspect_ratio_choices[] =       {"5:1","4:1","3:1","2.67:1","2.50:1","2.39:1","2.35:1","2.20:1","2:1","1.85:1", "16:9","5:3","3:2","4:3","1.2:1","1.175:1","1:1","1:2"};

/* config variables */

CONFIG_INT("raw.video.enabled", raw_video_enabled, 0);
/* Tested-only guard: refuse a clip whose geometry has never been verified on the body, so a
 * bad menu combination cannot write a garbage recording. 0 = allow anything (experiments). */
/* Default 0: the camera rewrites mlv_lite.cfg on shutdown and keeps only the keys it
 * already knew, so a hand-written "raw.tested_only = 0" disappears and the module silently
 * went back to refusing 2560x1440 ("geometry outside the tested set"). The menu whitelist
 * still limits the widths, so the guard being off by default is safe. */
static CONFIG_INT("raw.tested_only", raw_tested_only, 0);

/* C-RAW group C knobs (analysis/CRAW_CRX_CODE_REVIEW.md section 6).
 * craw.direct: encode straight from Canon's RAW LiveView frame instead of the
 *   mlv_lite DRAM3 slot (plan Phase 3). Off by default: the slot path is the
 *   one whose addresses are known to be valid.
 * craw.direct_fallback: set automatically at runtime when an encode takes more
 *   than 60% of the frame period, so a too-slow direct path degrades to the
 *   slot path instead of dropping every frame. */
CONFIG_INT("craw.direct", crx_direct_src, 0);
/* Descriptor sweep: the CRX descriptor layout is a guess, so expose the fields
 * we cannot justify. See craw_crx.c / craw_crx_encode(). */
CONFIG_INT("craw.desc_type",  crx_desc_type,  0);
CONFIG_INT("craw.desc_word4", crx_desc_word4, 0);
CONFIG_INT("craw.desc_word8", crx_desc_word8, 0);
CONFIG_INT("craw.desc_word9", crx_desc_word9, 0);
/* Crop skip into the RAW tap, in tap pixels. The CRX descriptor points at the start of
 * Canon's RAW surface, and that surface begins with the sensor's optical-black strip: a
 * decoded M13-2346 frame (1920x1080, direct mode) has its leftmost 154 columns sitting at
 * exactly the black level while the 1920x540 clip showed 50, i.e. the band width depends on
 * the readout mode. Until this knob existed every C-RAW clip was encoded from column 0, so
 * the exported frame carried that black band as a "strange crop". Offset applied by
 * craw_crx_encode(): skip_y * line_bytes + skip_x * src_bpp / 8. */
/* 154 columns is what the decoded 6016x3400 and 1920x1080 direct-mode clips actually show
 * as the optical-black strip; default it instead of relying on the cfg, for the same
 * cfg-rewrite reason as raw.tested_only above. */
CONFIG_INT("craw.skip_x", crx_skip_x, 154);
CONFIG_INT("craw.skip_y", crx_skip_y, 0);
/* Number of descriptor entries handed to StartEncode: Canon sends 1 or 2
 * depending on a mode field (0xE05AF87A), we always sent 1. Diagnostic knob. */
CONFIG_INT("craw.ndesc", crx_ndesc, 1);
/* Requested encoder depth. KEEP 14.
 *
 * desc+0x14 (word 5) is the bit depth of the SOURCE buffer, not an "output depth":
 * CRawEncIni reads it with ldrb and computes the read stride as line*bpp/8
 * (0xE0882864, 0xE08828A4), and the C-RAW branch (profile 0x13) requires exactly 14
 * (0xE088F5A2 `cmp #0xe`). See analysis/CRX_DESC_R8_LAYOUT.md sections 4.1/8. Sending
 * 12 or 10 there makes the encoder read a 12/10-bit stride from 14-bit data: either the
 * worker ASSERTS after StartEncode already returned success, or the frame is silently
 * garbage. craw_crx_start() therefore forces desc[5] back to the source depth; this knob
 * is diagnostic only. */
CONFIG_INT("craw.enc_bpp", crx_enc_bpp_cfg, 14);
/* Historical ML 12-bit route, applied to C-RAW: instead of asking Canon's encoder for a
 * smaller bit depth (impossible on the user path - MVR_ctx+0x37E is hardwired to 14 at
 * 0xE07B96DC), divide the sensor stream by 4 first with the digital-gain register, so the
 * data only occupies 12 bits inside the proven 14-bit container. Entropy drops ~2 bits per
 * pixel and the CRX stream gets smaller, exactly like ML's "12-bit lossless" on 5D3 did
 * (bpp_digital_gain + raw_lv_request_digital_gain, src/raw.c:2820). Lossy: the 2 LSB are
 * gone before the encoder sees them. 0 = off (full 14-bit). */
CONFIG_INT("craw.gain12", crx_gain12, 0);
/* Geometry actually written into the descriptor (0 = use the container). Lets one
 * card cycle probe "is line/w relationship right?" without changing res_x/aspect. */
CONFIG_INT("craw.desc_w", crx_desc_w, 0);
CONFIG_INT("craw.desc_h", crx_desc_h, 0);
/* How long craw_crx_release() waits for the free callback, in ms (0 = 100).
 * Raise it if free timeouts appear; lower it to keep frames fast. */
CONFIG_INT("craw.release_ms", crx_release_ms, 0);
/* FreeEncBuffer is asynchronous: its event-4 handler calls cb(ctx,0,0) from the
 * algsmgr task and then unlinks the result node from the list at mgr+0x120.
 * craw.free_wait=1 waits for that callback and for the list to drain, both
 * bounded. See analysis/CRX_MGR_R8_FIELDS.md sections 3 and 7. */
CONFIG_INT("craw.free_wait", crx_free_wait, 1);
static int crx_direct_fallback = 0;      /* runtime, per clip */
static int crx_direct_slow_hits = 0;
static int crx_warned_cpu_src = 0;
static int crx_direct_logged = 0;
static int crx_frames_encoded = 0;      /* per clip; frame 0 gets a longer timeout */
/* Defined further down (group C); the LiveView latch below needs them earlier. */
static int      crx_direct_available(void);
static uint64_t crx_direct_src_addr(void);

static int crx_enc_bpp_used = 14;        /* depth actually requested this clip */
static int crx_clip_active = 0;          /* craw_crx_start() was called for this clip */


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
 * paths below and written to ML/LOGS/RAWREC.LOG after REC stops (never while
 * LiveView is streaming - SD writes then starve Canon's INT-10h). */
static volatile int dbg_vsync_calls;
static volatile int dbg_frames_queued;
/* Frames actually written in this clip, accumulated ACROSS chunks. It cannot be
 * chunk_frame_count[]: finish_chunk() zeroes that one (line ~3553) before the
 * post-mortem reads it, which is why a healthy 301-frame clip reported
 * "written_frames=0" and a bogus "RAW: 0 frames saved" box. */
static volatile int dbg_frames_written;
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

static CONFIG_INT("raw.output_format", output_format, 3);
/* mirror of Canon's "Standby: Low res." movie setting */
static CONFIG_INT("raw.standby_low_res", standby_low_res, 1);
#define OUTPUT_14BIT_NATIVE 0
#define OUTPUT_12BIT_UNCOMPRESSED 1
#define OUTPUT_10BIT_UNCOMPRESSED 2
#define OUTPUT_14BIT_LOSSLESS 3
#define OUTPUT_12BIT_LOSSLESS 4
#define OUTPUT_AUTO_BIT_LOSSLESS 5
#define OUTPUT_10BIT_CRX 6
#define OUTPUT_12BIT_CRX 7
/* Experimental 12-bit CRX: this is NOT the C-RAW profile. CRawEncIni asserts unless
 * the C-RAW profile carries bpp == 14 (0xE088F5A2), so a 12-bit stream can only go
 * through the plain lossless branch (profile != 0x13), which accepts bpp >= 8. That
 * requires the sensor tap itself to be 12-bit, so the container/pitch follow BPP = 12
 * and setup_bit_depth() requests raw_lv_request_bpp(12). Opt-in only. */
#define OUTPUT_12BIT_CRX_EXP 8
/* C-RAW: Canon's own lossless encoder (algsmgr) writes a CRXV record per VIDF.
 * It is deliberately NOT part of OUTPUT_COMPRESSION: the RAW source frames are
 * still captured, sized and EDMAC-aligned exactly like the uncompressed path, so
 * slots/max_frame_size/DRAM3/alignment stay byte-for-byte the working code. Only
 * the writer differs. LJ92 (OUTPUT_COMPRESSION) stays 3..5 and is dead on DIGIC X. */
#define OUTPUT_COMPRESSION (output_format>2 && output_format<6)
#define OUTPUT_CRX         (output_format>=6)
/* REQUESTED encoder profile (10 or 12). NOTE: this is only what the menu asks
 * for. The descriptor given to Canon's encoder always declares the SOURCE as
 * 14-bit (desc[5]=14, desc[7]=line stride of the 14-bit container): changing
 * desc[5] would change how the encoder interprets the pitch and read the wrong
 * rows. Whether 10 vs 12 is actually honoured is an open measurement - see the
 * bits/px table in analysis/CRAW_TEST_PROTOCOL.md. */
#define CRX_ENC_BPP        (output_format == OUTPUT_10BIT_CRX ? 10 : 12)

/* container BPP (variable for uncompressed, always 14 for lossless JPEG) */
static const int bpp_container[] = { 14, 12, 10, 14, 14, 14, 14, 14, 12 };

/* "fake" lower bit depths using digital gain (for lossless JPEG) */
//static const int bpp_digi_gain[] = { 14, 14, 14, 14, 12, 11, 10,  9,  8 };

#define BPP     bpp_container[output_format]
#define BPP_D   (raw_digital_gain_ok() ? bpp_digital_gain() : 14)

static int bpp_digital_gain()
{
    /* C-RAW: the native 14-bit stream goes to Canon's encoder unchanged (desc[0x14]
     * must equal 14, see the CONFIG_INT("craw.enc_bpp") note). mlv_lite's own digital
     * gain must stay off or the frame would be shifted down twice. */
    if (OUTPUT_CRX)
    {
        /* Standard C-RAW keeps the native 14-bit stream. With craw.gain12 the stream is
         * divided by 4 first (digital gain 1024) so the encoder only ever sees 12-bit
         * values; the descriptor still says 14, which is what Canon requires. */
        return crx_gain12 ? 12 : 14;
    }

    if (output_format <= OUTPUT_14BIT_LOSSLESS)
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

static GUARDED_BY(settings_sem) void * fullsize_buffers[2];         /* original image, before cropping, double-buffered */
static GUARDED_BY(LiveViewTask) int fullsize_buffer_pos = 0;        /* which of the full size buffers (double buffering) is currently in use */

// Protect frame slots and the write queue, for card spanning
static struct semaphore *write_queue_sem = NULL;

static volatile                 struct frame_slot slots[1023];      /* frame slots */
static GUARDED_BY(settings_sem) int total_slot_count = 0;           /* how many frame slots we have (including the reserved ones) */
static GUARDED_BY(settings_sem) int valid_slot_count = 0;           /* total minus reserved */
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
    if (lv_dispsize > 1 || raw_rec_should_preview() || !raw_video_enabled)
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

    if (OUTPUT_COMPRESSION)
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
    int left_margin = (raw_info.active_area.x1 + 7) & ~7;
    int top_margin  = (raw_info.active_area.y1 + 1) & ~1;

    int sx = left_margin + (max_res_x - res_x) / 2;
    int sy = top_margin  + (max_res_y - res_y) / 2;

    if (FRAMING_PANNING)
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
    int left_margin  = (raw_info.active_area.x1 + 7) & ~7;   /* ceil rounding to multiple of 8 pixels */
    int right_margin = (raw_info.active_area.x2 + 0) & ~7;   /* floor rounding */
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

    if (!OUTPUT_COMPRESSION)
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

    if (OUTPUT_COMPRESSION)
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
    if (OUTPUT_COMPRESSION == 0)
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

    int avg_frame_size = (OUTPUT_COMPRESSION)
         ? frame_size_uncompressed / 100 * get_estimated_compression_ratio()
         : max_frame_size;
    int capture_speed = avg_frame_size / 1000 * fps;
    int buffer_fill_speed = capture_speed - write_speed;

    if (buffer_fill_speed <= 0)
        return INT_MAX;
    
    float buffer_fill_time = available_slots * avg_frame_size / (float) buffer_fill_speed;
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
            OUTPUT_COMPRESSION ? " (%d%%)" : "",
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
    return camera_crop * (sensor_res_x / sampling_x) / res_x;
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

/* Only geometries that have actually been recorded AND decoded on the R8 are offered. The
 * menu used to show 640..6200; most of those either drop every frame or cannot be decoded
 * by the tools in this repo. Keep the list short and explicit. */
static const int r8_tested_widths[] = { 1920, 2560 };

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
        /* pickbox: only walk the tested widths (see r8_tested_widths). */
        int cur = resolution_index_x;
        for (int step = 0; step < COUNT(resolution_presets_x); step++)
        {
            cur = (cur + (delta < 0 ? COUNT(resolution_presets_x) - 1 : 1)) % COUNT(resolution_presets_x);
            int w = resolution_presets_x[cur];
            int ok = 0;
            for (int k = 0; k < COUNT(r8_tested_widths); k++)
                if (w == r8_tested_widths[k])
                    ok = 1;
            if (!raw_tested_only && (w == 3840 || w == 6016))
                ok = 1;
            if (ok)
                break;
        }
        resolution_index_x = cur;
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

/* Tested aspects only: 16:9 (10) and 3:2 (12). Everything else was never recorded. */
static const int r8_tested_aspects[] = { 10, 12, 11, 7 };
/* 10 = 16:9 (3840x2160), 12 = 3:2 (3840x2560), 11 = 5:3 (3840x2304), 7 = 8:5 (3840x2400).
 * The two extra ratios exist for the 10-bit 50p height sweep: level 5.x MaxLumaPs is 8,912,896
 * (2321 rows at 3840), so 2304 is the last height below the boundary and 2400/2560 are above. */

static MENU_UPDATE_FUNC(aspect_ratio_update)
{
    if (!raw_video_enabled || !lv)
    {
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Enable RAW video first.");
        MENU_SET_VALUE("N/A");
        return;
    }

    /* Snap to a tested aspect: only 16:9 and 3:2 have ever been recorded, and a wrong
     * aspect silently changes the geometry the encoder is asked for. */
    {
        int tested = 0;
        for (int k = 0; k < COUNT(r8_tested_aspects); k++)
            if (aspect_ratio_index == r8_tested_aspects[k])
                tested = 1;
        if (!tested)
        {
            aspect_ratio_index = r8_tested_aspects[0];
            MENU_SET_WARNING(MENU_WARN_INFO, "Only 16:9 and 3:2 are tested on R8.");
        }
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

static MENU_UPDATE_FUNC(output_format_update)
{
    refresh_raw_settings(0);

    /* NOTE: -DCONFIG_R8 is passed to the CORE build only, never to modules
     * (see the note near PROP_MOVIE_POWER_SAVE_STANDBY_SETTING below), so this
     * must be a runtime check: get_digic_version() returns 10 on DIGIC X.
     * Lossless-JPEG modes (3..5) were never ported for DIGIC X; selecting them
     * would silently record plain 14-bit, so refuse and fall back. */
    if (get_digic_version() >= 10 &&
        output_format >= OUTPUT_14BIT_LOSSLESS && output_format <= OUTPUT_AUTO_BIT_LOSSLESS)
    {
        output_format = OUTPUT_14BIT_NATIVE;
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING,
            "Lossless JPEG chua ho tro tren R8 - dung 14-bit hoac CRX");
    }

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
        case OUTPUT_10BIT_CRX:
        case OUTPUT_12BIT_CRX:
            MENU_SET_RINFO("C-RAW");
            break;
        case OUTPUT_12BIT_CRX_EXP:
            /* 12-bit source through the plain lossless profile: expected to be ~30%
             * smaller than 14-bit CRX, but unproven - label it as an experiment. */
            MENU_SET_RINFO("CRX12 exp");
            break;
        default:
            MENU_SET_RINFO("~%d%%", get_estimated_compression_ratio());
            break;
    }

    if (OUTPUT_CRX)
    {
        /* Canon's lossless CR3 stream; the displayed depth is what we ask the
         * encoder for, not BPP_D (which stays 14 - no digital gain). */
        MENU_SET_VALUE("CRX (req %d-bit)", CRX_ENC_BPP);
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

        /* fixme: duplicate code (shrink_slot, frame_size_uncompressed etc) */
        slots[total_slot_count].payload_size = 
            (OUTPUT_COMPRESSION) ? max_frame_size - VIDF_HDR_SIZE - 4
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
        if (group_size + max_frame_size > 0xFFFE * 512)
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
    
    add_reserved_slots((void*)ptr, dram_ch, group_size / max_frame_size);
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

/* DIGIC X: take DRAM Ch3 for this recording. Uncompressed output only:
 * lossless compression is not ported to DIGIC X, and its output path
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
    /* invalidate current buffers */
    configured_max_frame_size = 0;
    configured_fullres_buf_size = 0;
    configured_pre_recording_settings = 0;
    total_slot_count = 0;
    valid_slot_count = 0;

    /* this buffer is allocated from one of the suites -> nothing to do */
    fullsize_buffers[0] = 0;

    if (fullsize_buffers[1] && raw_info.buffer)
    {
        ASSERT(fullsize_buffers[1] == UNCACHEABLE(raw_info.buffer));
    }
    fullsize_buffers[1] = 0;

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
    fullsize_buffers[0] = fullsize_buffers[1] = 0;

    if (fullres_buf_size > 20 * 1024 * 1024 - 1024 && !OUTPUT_COMPRESSION)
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
                speed[i] += written_total[i] * 100 / 1024 / writing_time[i]; // KiB and msec -> MiB/s x100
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

    /* Use background priority 0x1C on DIGIC X (0x0F preempts Canon ISP tasks). */
    ASSERT(((uint32_t)task_create("compress_task", 0x1C, 0x1000, compress_task, (void*)0) & 1) == 0);
    raw_rec_runtime_inited = 1;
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
    uint32_t old_int = cli();

    int i = slot_index;
    if (i < 0)
        return;

    /* round to 512 multiples for file write speed - see frame_size_padded */
    int new_size = (VIDF_HDR_SIZE + new_frame_size + 4 + 511) & ~511;
    int old_size = slots[i].size;
    int dif_size = old_size - new_size;
    ASSERT(dif_size >= 0);

    //printf("Shrink slot %d from %d to %d.\n", i, old_size, new_size);
    
    if (dif_size ==  0)
    {
        /* nothing to do */
        sei(old_int);
        return;
    }

    slots[i].size = new_size;
    slots[i].payload_size = new_frame_size;
    slot_write32(i, offsetof(mlv_vidf_hdr_t, blockSize), slots[i].size);

    int linked =
        (i+1 < total_slot_count) &&
        (slots[i+1].status == SLOT_FREE || slots[i+1].status == SLOT_RESERVED) &&
        (slots[i+1].dram_ch == slots[i].dram_ch) &&
        (slots[i+1].ptr == slots[i].ptr + old_size);

    if (linked)
    {
        /* adjust the next slot from the same chunk (increase its size) */
        slots[i+1].ptr  -= dif_size;
        slots[i+1].size += dif_size;
        
        /* if it's big enough, mark it as available */
        if (slots[i+1].size >= max_frame_size)
        {
            if (slots[i+1].status == SLOT_RESERVED)
            {
                //printf("Slot %d becomes available (%d >= %d).\n", i, slots[i+1].size, max_frame_size);
                slots[i+1].status = SLOT_FREE;
                valid_slot_count++;
            }
            else
            {
                /* existing free slots will get shifted, without changing their size */
                ASSERT(slots[i+1].size - dif_size == max_frame_size);
                ASSERT(slots[i+1].status == SLOT_FREE);
            }
            shrink_slot(i+1, max_frame_size - VIDF_HDR_SIZE - 4);
            ASSERT(slots[i+1].size == max_frame_size);
        }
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

        /* CRX direct: these frames were captured BEFORE the trigger and were
         * deliberately not latched, yet the writer will pop one ring entry per
         * frame it writes. Push a 0 sentinel for each of them so the FIFO stays
         * aligned; the consumer treats 0 as "no address" and falls back to the
         * live register (counted as stale) instead of stealing a later frame's
         * address (review N1). */
        if (OUTPUT_CRX && crx_direct_src && !crx_direct_fallback && crx_direct_available())
            craw_crx_latch_src(0);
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

        int slot_index = msg & 0xFFFF;
        if (slot_index < 0)
            continue;

        int fullsize_index = msg >> 16;

        /* we must receive a slot marked as "capturing in progress" */
        ASSERT(slots[slot_index].status == SLOT_CAPTURING);
        ASSERT(slots[slot_index].ptr);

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
    vidf_hdr.cropPosX = (skip_x + 7) & ~7;
    vidf_hdr.cropPosY = skip_y & ~1;
    vidf_hdr.panPosX = skip_x;
    vidf_hdr.panPosY = skip_y;
    slot_write_vidf_hdr(capture_slot, &vidf_hdr);

    /* CRX direct source: latch THIS frame's surface address now, in the LiveView
     * task, so the writer encodes frame N from frame N (review finding P1).
     * Never latch during RAW_PRE_RECORDING: those frames do not enter
     * writing_queue here, so latching them desyncs the FIFO (review A1). */
    if (raw_recording_state != RAW_PRE_RECORDING &&
        OUTPUT_CRX && crx_direct_src && !crx_direct_fallback && crx_direct_available())
        craw_crx_latch_src((uint64_t)crx_direct_src_addr());

    //~ printf("saving frame %d: slot %d ptr %x\n", frame_count, capture_slot, ptr);

    /* copy current frame to our buffer and crop it to its final size */
    /* for some reason, compression cannot be started from vsync */
    /* let's delegate it to another task */
    if (!compress_mq) { DBG_REASON("compress_mq missing"); buffer_full = 1; return; }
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
    
    /* double-buffering */
    raw_lv_redirect_edmac(fullsize_buffers[fullsize_buffer_pos % 2]);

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
            snprintf(filename, sizeof(filename), "%s/%s%04d.MLV", get_cf_dcim_dir(), get_file_prefix(), MOD(get_shooting_card()->file_number + number, 10000));
        }
        else
        {
            /**
             * Get unique file names from the current date/time
             * last field gets incremented if there's another video with the same name
             */
            snprintf(filename, sizeof(filename), "%s/M%02d-%02d%02d.MLV", get_cf_dcim_dir(), now.tm_mday, now.tm_hour, COERCE(now.tm_min + number, 0, 99));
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

/* update the frame count and close the chunk */
static REQUIRES(RawRecTask)
void finish_chunk(FILE *f, int card_index)
{
    file_hdr[card_index].videoFrameCount = chunk_frame_count[card_index];
    
    /* call the CBRs which may update fields */
    mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, (mlv_hdr_t *)&file_hdr[card_index]);
    
    FIO_SeekSkipFile(f, 0, SEEK_SET);
    FIO_WriteFile(f, &file_hdr[card_index], file_hdr[card_index].blockSize);
    FIO_CloseFile(f);
    chunk_frame_count[card_index] = 0;
}

/* This saves a group of frames, also taking care of file splitting if required.
   Parameter num_frames is meant for counting the VIDF blocks for updating MLVI header.
 */
/* ptr: CPU address, or bus address on DRAM channel dram_ch (DRAM Ch3 slots) */
static int write_buffer(FILE *f, void *ptr, int dram_ch, int size)
{
    if (dram_ch)
    {
        return FIO_WriteFileIBus(f, ((uint64_t)dram_ch << 32) | (uint32_t)ptr, size);
    }
    return FIO_WriteFile(f, ptr, size);
}

/* ---- C-RAW writer ---------------------------------------------------------
 *
 * Replaces the raw frame body with a CRXV record produced by Canon's encoder.
 * The RAW capture side is untouched: the slot still holds VIDF_HDR_SIZE + raw
 * bytes at 14 bpp, exactly like the 14-bit uncompressed path, so slot sizing,
 * EDMAC alignment and DRAM Ch3 usage stay identical.
 *
 * The VIDF header is rebuilt from the per-frame template (same crop/pan/timestamp
 * fields) with blockSize covering header + CRXV. Body layout, per the EOS R fork:
 *   'CRXV' ver n hs | sizes[n] at +32 | CMP1 main header | n bitstream chunks
 * The main header and the chunks live in IBus-only memory, so they are streamed
 * straight to the card with FIO_WriteFileIBus - no CPU copy, no HPCopy.
 */
/* --- group C: direct encoder source -------------------------------------
 *
 * Canon's Mem1WritePath publishes the RAW LiveView frame it just wrote:
 *   state+0x88  u64 IBus address of this frame - complete, channel included,
 *               the same value Canon hands to set_address64(8, ...) (consts.h:161)
 *   The DRAM-channel "region" byte is NOT in this struct: consts.h:171 puts it
 *   at RAW_LV_EDMAC_CHANNEL_ADDR (0xD2430200) + 0xa0. Reading 0x16078+0xa0 (as
 *   an earlier version did) returns unrelated RAM - it produced a channel of 8
 *   and rewrote the valid Ch2 address.
 * Encoding straight from is saves the slot copy. It is OFF by default because
 * the address/channel convention is only half-verified (review finding B3) and
 * the slot path is the known-good one; the log records everything needed to
 * decide when it is safe to turn on.
 */
#define CRX_RAWLV_BASE  0x00016078u   /* RAW_LV_IMGC_STATE (consts.h) */

/* RAW LiveView surface width in pixels (consts.h RAW_LV_WIDTH, +0x58). */
static int crx_surface_width(void)
{
    int w = *(volatile int *)(uintptr_t)(CRX_RAWLV_BASE + 0x58);
    return (w > 0 && w < 65536) ? w : 0;
}

static int crx_direct_available(void)
{
    return *(volatile uint32_t *)(uintptr_t)CRX_RAWLV_BASE ? 1 : 0;
}

static uint64_t crx_direct_src_addr(void)
{
    return *(volatile uint64_t *)(uintptr_t)(CRX_RAWLV_BASE + 0x88);
}

/* Encode time budget: the plan says fall back to the slot path when an encode
 * costs more than 60% of the frame period (Phase 3 acceptance). */
static void crx_note_encode_time(int ms)
{
    int fps = fps_get_current_x1000();
    int frame_ms;

    if (fps <= 0) return;
    frame_ms = 1000000 / fps;
    if (frame_ms <= 0) return;

    if (!crx_direct_src || crx_direct_fallback) return;

    if (ms * 10 > frame_ms * 6)
    {
        if (++crx_direct_slow_hits >= 2)
        {
            /* Falling back to the slot mid-clip is only safe when both sources
             * have the same pitch: the encoder line was fixed at start(). */
            if (crx_surface_width() > 0 && crx_surface_width() != res_x)
            {
                printf("C-RAW: direct path too slow, but surface pitch %d != %d - "
                       "cannot fall back mid-clip; skipping frames instead\n",
                       crx_surface_width(), res_x);
                return;
            }
            crx_direct_fallback = 1;
            printf("C-RAW: direct source too slow (%d ms of %d ms frame) - "
                   "falling back to the slot path\n", ms, frame_ms);
            craw_crx_note_result(-100, ms, 0, 0, 0, 0, 0, 0);
        }
    }
    else
    {
        crx_direct_slow_hits = 0;
    }
}

#define CRX_AL64(x) (((uint32_t)(x) + 63u) & ~63u)

/* Zero padding after a CRXV part of `size` bytes, up to the next 64-byte
 * boundary. FIO_WriteFile flushes the cache for a cacheable source. */
static int crx_write_pad(FILE *f, uint32_t size)
{
    static const uint8_t zero[64];
    uint32_t pad = CRX_AL64(size) - size;
    if (!pad) return 1;
    return (uint32_t)FIO_WriteFile(f, zero, pad) == pad;
}

static REQUIRES(RawRecTask)
int crx_write_vidf(FILE *f, void *ptr, int dram_ch, int card_index)
{
    struct craw_crx_frame fr;
    uint8_t crxv[CRAW_CRX_HDR_SIZE];
    uint8_t hdrbuf[VIDF_HDR_SIZE];   /* struct + frameSpace padding, like every other VIDF */
    mlv_vidf_hdr_t vh;
    uint64_t src;
    uint32_t total;
    uint32_t crx_handle = 0;      /* released only after the payload is written */
    int i;

    if (crx_direct_src && !crx_direct_fallback && crx_direct_available())
    {
        /* Canon's RAW LV frame. RAW_LV_IMGC_STATE +0x88 ALREADY holds a complete
         * 64-bit IBus address - it is what Canon feeds to EDMAC ch 8 via
         * set_address64(8, *(u64 *)(state + 0x88)) [0xe0845824], and the card log
         * showed it as 0x00000002_10700000, i.e. DRAM Ch2.
         *
         * Do NOT OR a "channel" into the high word here. The old code read
         * 0x16078 + 0xa0 and used its low nibble; that offset is not part of this
         * struct at all (consts.h: the region/DRAM-channel byte lives at
         * RAW_LV_EDMAC_CHANNEL_ADDR 0xD2430200 + 0xa0), so it returned stack/heap
         * garbage - on the card it read 8 and rewrote the valid channel 2 into a
         * channel 8 that does not exist on DIGIC X. An encoder DMA to a
         * non-existent channel is exactly how this path froze the camera. */
        src = craw_crx_take_src_or_live(crx_direct_src_addr());
        if (++crx_direct_logged == 1 || (crx_direct_logged % 300) == 0)
        {
            printf("C-RAW direct src=0x%08X%08X frame=%d\n",
                   (unsigned)(src >> 32), (unsigned)(uint32_t)src, crx_direct_logged);
        }
    }
    else
    {
        src = dram_ch ? (((uint64_t)dram_ch << 32) | (uint32_t)ptr)
                      : (uint64_t)(uint32_t)(uintptr_t)ptr;
        src += VIDF_HDR_SIZE;
        if (!dram_ch && !crx_warned_cpu_src)
        {
            /* Without an IBus/DRAM3 slot the source is a plain CPU address.
             * Canon's encoder reads IBus space, so this clip is expected to
             * produce garbage - say so once instead of silently. */
            crx_warned_cpu_src = 1;
            printf("C-RAW: WARNING slot is not IBus memory (dram_ch=0) - "
                   "encoder source 0x%08X may be unreadable\n", (unsigned)(uint32_t)src);
        }
    }

    /* Canon's encoder is shared: if Canon starts recording (or is recording)
     * while our clip runs, encoding now would collide on the same manager/ring.
     * Abort the clip cleanly; frames already written remain valid. */
    if (RECORDING_H264)
    {
        printf("C-RAW: aborted - Canon is recording (RECORDING_H264)\n");
        NotifyBox(6000, "C-RAW: Canon started recording - clip aborted");
        return 0;
    }

    /* 1000 ms, not the probe's 8 s: the writer task is blocked while waiting, and
     * a stalled encode must fail the clip quickly instead of freezing recording. */
    {
        int t0 = get_ms_clock();
        /* The FIRST encode of a clip pays the encoder bring-up cost (algsmgr
         * task start, buffer allocation) on top of the encode itself, so the
         * 1000 ms writer budget is too short there - on the card the first two
         * frames both timed out at exactly 1000/999 ms (rc=-3, CRAW_TEST.LOG).
         * Give frame 0 a generous budget and keep the clip from freezing for
         * long: 5 s once, then 1 s per frame. */
        int crx_timeout = (crx_frames_encoded == 0) ? 5000 : 1000;
        int erc = craw_crx_encode(src, &fr, crx_timeout, &crx_handle);
        int dt  = get_ms_clock() - t0;

        if (erc != 0)
        {
            craw_crx_note_result(erc, dt, 0, 0, 0, 0, 0, 0);
            if (erc == -6)
            {
                /* Canon re-initialised the shared encoder during our clip (a
                 * movie or a still is being encoded). Stop the clip instead of
                 * writing bitstream that belongs to Canon's frame. */
                printf("C-RAW: aborted - Canon took the encoder back "
                       "(movie/still encoding during the clip)\n");
                NotifyBox(6000, "C-RAW: Canon used the encoder - clip aborted");
                goto write_fail;
            }
            printf("C-RAW: encode failed rc=%d after %d ms\n", erc, dt);
            /* Flush now: if this failure is the first symptom of an encoder
             * hang, the clip will die before stop() and we would lose the log. */
            craw_crx_log_flush("ML/LOGS/CRAW_TEST.LOG");
            if (craw_crx_hard_error())
            {
                /* The encoder stopped answering. Retrying is pointless and the
                 * hardware already froze once doing that, so end the clip. */
                printf("C-RAW: encoder stopped answering - clip aborted\n");
                NotifyBox(5000, "C-RAW: encoder khong tra loi - da dung clip");
                goto write_fail;
            }
            return 0;
        }

        crx_frames_encoded++;
        crx_note_encode_time(dt);
        craw_crx_note_addrs(fr.hdr_raw, fr.hdr_fio,
                            fr.n > 0 ? fr.chunk_raw[0] : 0,
                            fr.n > 0 ? fr.chunk_hi[0] : 0,
                            fr.n > 0 ? fr.chunk_fio[0] : 0,
                            fr.n > 0 ? fr.chunk_size[0] : 0);
        {
            uint32_t tot = CRAW_CRX_HDR_SIZE + fr.hs;
            int k;
            for (k = 0; k < fr.n; k++) tot += fr.chunk_size[k];
            craw_crx_note_result(0, dt, fr.hs, fr.n,
                                 fr.chunk_size[0],
                                 fr.n > 1 ? fr.chunk_size[1] : 0,
                                 fr.n > 2 ? fr.chunk_size[2] : 0,
                                 tot);
        }
    }

    craw_crx_pack_header(&fr, crxv);

    vh = vidf_hdr;
    mlv_set_type((mlv_hdr_t *)&vh, "VIDF");
    /* CRXV layout read by crx2mlv.py (the only decoder, EOS R port): the CMP1
     * main header and every entry are each padded to 64 bytes in the file
     * (`e = q + 192 + AL(hs)`, `e += AL(s)`). Writing them back-to-back made
     * every entry after a non-64 header (R8: hs = 52) decode from the wrong
     * offset. blockSize counts the padding. */
    total = VIDF_HDR_SIZE + CRAW_CRX_HDR_SIZE + CRX_AL64(fr.hs);
    for (i = 0; i < fr.n; i++) total += CRX_AL64(fr.chunk_size[i]);
    vh.blockSize = total;
    vh.frameSpace = VIDF_HDR_SIZE - sizeof(mlv_vidf_hdr_t);

    /* The header AREA is VIDF_HDR_SIZE (64) while the struct is only 32 bytes,
     * with frameSpace telling readers the rest is padding. Writing &vh directly
     * would read 32 bytes past the struct (stack garbage into the file), so the
     * struct goes into a zeroed VIDF_HDR_SIZE buffer first. */
    memset(hdrbuf, 0, sizeof(hdrbuf));
    memcpy(hdrbuf, &vh, sizeof(vh));

    /* The encoder buffers must stay valid until the last IBus write is done, so
     * the handle is released only after the payload (review finding B1).
     * Stage markers (see craw_crx.h) locate a hang in this write sequence; the
     * breadcrumb is only written on frame 0. */
    craw_crx_set_stage(30);          /* before writing VIDF header */
    if ((uint32_t)FIO_WriteFile(f, hdrbuf, VIDF_HDR_SIZE) != (uint32_t)VIDF_HDR_SIZE) goto write_fail;
    craw_crx_set_stage(31);          /* before CRXV header write */
    if ((uint32_t)FIO_WriteFile(f, crxv, CRAW_CRX_HDR_SIZE) != (uint32_t)CRAW_CRX_HDR_SIZE) goto write_fail;
    craw_crx_set_stage(32);          /* before header IBus write */
    craw_crx_breadcrumb("before-hdr-ibus");
    if ((uint32_t)FIO_WriteFileIBus(f, fr.hdr_fio, fr.hs) != fr.hs) goto write_fail;
    if (!crx_write_pad(f, fr.hs)) goto write_fail;
    craw_crx_set_stage(33);          /* header IBus write returned */
    for (i = 0; i < fr.n; i++)
    {
        craw_crx_set_stage_arg(i);
        craw_crx_set_stage(34);      /* before chunk i IBus write */
        if (i == 0) craw_crx_breadcrumb("before-chunk0-ibus");
        if ((uint32_t)FIO_WriteFileIBus(f, fr.chunk_fio[i], fr.chunk_size[i]) != fr.chunk_size[i])
            goto write_fail;
        if (!crx_write_pad(f, fr.chunk_size[i])) goto write_fail;
    }
    craw_crx_set_stage(35);          /* after all chunks */
    craw_crx_set_stage(36);          /* before craw_crx_release */
    craw_crx_release(crx_handle);
    craw_crx_set_stage(37);          /* after release (frame complete) */
    craw_crx_breadcrumb("frame-complete");

    written_total[card_index] += total;
    written_chunk[card_index] += total;
    chunk_frame_count[card_index] += 1;
    dbg_frames_written++;
    return (int)total;

write_fail:
    craw_crx_release(crx_handle);
    return 0;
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
            FIO_CloseFile(g);
            FIO_RemoveFile(chunk_filename[card_index]);
            mlv_chunk--;
            return 0;
        }
    }
    
    /* C-RAW: every VIDF is a variable-size CRXV, so it has its own write path and
     * its own byte accounting. Meta blocks (num_frames == 0) are written as-is.
     * This MUST stay after the 4 GB rotation above, otherwise a long CRX clip
     * would run past the FAT32 limit. group_size (the uncompressed size) is used
     * as a conservative bound for the rotation test. */
    if (OUTPUT_CRX)
    {
        if (num_frames > 0)
        {
            if (!crx_write_vidf(f, ptr, dram_ch, card_index))
                return 0;
        }
        else if (write_buffer(f, ptr, dram_ch, group_size) != group_size)
        {
            return 0;
        }
        return 1;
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
            if (OUTPUT_CRX) craw_crx_reset_src();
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
            FIO_CloseFile(g);
            FIO_RemoveFile(chunk_filename[card_index]);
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

        /* C-RAW: bring Canon's encoder stage up for the lifetime of this clip.
         * This saves/clears the "encoder id 0 initialised" flag so Canon
         * re-initialises the encoder from our descriptor; craw_crx_stop() hands
         * it back. Failure is non-fatal: the writer will report encode errors.
         * The frame we encode is exactly the frame that would otherwise be
         * written raw (res_x x res_y at container BPP), with its own line size. */
        if (video_mode_fps > 30)
        {
            /* Raw/CRX recording on this port requires <=30p: at 50p Canon's
             * image schedule asserts as soon as the raw path is live
             * (CRASH01.LOG, SensorDriverState.c:2841 ImgSche, row 6). */
            DBG_REASON("refused: video_mode_fps > 30");
            NotifyBox(5000, "RAW: 50p/60p chua ho tro\nDoi sang 24/25/30p");
            printf("C-RAW: refused, video_mode_fps=%d (>30)\n", video_mode_fps);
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
        if (OUTPUT_CRX && use_h264_proxy())
        {
            /* Canon's movie encoder and the CRX stage share the same algsmgr
             * manager: starting H.264 would re-initialise the encoder under us
             * and free the buffers. Refuse instead of corrupting both. */
            DBG_REASON("refused: C-RAW with H.264 proxy");
            NotifyBox(5000, "C-RAW: turn OFF movie proxy/H.264\n(C-RAW needs the encoder to itself)");
            goto cleanup;
        }
        if (OUTPUT_CRX)
        {
            int crx_rc;
            /* Tested-geometry guard: these are the only combinations this port has actually
             * recorded and decoded on the body. Anything else is refused before the encoder
             * is touched, instead of writing a clip that turns out to be garbage.
             *   C-RAW : up to 2064x1160 source (1920x1080 container proven, 149 frames clean)
             *   RAW   : up to 1920x540   (uncompressed 12/14-bit is bandwidth bound) */
            if (raw_tested_only)
            {
                int tested_ok = OUTPUT_CRX ? (res_x <= 2064 && res_y <= 1160)
                                           : (res_x <= 1920 && res_y <= 540);
                if (!tested_ok)
                {
                    DBG_REASON("geometry outside the tested set (raw.tested_only=1)");
                    printf("RAW: refused %dx%d - tested max is %s; "
                           "set raw.tested_only=0 to override\n",
                           res_x, res_y, OUTPUT_CRX ? "2064x1160" : "1920x540");
                    NotifyBox(6000, "RAW: %dx%d chua test\n%s tested: %s\n"
                                    "(raw.tested_only=0 de bo qua)",
                             res_x, res_y, OUTPUT_CRX ? "C-RAW" : "RAW",
                             OUTPUT_CRX ? "<=2064x1160" : "<=1920x540");
                    goto cleanup;
                }
            }
            crx_direct_fallback = 0;
            crx_direct_slow_hits = 0;
            crx_direct_logged = 0;
            crx_warned_cpu_src = 0;
            crx_frames_encoded = 0;
            craw_crx_clear_hard_error();
            if (RECORDING_H264)
            {
                NotifyBox(5000, "C-RAW: stop Canon recording first");
                goto cleanup;
            }
            /* desc[8] is a line length in PIXELS for the encoder's own DMA. The
             * direct source is Canon's RAW LV surface, which is WIDER than our
             * container (known R8 tap geometry: 2064 px, pitch 3612 = 2064*14/8).
             * Encoding a 1920-wide crop of it with our own 3360-byte line would
             * make the encoder read the wrong rows, so pass the surface pitch and
             * keep the container at res_x/res_y. Canon does exactly this for a
             * cropped C-RAW still ("line = full MEM1 width, addr at crop's first
             * pixel", EOS R crx_rec_start). */
            /* Read the surface geometry once: it is a live register written by
             * Canon every frame, so three separate reads could disagree. Refuse
             * BEFORE taking the encoder when the direct source has no geometry. */
            int crx_src_w = crx_direct_src ? crx_surface_width() : 0;
            if (crx_direct_src && crx_src_w <= 0)
            {
                DBG_REASON("refused: direct source but surface width is 0");
                NotifyBox(6000, "C-RAW: Canon RAW tap not ready\nclip refused");
                goto cleanup;
            }
            /* One line length for everything: start(), the console line and
             * CRAW_TEST. The old code passed the surface pitch to start() but
             * logged res_x*BPP/8, so the log disagreed with the descriptor that
             * was actually sent (3360 vs 3612). */
            /* The experimental format encodes a real 12-bit tap, so the descriptor must
             * declare 12 as the SOURCE depth; every other CRX format keeps the proven
             * 14-bit source. Kept outside the block so every log/note uses the same value
             * (the first version printed 14 everywhere and CRAW_TEST.LOG recorded
             * bpp=14 desc5=12 - review e2). */
            int crx_src_bpp_now = (output_format == OUTPUT_12BIT_CRX_EXP) ? 12 : 14;
            int crx_src_line  = ((crx_src_w > 0 ? crx_src_w : res_x) * BPP) / 8;
            {
                int crx_enc_want = crx_enc_bpp_cfg ? crx_enc_bpp_cfg : CRX_ENC_BPP;
                crx_enc_bpp_used = 14;  /* 0 = menu */
                if (crx_enc_want != 14 && crx_enc_want != 12 && crx_enc_want != 10)
                    crx_enc_want = 14;
                if (output_format == OUTPUT_12BIT_CRX_EXP)
                {
                    /* A 12-bit stream can only use the plain lossless profile: the C-RAW
                     * profile asserts unless bpp == 14 (0xE088F5A2). Refuse knobs that
                     * would take it elsewhere instead of writing garbage. */
                    if (crx_desc_type != 0 || crx_desc_word8 != 0)
                    {
                        DBG_REASON("CRX 12-bit: needs desc_type=0 and desc_word8=0");
                        NotifyBox(6000, "CRX 12-bit: set craw.desc_type=0\nand craw.desc_word8=0");
                        goto cleanup;
                    }
                }
                printf("C-RAW depth: source %d-bit, encoder asked for %d-bit "
                       "(craw.enc_bpp=%d, menu says %d)\n",
                       crx_src_bpp_now, crx_enc_want, crx_enc_bpp_cfg, CRX_ENC_BPP);
                crx_enc_bpp_used = crx_enc_want;
                /* real crop of this readout (raw_capture_info binning/skipping), so the C-RAW
                 * source addresses the first image pixel instead of the OB strip */
                craw_crx_set_crop(skip_x, skip_y);
                crx_rc = craw_crx_start(res_x, res_y, crx_src_bpp_now,
                                        crx_src_line, crx_enc_want);
                printf("C-RAW: desc[0x14]=%d (source depth), line %d B, container %dx%d\n",
                       crx_src_bpp_now, crx_src_line, res_x, res_y);
            }
            crx_clip_active = 1;
            printf("C-RAW source: %s width=%d line=%d bytes (container %dx%d, "
                   "enc %d-bit)\n",
                   crx_direct_src ? "Canon tap" : "DRAM3 slot",
                   crx_src_w > 0 ? crx_src_w : res_x, crx_src_line, res_x, res_y,
                   crx_enc_bpp_used);
            printf("C-RAW geometry: %dx%d line=%d bpp=%d enc=%d-bit fps=%d.%03d "
                   "direct=%d surface=%d\n",
                   res_x, res_y, crx_src_line, crx_src_bpp_now, crx_enc_bpp_used,
                   fps_get_current_x1000() / 1000, fps_get_current_x1000() % 1000,
                   crx_direct_src, crx_surface_width());
            {
                /* Report what the encoder will be pointed at, so the log answers
                 * "slot or Canon surface?" without a second run. The 64-bit IBus
                 * address comes from +0x88 (complete, channel included). */
                uint64_t s = crx_direct_src ? crx_direct_src_addr() : 0;
                craw_crx_note_clip(res_x, res_y, crx_src_line, crx_src_bpp_now,
                                   crx_enc_bpp_used,
                                   fps_get_current_x1000(), crx_direct_src,
                                   (uint32_t)s, (uint32_t)(s >> 32),
                                   crx_direct_src ? (uint32_t)(s >> 32) : 0u);
            }
            /* B3 mitigation: a pitch mismatch means the encoder would read the
             * wrong rows. The slot path uses res_x as the row length, so if
             * Canon is writing a different width this clip is guaranteed bad. */
            if (crx_src_w > 0 && crx_src_w != res_x)
            {
                printf("C-RAW: WARNING surface width %d != container %d - "
                       "encoder uses the surface pitch, frame is a %d-wide crop\n",
                       crx_src_w, res_x, res_x);
            }
            /* Surface geometry the direct source reads (RAW_LV_IMGC_STATE +0x58
             * width, +0x88 u64 IBus address) plus the EDMAC region byte at
             * 0xD24302A0. Written to the card before the first encode so a later
             * hang still shows it. */
            if (crx_direct_src)
                craw_crx_dump_mgr("clip-start", NULL, 0);
            printf("C-RAW start: rc=%d (%dx%d line %d, enc %d-bit)\n",
                   crx_rc, res_x, res_y, crx_src_line, CRX_ENC_BPP);
            if (crx_rc != 0)
            {
                /* craw_crx_start() failed (-1 geometry, -2 no algsmgr, -3 init
                 * flag not 0/1, -4 semaphore, -5 descriptor type unsupported):
                 * every encode would return -1, so do not create an MLV full of
                 * nothing. cleanup still flushes CRAW_TEST.LOG (crx_clip_active). */
                DBG_REASON("refused: C-RAW encoder start failed");
                NotifyBox(6000, "C-RAW: encoder not available (%d)\nclip refused, see console", crx_rc);
                goto cleanup;
            }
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
        if (OUTPUT_CRX)
        {
            /* The 12-bit experiment is only meaningful if the EDMAC pack unit really
             * switched: pack control 0x11 = 12-bit (0x21 = 14-bit) and the stride must
             * be width*12/8. If Canon kept 14-bit the descriptor and the data disagree,
             * so stop before writing a single frame (it would be silently garbled). */
            uint32_t hw_pack = raw_lv_hw_pack_ctrl();
            uint32_t hw_xb   = raw_lv_hw_stride() & 0x3FFFE;
            /* raw_lv_request_bpp() always programs xb from the TAP width, not from our
             * container width, so the comparison has to use the tap width too - the first
             * version used res_x and refused every crop (review B1). */
            int      tap_w   = crx_surface_width();
            uint32_t want_xb = (tap_w > 0) ? (uint32_t)((tap_w * BPP) / 8) : 0u;
            printf("C-RAW exp depth check: req %d-bit, pack=0x%02X, xb=%d (want %d, tap %d)\n",
                   BPP, (unsigned)hw_pack, (int)hw_xb, (int)want_xb, tap_w);
            if (tap_w <= 0)
            {
                DBG_REASON("12-bit CRX: no raw tap geometry");
                NotifyBox(6000, "CRX 12-bit: no RAW tap geometry");
                give_semaphore(settings_sem);
                goto cleanup;
            }
            if (output_format == OUTPUT_12BIT_CRX_EXP &&
                (hw_pack != 0x11u || hw_xb != want_xb))
            {
                DBG_REASON("12-bit CRX: hardware refused the 12-bit tap");
                NotifyBox(6000, "CRX 12-bit: sensor tap not 12-bit\nclip refused");
                give_semaphore(settings_sem);
                goto cleanup;
            }
        }
        give_semaphore(settings_sem);

        /* create output file */
        /* Repair the PREVIOUS clip's trailing partial VIDF here: this point is a user action
         * long after Canon's boot/sensor-init window, whereas running the same FIO from the
         * first shoot task hit an INT-10h crash right after boot (CRASH80..82). */
        mlv_tail_repair();
        raw_movie_filename = get_next_raw_movie_file_name();
        if (raw_movie_filename)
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
        written_total[card_index] = written_chunk[card_index] = write_mlv_chunk_headers(f, mlv_chunk, card_index);
        if (!written_chunk[card_index])
        {
            DBG_REASON("write_mlv_chunk_headers wrote 0 bytes");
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
                if (OUTPUT_CRX) craw_crx_reset_src();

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
        int meta_slots = 0;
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
            if (!slots[slot_index].is_meta)
            {
                ASSERT(slot_read32(slot_index, offsetof(mlv_vidf_hdr_t, blockSize)) == (uint32_t) slots[slot_index].size);
                ASSERT(slot_read32(slot_index, offsetof(mlv_vidf_hdr_t, frameNumber)) == (uint32_t) slots[slot_index].frame_number - 1);
                
                if (OUTPUT_COMPRESSION)
                {
                    ASSERT(slots[slot_index].size < max_frame_size);
                }
            }
            else
            {
                /* count the number of slots being non-VIDF */
                meta_slots++;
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
        /* C-RAW: each frame becomes a variable-size CRXV, so it must be written
         * on its own - never as part of a contiguous group. */
        if (OUTPUT_CRX && num_frames > 1) num_frames = 1;
        
        int free_slots = count_free_slots();
        
        /* if we are about to overflow, save a smaller number of frames, so they can be freed quicker */
        if (measured_write_speeds[card_index])
        {
            /* measured_write_speed unit: 0.01 MB/s */
            /* FPS unit: 0.001 Hz */
            /* overflow time unit: 0.1 seconds */
            int overflow_time = free_slots * 1000 * 10 / fps;
            /* better underestimate write speed a little */
            int avg_frame_size = group_size / num_frames;
            int frame_limit = overflow_time * 1024 / 10
                              * (measured_write_speeds[card_index] * 85 / 1000) * 1024
                              / avg_frame_size / 10;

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

        void* ptr = slots[first_slot].ptr;

        /* mark these frames as "writing" */
        /* also recompute group_size, as the group might be smaller than initially selected */
        group_size = 0;
    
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
        }

        int t0 = get_ms_clock();
        if (!last_write_timestamp) last_write_timestamp = t0;
        idle_time[card_index] += t0 - last_write_timestamp;

        /* save a group of frames and measure execution time */
        if (!write_frames(&f, ptr, slots[first_slot].dram_ch, group_size, num_frames - meta_slots, card_index))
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
                    if (!card_spanning)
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
            else
            {
                slots[slot_index].is_meta = 0;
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

abort_and_check_early_stop:

            if (!RECORDING_H264 && card_index == 0)
            {
                /* faster writing speed that way */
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

    /* make sure the user doesn't rush to turn off the camera or something */
    gui_uilock(UILOCK_EVERYTHING);
    
    /* done, this will stop the vsync CBR and the copying task */
    raw_recording_state = RAW_FINISHING;
    mlv_rec_call_cbr(MLV_REC_EVENT_STOPPING, NULL);

    /* wait until the other tasks calm down */
    wait_lv_frames(2);

    /* signal end of recording to the compression task */
    msg_queue_post(compress_mq, INT_MIN);

    set_recording_custom(CUSTOM_RECORDING_NOT_RECORDING);

    if (!RECORDING_H264 && card_index == 0)
    {
        /* faster writing speed that way */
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
            /* when this block will get written, call the CBR */
            mlv_rec_call_cbr(MLV_REC_EVENT_BLOCK, block);
            
            /* use the write func to write the block */
            write_frames(&f, block, 0, block->blockSize, 0, card_index);
            
            /* free the block */
            free(block);
        }
    }

    if (card_index == 0)
    {
        /* write remaining frames */
        /* H.264: we will be recording black frames during this time,
         * so there shouldn't be any starving issues - at least in theory */
        for (; writing_queue_head != writing_queue_tail; INC_MOD(writing_queue_head, COUNT(writing_queue)))
        {
            bmp_printf( FONT_MED, 30, 110, 
                "Flushing buffers... %d frames left  ", MOD(writing_queue_tail - writing_queue_head, COUNT(writing_queue))
            );

            int slot_index = writing_queue[writing_queue_head];
            if (slot_index < 0)
                continue;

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
                    && !card_spanning)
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

            if (indicator_display == INDICATOR_RAW_BUFFER) show_buffer_status();
            if (!write_frames(&f, slots[slot_index].ptr, slots[slot_index].dram_ch, slots[slot_index].size,
                              slots[slot_index].is_meta ? 0 : 1, card_index))
            {
                DBG_REASON(OUTPUT_CRX ? "write_frames failed (C-RAW encode/write error - NOT necessarily card full)"
                                      : "write_frames failed (card full / write error)");
                NotifyBox(5000, OUTPUT_CRX ? "C-RAW write/encode failed\nsee ML/LOGS/CRAW_TEST.LOG"
                                           : ((card_index == 0) ? "Card Full" : "SD Card Full"));
                beep();
                break;
            }
            free_slot(slot_index);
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
    if (f)
        finish_chunk(f, card_index);
    if (!written_total[card_index]
        && raw_movie_filename != NULL)
    {
        FIO_RemoveFile(raw_movie_filename);
        raw_movie_filename[0] = '\0';
    }

    if (card_index == 0) // avoid cleaning up twice on dual slot cams
    {
        /* post-mortem, written only now that REC has stopped */
        {
            char pm[420];
            int n = snprintf(pm, sizeof(pm),
                "RAWREC: reason=%s | fmt=%d fps=%d lv=%d vsync_calls=%d queued=%d "
                "written_frames=%d bytes=%d skipped=%d buffer_full=%d slots=%d/%d "
                "state=%d res=%dx%d dram3=%d req_bpp=%d hw_pack=0x%02X hw_xb=%d "
                "raw_pitch=%d\n",
                dbg_reason_txt, (int)output_format, (int)video_mode_fps, (int)lv,
                (int)dbg_vsync_calls, (int)dbg_frames_queued,
                (int)dbg_frames_written, (int)(written_total[0] >> 10), (int)skipped_frames,
                (int)buffer_full, (int)valid_slot_count, (int)total_slot_count,
                (int)raw_recording_state, (int)res_x, (int)res_y, dram3_mem ? 1 : 0,
                (int)BPP, (unsigned)raw_lv_hw_pack_ctrl(),
                (int)(raw_lv_hw_stride() & 0x3FFFE), (int)raw_info.pitch);
            if (n > (int)sizeof(pm) - 1) n = (int)sizeof(pm) - 1;   /* snprintf may truncate */
            FILE *lf = FIO_CreateFile("ML/LOGS/RAWREC.LOG");
            if (lf) { FIO_WriteFile(lf, pm, n); FIO_CloseFile(lf); }
            if (dbg_frames_written == 0)
                NotifyBox(8000, "RAW: 0 frames saved\n%s", dbg_reason_txt);
        }
        if (OUTPUT_CRX && crx_clip_active)
        {
            craw_crx_stop();                          /* hand the encoder back to Canon */
            craw_crx_log_flush("ML/LOGS/CRAW_TEST.LOG");   /* data for the hardware experiment */
        }
        crx_clip_active = 0;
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
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Only used with uncompressed output.");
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
        /* Tested aspects only: 16:9, 5:3, 3:2, 4:3, 1.2:1 (indices 10..14). */
        .max = 14,
        .update = aspect_ratio_update,
        .choices = aspect_ratio_choices,
    },
    {
        .name       = "Data format",
        .priv       = &output_format,
        .max        = 8,
        .update     = output_format_update,
        .choices    = CHOICES(
                        "14-bit",
                        "12-bit",
                        "10-bit",
                        "14-bit lossless",
                        "12-bit lossless",
                        "11...8-bit lossless",
                        "C-RAW (14-bit)",
                        "C-RAW (14-bit) B",
                        "CRX 12-bit (exp)",
                      ),
        .help       = "Choose the output format (bit depth, compression) for the raw stream:",
        .help2      = "14-bit: native uncompressed format used in Canon firmware.\n"
                      "12-bit: uncompressed, 2 LSB trimmed (nearly lossless on current sensor).\n"
                      "10-bit: uncompressed, 4 LSB trimmed (small loss of detail in shadows).\n"
                      "14-bit compressed with Canon's Lossless JPEG. Recommended ISO < 100.\n"
                      "Signal divided by 4 before compression. Recommended ISO 100-1600.\n"
                      "Signal divided by 8/16/32/64 before compression, depending on ISO.\n"
                      "C-RAW / CRX: Canon's own lossless CR3 encoder (experimental, DIGIC X only).\n"
                      "Writes a CRXV record per frame; needs ML/LOGS test on hardware.\n"
                      "10/12 CRX = requested profile only; encoder gets a 14-bit source.\n"
    },
    MENU_EOL,
};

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

static struct menu_entry raw_craw_menu[] =
{
    { .name = "Direct source", .priv = &crx_direct_src, .min = 0, .max = 1, .help = "C-RAW: encode straight from Canon's LiveView raw frame (craw.direct).", .help2 = "OFF = encode from the mlv_lite DRAM3 slot (known-good path)." },
    { .name = "Encoder depth", .priv = &crx_enc_bpp_cfg, .min = 0, .max = 16, .help = "C-RAW encoder output bits (craw.enc_bpp). 0 = follow Data format.", .help2 = "14 is the only depth proven on hardware so far." },
    { .name = "Descriptors", .priv = &crx_ndesc, .min = 1, .max = 3, .help = "C-RAW descriptor entries handed to StartEncode (craw.ndesc).", .help2 = "Canon sends 1 or 2. Diagnostic knob." },
    { .name = "Release wait", .priv = &crx_release_ms, .min = 0, .max = 5000, .help = "ms to wait for the encoder free callback (craw.release_ms). 0 = 100 ms.", .help2 = "Raise if free timeouts appear; lower to keep frames fast." },
    MENU_EOL,
};

static struct menu_entry raw_debug_menu[] =
{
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
        .help = "Record RAW video (MLV format, no sound, basic metadata).",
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
        .name = "C-RAW",
        .select = menu_open_submenu,
        .submenu_width = 710,
        .depends_on = DEP_LIVEVIEW | DEP_MOVIE_MODE,
        .help = "Canon CRX encoder knobs (craw.* config keys).",
        .children = raw_craw_menu,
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
        .help2  = "R8 has one card slot: sound comes from the H.264 file, not the MLV.\n"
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

    int prefer_framing_preview = 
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

    raw_set_preview_rect(skip_x, skip_y, res_x, res_y, 1);
    raw_force_aspect_ratio(0, 0);

    /* when recording, preview both full-size buffers,
     * to make sure it's not recording every other frame */
    static int fi = 0; fi = !fi;
    raw_preview_fast_ex(
        RAW_IS_RECORDING ? fullsize_buffers[fi] : (void*)-1,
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
    if (version != 5)
    { // so far, only Digic 5 has working lossless compression, hide on other cams
        if (version >= 10)
        {
            /* DIGIC X (R8 and friends): C-RAW (CRX, choices 6/7) IS a feature of
             * this generation, and the old clamp to max=2 both hid exactly the
             * option this port adds and overwrote a configured
             * raw.output_format = 6 back to 0 on every module load. Keep all
             * choices reachable; the lossless JPEG modes 3..5 are refused in
             * output_format_update() because that code never ran on DIGIC X. */
            struct menu_entry *df = raw_menu_entry_by_priv(raw_format_menu, &output_format);
            if (df) df->max = 7;
            if (output_format >= OUTPUT_14BIT_LOSSLESS && output_format <= OUTPUT_AUTO_BIT_LOSSLESS)
                output_format = OUTPUT_14BIT_NATIVE;
        }
        else if ((raw_menu_entry_by_priv(raw_format_menu, &output_format) ? raw_menu_entry_by_priv(raw_format_menu, &output_format)->max : 0) > 2)
        {
            {
                struct menu_entry *df2 = raw_menu_entry_by_priv(raw_format_menu, &output_format);
                if (df2) df2->max = 2;  // hide lossless options (3, 4, 5)
            }
            output_format = 0; // plain 14-bit, no lossless support on D4, D678 (yet)
        }
    }

    menu_add("Movie", raw_video_menu, COUNT(raw_video_menu));

    /* hack: force proper alignment in menu */
    if (raw_format_menu[0].parent_menu) raw_format_menu[0].parent_menu->split_pos = 15;
    if (raw_recording_menu[0].parent_menu) raw_recording_menu[0].parent_menu->split_pos = 15;
    if (raw_memory_menu[0].parent_menu) raw_memory_menu[0].parent_menu->split_pos = 15;
    if (raw_craw_menu[0].parent_menu) raw_craw_menu[0].parent_menu->split_pos = 15;
    if (raw_debug_menu[0].parent_menu) raw_debug_menu[0].parent_menu->split_pos = 15;

    lvinfo_add_items(info_items, COUNT(info_items));

    return 0;
}

static unsigned int raw_rec_deinit()
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(raw_rec_init)
    MODULE_DEINIT(raw_rec_deinit)
MODULE_INFO_END()

/* Liveness watchdog for the C-RAW stage: while a CRX clip is open, record the
 * stage once a second so a hang shows whether the system kept running. */
static unsigned int crx_hb_cbr(unsigned int ctx)
{
    (void)ctx;
    craw_crx_heartbeat();
    return 0;
}

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, crx_hb_cbr, 0)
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
    MODULE_CONFIG(measured_write_speed)
    MODULE_CONFIG(pre_record)
    MODULE_CONFIG(rec_trigger)
    MODULE_CONFIG(card_spanning)
    MODULE_CONFIG(dolly_mode)
    MODULE_CONFIG(preview_mode)
    MODULE_CONFIG(crx_direct_src)
    MODULE_CONFIG(crx_desc_type)
    MODULE_CONFIG(crx_desc_word4)
    MODULE_CONFIG(crx_desc_word8)
    MODULE_CONFIG(crx_desc_word9)
    MODULE_CONFIG(crx_ndesc)
    MODULE_CONFIG(crx_enc_bpp_cfg)
    MODULE_CONFIG(crx_desc_w)
    MODULE_CONFIG(crx_desc_h)
    MODULE_CONFIG(crx_release_ms)
    MODULE_CONFIG(crx_free_wait)
    MODULE_CONFIG(use_srm_memory)
    MODULE_CONFIG(use_dram3_memory)
    MODULE_CONFIG(small_hacks)
    MODULE_CONFIG(warm_up)
    MODULE_CONFIG(sync_beep)
    MODULE_CONFIG(output_format)
    MODULE_CONFIG(standby_low_res)
    MODULE_CONFIG(h264_proxy_menu)
MODULE_CONFIGS_END()
