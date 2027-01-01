#ifndef MLV_R8_INTERNAL_H
#define MLV_R8_INTERNAL_H

#include <dryos.h>
#include <fio-ml.h>
#include <property.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <raw.h>
#include <lens.h>
#include <fps.h>
#include <shoot.h>
#include <timer.h>
#include <stdio.h>
#include <string.h>
#include "edmac.h"
#include "edmac-memcpy.h"
#include "craw_crx.h"
#include "movie_crm.h"
#include "f4k.h"
#include "crm_rec.h"
#include "r8_audio.h"
#include "r8_card.h"
#include "crx_size.h"
#include "core_lock.h"
#include "crx_status.h"
#include "crx_pace.h"
#include "../../r8_common/r8_mem.h"
#include "../../r8_common/r8_strbuf.h"
#include "../../r8_common/r8_fio.h"
#include "../../r8_common/r8_gyro_raw.h"
#include "../mlv_rec/mlv.h"
#include "../mlv_rec/mlv_rec_interface.h"

#define CARD_COUNT 2
#define MLV_MAX_SLOTS 2047
#define RAW_MOVIE_FILENAME_SIZE 100
#define VIDF_HDR_SIZE  64
#define MAX_WRITE_SIZE (0xFFFE * 512)
#define CRX_MIN_WRITE  (16 * 1024 * 1024)
#define CRX_MSG_FRAME  0x40000000  /* compress_task msg | full-size buffer idx */

#define OUTPUT_14BIT_NATIVE 0
#define OUTPUT_12BIT_UNCOMPRESSED 1
#define OUTPUT_10BIT_UNCOMPRESSED 2
#define OUTPUT_14BIT_LOSSLESS 3
#define OUTPUT_12BIT_LOSSLESS 4
#define OUTPUT_AUTO_BIT_LOSSLESS 5
#define OUTPUT_14BIT_CRX 6
#define OUTPUT_12BIT_CRX 7
#define OUTPUT_10BIT_CRX 8
#define OUTPUT_12BIT_CRM 9
#define OUTPUT_12BIT_MOVIE_CRM 10
#define OUTPUT_10BIT_CRM 11
#define OUTPUT_COMPRESSION (output_format > 2 && output_format < 6)
#define OUTPUT_CRX         (output_format >= 6)
#define OUTPUT_CRM         (output_format >= OUTPUT_12BIT_CRM)
#define OUTPUT_MOVIE_CRM   (output_format == OUTPUT_12BIT_MOVIE_CRM)
#define OUTPUT_VARSIZE     (output_format > 2)
#define BPP                bpp_container[output_format]

#ifndef RAW_IDLE
#define RAW_IDLE          0
#define RAW_PREPARING     1
#define RAW_RECORDING     2
#define RAW_FINISHING     3
#define RAW_PRE_RECORDING 4
#endif

#define RAW_IS_IDLE      (raw_recording_state == RAW_IDLE)
#define RAW_IS_PREPARING (raw_recording_state == RAW_PREPARING)
#define RAW_IS_RECORDING (raw_recording_state == RAW_RECORDING || raw_recording_state == RAW_PRE_RECORDING)
#define RAW_IS_FINISHING (raw_recording_state == RAW_FINISHING)

#define DBG_REASON(t) do { if (!dbg_reason_set) { dbg_reason_set = 1; dbg_reason_txt = (t); } } while (0)

struct frame_slot
{
    void* ptr;
    int dram_ch;
    int size;
    int unused;             /* free bytes after this slot that no other slot could take */
    int payload_size;
    int frame_number;
    int crm_number;         /* place in the .CRM file, from 0: also counts periods without a frame */
    int is_meta;
    enum {
        SLOT_FREE,
        SLOT_RESERVED,
        SLOT_CAPTURING,
        SLOT_LOCKED,
        SLOT_FULL,
        SLOT_WRITING
    } status;
};

struct mlv_r8_crx_stat
{
    int frames;
    int bad;
    int too_big;
    int late;
    int slow;               /* periods without a frame, see crx_pace.h */
    int copy_us_max;
    uint32_t copy_us_sum;
    int total_ms_max;
    int64_t size_sum;
    int copy_failed[2];
    int copy_recovered;
    int unverified;
    int bad_frame;
    const char * bad_reason;
};

/* Shared mlv_lite.c state */
extern int crx_supported, audio_supported, card_spanning, crx_size_index;
extern int output_format, crm_bitrate_idx, crm_quality, mlv_audio, pre_record, rec_trigger, crx_status_lcd;
extern const int bpp_container[], crm_bitrates[];
extern int res_x, res_y, max_res_x, max_res_y;
extern volatile int raw_recording_state;
extern void * fullsize_buffers[5];
extern void * raw_hfr_ring[4];
extern void * raw_hfr_ch2[2];      /* frame buffers on DRAM Ch2 */
extern int raw_hfr_placed;
extern int crx_needs_fifth_buffer();
extern void * full_4k_buffer[F4K_MAX_BUFFERS];
extern int full_4k_buffers, full_4k_largest;
extern volatile struct frame_slot slots[MLV_MAX_SLOTS];
extern int total_slot_count, valid_slot_count;
extern volatile int slot_crx_bytes[MLV_MAX_SLOTS];
extern void * crm_mem;
extern void * spare_mem;
extern int spare_mem_size;
extern volatile int crm_clip;
extern volatile int buffer_full;
extern volatile uint32_t edmac_active;
extern int frame_count;
extern struct msg_queue * compress_mq;
extern struct semaphore * settings_sem;
extern char *raw_movie_filename;
extern char chunk_filename[CARD_COUNT][FIO_MAX_PATH_LENGTH];
extern int chunk_frame_count[CARD_COUNT];
extern int chunk_audio_count;
extern int writing_queue[MLV_MAX_SLOTS + 1];
extern int writing_queue_head, writing_queue_tail;
extern int writing_time[CARD_COUNT];
extern int64_t written_chunk[CARD_COUNT];
extern int64_t written_total[CARD_COUNT];
extern uint64_t mlv_start_timestamp;
extern mlv_expo_hdr_t expo_hdr;
extern mlv_lens_hdr_t lens_hdr;
extern mlv_wavi_hdr_t wavi_hdr;
extern mlv_file_hdr_t file_hdr[CARD_COUNT];
extern int audio_active, audio_clip;
extern volatile uint64_t audio_first_vidf;
extern volatile int dbg_frames_written, dbg_reason_set;
extern const char * volatile dbg_reason_txt;
extern volatile int crx_stuck, crx_no_frames;
extern int crx_size_fits, full_4k;
extern int measured_compression_ratio, frame_size_uncompressed;
extern float squeeze_factor;
extern volatile int crx_sync_on;
extern const char * crx_sync_why;
extern int f4k_on;

static inline uint64_t slot_ibus(int i, int offset)
{
    return ((uint64_t)slots[i].dram_ch << 32) + (uint32_t)slots[i].ptr + offset;
}

extern WEAK_FUNC(ret_0) uint32_t exmem_dram3_read32(uint64_t ibus);
extern WEAK_FUNC(ret_0) void exmem_dram3_write32(uint64_t ibus, uint32_t value);
extern WEAK_FUNC(ret_0) uint64_t exmem_cpu_to_ibus(const void *cpu);
extern WEAK_FUNC(ret_0) int edmac_copy_rectangle_ibus(uint64_t dst, uint64_t src,
                                                      int src_width, int src_x, int src_y,
                                                      int dst_width, int dst_x, int dst_y,
                                                      int w, int h);
extern WEAK_FUNC(ret_0) const char * edmac_memcpy_dx_error(void);
extern WEAK_FUNC(ret_0) int FIO_WriteFileIBus(FILE *stream, uint64_t ibus, size_t count);

/* Shared mlv_lite.c helpers */
uint32_t slot_read32(int i, int offset);
void slot_write32(int i, int offset, uint32_t value);
int count_free_slots(void);
int crop_x(void);
int crop_y(void);
int use_h264_proxy(void);
int write_buffer(FILE *f, void *ptr, int dram_ch, int size, int is_video);
int write_frames(FILE **pf, void *ptr, int dram_ch, int size, int num_frames, int card_index);
void drop_clip_file(FILE *f, const char *filename);
FILE * create_clip_file(const char * filename);
FILE * reopen_clip_for_header(FILE * f, const char * filename);
int clip_file_is_sc(void);
char *get_next_raw_movie_file_name(void);
void init_mlv_chunk_headers(struct raw_info *raw_info);
void process_frame(int next_fullsize_buffer_pos);
void shrink_slot(int slot_index, int new_frame_size);
int32_t mlv_rec_get_free_slot(void);
void mlv_rec_release_slot(int32_t slot, uint32_t write);
void frame_fake_edmac_check(int slot_index);
void f4k_frame_ready(int buffer);

/* mlv_r8_repair.c */
void mlv_r8_tail_repair(void);

/* mlv_r8_crx.c */
extern struct mlv_r8_crx_stat crx_stat;
extern struct crx_status crx_status;
extern struct write_log write_log;
int write_log_minutes_text(char * buf, int size);
extern volatile int crx_done;
void crx_step(int step);
extern struct core_lock slots_lock, crx_sync_lock;
void rec_step(int step);
int crx_compress_frame(int slot_index, uint64_t src, int timeout_ms);
void crx_source_release(int i);
void crx_frame_done_cbr(void * arg);
void crx_sync_stop(void);
void crx_sync_process(int fullsize_index);
void crx_start_task(void * unused);
extern int crx_direct_on;
void crx_sync_check(void);
void crx_process_slot(int slot_index, int fullsize_index);
void r8_keep_awake(int on);
void r8_pause_overlays(int on);
void crx_status_task(void * unused);
int crx_refuse(const char * reason);
int crx_clip_start(void);
void crx_clip_stop(void);

/* mlv_r8_crm.c */
extern volatile uint32_t canon_wb_mode, canon_wb_kelvin;
struct crm_wb crm_live_wb(void);
const char * crm_clip_init(void);
void crm_close_file(FILE **pf);
int crm_next_file(FILE **pf);
int64_t crm_write(FILE **pf, void *ptr, int dram_ch, int size, int is_sound);
int write_slots(FILE **pf, int first, int end, int group_size, int num_frames, int card_index);
int write_log_text(char * buf, int size);
void log_append(const char * path, const char * text, int len);
const char * clip_name(void);
void clip_log_write(const char * text, int len);
const char * audio_refused(void);
void audio_start(void);
int crm_audio_write(FILE **pf, int *more, int which);
int audio_write(FILE **pf, int *more, int end);
void audio_finish(FILE **pf);

/* mlv_r8_gyro.c */
void gyro_clip_start(void);
void gyro_clip_finish(void);

/* from the ogate module, if loaded */
extern WEAK_FUNC(ret_0) int ogate_is_active(void);

#endif
