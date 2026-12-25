#ifndef YH_INTERNAL_H
#define YH_INTERNAL_H

#include <module.h>
#include <dryos.h>
#include <bmp.h>
#include <menu.h>
#include <config.h>
#include <patch.h>
#include <propvalues.h>
#include <stdio.h>
#include <string.h>

#include "yh_uyvy.h"

extern int yh_kernel_uyvy_apply(uint8_t *base, int stride, int w, int h, const yh_look *lk,
                                uint8_t *scratch, uint32_t scratch_bytes, unsigned seed);
extern int yh_kernel_planar_apply(const yh_plane *p, const yh_look *lk, uint8_t *scratch,
                                  uint32_t scratch_bytes, unsigned seed);
extern int yh_kernel_selftest(uint8_t *frame, uint8_t *scratch, uint32_t scratch_sz);
extern void yh_kernel_uyvy_strip_apply_all(uint8_t *strip, int stride, int w, int sh,
                                           int y0, int total_h, const yh_look *lk,
                                           const uint8_t *tile, const int16_t wtab[256],
                                           uint8_t *glow, uint8_t *tmp, unsigned seed);
extern int yh_kernel_neon_probe(uint32_t *out);

extern int yh_neon_probe(uint32_t out[4]);
extern int yh_neon_ready(void);
extern void yh_neon_disable(void);
extern void yh_neon_grain_cell2(uint8_t *strip, int stride, int w, int sh, int y0,
                                const uint8_t *tile, int amp, unsigned seed);

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern uint32_t mmu_patch_max_irqoff_us;
extern void dcache_clean(uint32_t addr, uint32_t size);
extern void icache_invalidate(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);

#define YH_HOOK_ADDR         0xE017280Cu
#define YH_RESUME            (YH_HOOK_ADDR + 8u)
#define YH_TAG_SET           0xE0145F28u
#define YH_TEST_ADDR         0xE086A8D8u
#define YH_TEST_RESUME       (YH_TEST_ADDR + 8u)
#define YH_GL_WORDS          24
#define YH_GL_N              5
#define YH_CAP_MAX           6
#define YH_PARAM_WORDS       40
#define YH_PTR_MAX           14
#define YH_PTR_WORDS         8
#define YH_SELFTEST_FRAME_W  512
#define YH_SELFTEST_FRAME_H  256
#define YH_SELFTEST_BEFORE_SZ 8192u
#define YH_HAL_PROBE_AFTER   4

struct yh_global_desc { uint32_t addr; const char *name; };

struct yh_cap {
    uint32_t seq;
    uint32_t path_id;
    uint32_t param;
    uint32_t tag;
    uint32_t cpacr;
    uint32_t ms;
    uint32_t w[YH_PARAM_WORDS];
    uint32_t w_after[YH_PARAM_WORDS];
    uint32_t nptr;
    struct {
        uint16_t idx;
        uint32_t target;
        uint32_t mc, md, sp;
        uint32_t v[YH_PTR_WORDS];
        uint32_t stride;
        uint32_t pstride;
        uint32_t pic;
    } ptr[YH_PTR_MAX];
    uint32_t gl[YH_GL_N][YH_GL_WORDS];
    uint32_t p11_desc[4];
    struct { uint16_t word; uint32_t lo, hi, size; } ib[4];
    int nib;
};

typedef int (*yh_set_jpeg_fn)(uint32_t path_id, const uint32_t *param, const char *tag);

/* Shared configs (defined in yuvhook.c) */
extern int yh_autoarm, yh_selftest_boot, yh_neon_probe_on, yh_arm_lv, yh_apply_auto_on;
extern int yh_tp_on, yh_tp_addr, yh_strips_max, yh_win_on, yh_copy_m2m, yh_rdch, yh_wrch, yh_m2m_mode, yh_arm_test;
extern int yh_apply_on, yh_fmt, yh_yaddr, yh_ptr_ofs, yh_stride, yh_width, yh_height;
extern int yh_grain, yh_hal, yh_hal_radius, yh_bars_num, yh_bars_den;
extern int yh_budget_ms, yh_hal1pass, yh_neon_on;

/* Shared state (defined in yuvhook.c) */
extern const struct yh_global_desc yh_globals[YH_GL_N];
extern const uint8_t yh_orig[8];
extern uint32_t yh_tramp[4];
extern const uint8_t yh_test_orig[8];
extern uint32_t yh_ttramp[4];
extern uint32_t *yh_cur_tramp;
extern uint8_t *yh_st_frame, *yh_st_before;
extern uint32_t yh_st_nsample;
extern uint8_t yh_hook_mem[8];
extern struct function_hook_patch yh_fpatch;
extern struct patch yh_patch;
extern volatile int yh_armed, yh_paused;
extern volatile uint32_t yh_calls, yh_seen_pid, yh_seen_tag, yh_cpacr;
extern volatile int yh_selftest_rc;
extern uint8_t *yh_scratch, *yh_strip, *yh_strip_alloc;
extern uint8_t *yh_pending_scratch, *yh_pending_strip;
extern volatile int yh_movie_release_req;
extern volatile int yh_m2m_last_err;
extern uint32_t yh_scratch_sz, yh_strip_sz;
extern volatile uint32_t yh_last_ch3_lo, yh_last_ch3_ms;
extern volatile uint32_t yh_applied, yh_apply_ms, yh_ms_read, yh_ms_kernel, yh_ms_write;
extern volatile uint32_t yh_flushed_applied, yh_flushed_seen;
extern volatile uint32_t yh_win_desc, yh_win_base;
extern volatile int yh_busy;
extern int yh_tile_baked, yh_last_total_ms, yh_base_ms, yh_hal_extra_ms, yh_hal_skips_in_row;
extern volatile int yh_neon_use;
extern int yh_sleep_tick_ms;
extern uint32_t yh_sleeps, yh_sleep_ms, yh_hal_pass_ms, yh_hal_skipped, yh_budget_hits;
extern volatile int32_t yh_apply_rc;
extern volatile uint32_t yh_apply_addr, yh_apply_seen;
extern struct yh_cap yh_caps[YH_CAP_MAX];
extern volatile int yh_ncap;

/* yh_hooks.c */
uint32_t yh_rd32(uint32_t a);
uint32_t yh_cp15_cpacr(void);
int yh_is_ptr(uint32_t v);
void yh_dsb(void);
void yh_isb(void);
void yh_cache_clean(uint32_t addr, uint32_t size);
void yh_cache_invalidate_dma(uint32_t addr, uint32_t size);
void yh_cache_clean_invalidate(uint32_t addr, uint32_t size);
void yh_probe_candidate(struct yh_cap *c, uint16_t idx, uint32_t v);
void yh_capture(uint32_t path_id, const uint32_t *param, uint32_t tag);
int yh_try_apply(const uint32_t *param);
void yh_paint_test_pattern(void);
int yh_entry(uint32_t path_id, const uint32_t *param, const char *tag);
void yh_build_tramp(void);
int yh_tramp_ok(void);
void yh_build_test_tramp(void);
int yh_test_call(uint32_t path_id, uint32_t second, uint32_t third);
int yh_selftest(void);
void yh_testhook_build(void);
int yh_testhook_run(int *ret0, int *ret1, int *ret2, int *cap_ok);
MENU_SELECT_FUNC(yh_sel_testhook);
void yh_release_pending(void);
void yh_free_buffers(void);
unsigned int yh_seconds_cbr(unsigned int ctx);
unsigned int yh_shoot_cbr(unsigned int ctx);
int yh_arm(const char *why);
int yh_disarm(void);
uint32_t yh_ibus_cpu(uint32_t lo, uint32_t hi);
int yh_ibus_read(uint32_t lo, uint32_t hi, uint32_t *buf, int words);

/* yh_dump.c */
void yh_log_mem(const char *tag, int rc_res, int rc);
void yh_arm_log_reset(void);
void yh_arm_log_flush(void);
void yh_arm_log(const char *stage, int rc);
void yh_read_film_look(void);
const char *yh_tag_name(uint32_t t);
void yh_dump_capture(FILE *f);
MENU_SELECT_FUNC(yh_sel_probe_ibus);
void yh_auto_flush(void);

#endif
