#ifndef OGATE_INTERNAL_H
#define OGATE_INTERNAL_H

#include <config.h>
#include <dryos.h>
#include <fio-ml.h>
#include <menu.h>
#include <bmp.h>
#include <module.h>
#include <patch.h>
#include <property.h>
#include <propvalues.h>
#include <stdio.h>
#include <string.h>
#include "ogate_tables.h"

extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern uint32_t mmu_patch_max_irqoff_us;
extern void dcache_clean(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);

static inline uint32_t ogate_rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }

/* Shared state across ogate compilation units */
extern int og_ae_applied;
extern int og_ae_np;
extern uint32_t og_ae_paddrs[14];
extern int og_allow_hfr;
extern int og_applied;
extern int og_applied_layout;
extern int og_applied_th;
extern volatile int og_apply_pending;
extern int og_armed_valid;
extern int og_aspect;
extern int og_auto_return_lv;
extern int og_canvas_applied;
extern int og_canvas_np;
extern uint32_t og_canvas_paddrs[3];
extern uint8_t * og_crop_copy;
extern int og_cshd_applied;
extern int og_cshd_np;
extern uint32_t og_cshd_paddrs[2];
extern int og_cshd_skipped;
extern int og_dafcap_np;
extern uint32_t og_dafcap_paddrs[2];
extern int og_dafmode_np;
extern uint32_t og_dafmode_paddrs[1];
extern volatile int og_defer_revert;
extern uint8_t * og_dev_copy;
extern int og_devpath_applied;
extern uint8_t * og_devpath_copy;
extern int og_dm_arm_window;
extern int og_dm_armed;
extern int og_dm_dump_pending;
extern uint32_t og_dm_key_log_until;
extern uint32_t og_dm_press_ms;
extern int og_dm_recwatch;
extern int og_dmlog;
extern int og_enccls_applied;
extern int og_enclevel_np;
extern uint32_t og_enclevel_paddrs[OG_ENC_N];
extern uint32_t og_enclive_addr[16];
extern int og_enclive_applied;
extern int og_enclive_n;
extern uint32_t og_enclive_old[16];
extern uint32_t og_enclive_new[16];
extern int og_encpool_applied;
extern int og_encpool_np;
extern uint32_t og_encpool_paddrs[24];
extern int og_encsz_applied;
extern int og_force_sblob;
extern int og_hfr60_t2;
extern int og_hfr60_t6;
/* og_hfr_10bit: 0 = off, 1 = m7[0x00] ring cut to 2, OG_HFR10_3BUF = Canon's 3 kept */
#define OG_HFR10_3BUF 2
extern int og_hfr_10bit;
extern int og_hfr_flag_applied;
extern int og_raw_only;
extern int og_hivshd_byp;
extern int og_hivtbl_applied;
extern int og_hivtbl_np;
extern uint32_t og_hivtbl_paddrs[4];
extern int og_imgh_applied;
extern int og_inh;
extern uint32_t og_live_addr[8];
extern uint32_t og_live_new[8];
extern int og_live_applied;
extern int og_live_armed;
extern int og_live_n;
extern uint32_t og_live_old[8];
extern int og_livelog;
extern volatile int og_log_dirty;
extern int og_lvfull;
extern int og_lvl;
extern int og_lvl_applied;
extern uint8_t * og_md_copy;
extern int og_mnav_applied;
extern uint8_t og_mnav_kind[10];
extern uint32_t og_mnav_obj;
extern volatile int og_mode_changed;
extern int og_mvraw_applied;
extern uint8_t * og_mvraw_copy;
extern int og_obi_applied;
extern uint8_t * og_obi_copy;
extern int og_orca_disp;
extern int og_orcactrl_applied;
extern int og_orcadisp_applied;
extern int og_orcap_applied;
extern int og_pbidx_applied;
extern int og_pbmem_applied;
extern int og_playback;
extern uint8_t * og_post_copy;
extern const uint32_t og_post_slots[OG_POST_SLOTS_N];
extern const uint32_t og_post_stock[OG_POST_SLOTS_N];
extern int og_postdev_applied;
extern const struct og_digic_cell og_r8_digic_cells[7];
extern int og_rec;
extern volatile int og_rec_idx;
extern volatile int og_rec_live;
extern char og_rs0_hud[112];
extern char og_rs0_str[300];
extern int og_safe_ticks;
extern int og_sapall_applied;
extern int og_sapall_np;
extern uint32_t og_sapall_paddrs[26];
extern int og_sapio_applied;
extern uint8_t * og_sapio_copy;
extern int og_sblob_applied;
extern volatile int og_sblob_pending;
extern int og_scaler_applied;
extern int og_scaler_inh_patched;
extern int og_senwin_applied;
extern int og_shd_h;
extern int og_shd_off;
extern int og_shditg_applied;
extern int og_shditg_skipped;
extern int og_slot_applied;
extern int og_slot_mode;
extern int og_slot_np;
extern uint32_t og_slot_paddrs[2];
extern volatile int og_slot_pending;
extern int og_tbl_applied;
extern int og_tbl_np;
extern uint32_t og_tbl_paddrs[OG_TBL_COUNT];
extern int og_th;
extern int og_timing_applied;
extern int og_timing_np;
extern uint32_t og_timing_paddrs[16];
extern int og_unpatch_failed;
extern int og_value;
extern int og_video_ar;
extern volatile int og_wd_running;
extern volatile int og_wd_stop;
extern int ogate_boot_hook_ticks;
extern int ogate_boot_hooks_pending;
extern char ogate_msg[64];

/* Shared functions across ogate compilation units */
#ifdef OGATE_DIAG
void ogate_apply(void *priv, int delta);
#endif
int ogate_apply_cells(const struct og_ae_cell *cells, int count,
                             const char *desc, uint32_t *out_addrs, int *out_n,
                             int *rc_res_out, int is_insn);
void ogate_arm_mode_snapshot(void);
void ogate_auto_cycle_lv(void);
void ogate_canvas_apply(void *priv, int delta);
int ogate_ceil_div(int a, int b);
void ogate_clean_ram_range(uint32_t addr, uint32_t size);
void ogate_clean_ram_u32(uint32_t addr);
void ogate_devpath_apply(void *priv, int delta);
void ogate_dm_arm(void);
#ifdef OGATE_DIAG
void ogate_dm_arm_next_rec(void *priv, int delta);
#endif
void ogate_dm_auto_dump(void);
void ogate_dm_config_classes(int diag);
void ogate_dm_dump_now(void *priv, int delta);
void ogate_dm_rec_mark(const char *tag, int sec);
void ogate_enable_abort(const char *step);
void ogate_enable_all(void *priv, int delta);
void ogate_enclevel_apply(void *priv, int delta);
uint32_t ogate_encode_movw(uint32_t rd, uint32_t imm);
void ogate_encpool_apply(void *priv, int delta);
void ogate_encsize2_apply(void *priv, int delta);
void ogate_encsize_apply(void *priv, int delta);
void ogate_encsize_live_apply(void *priv, int delta);
uint32_t ogate_gcd(uint32_t a, uint32_t b);
void ogate_heap_snap(const char *tag);
void ogate_heap_snap_menu(void *priv, int delta);
void ogate_hfrflag_apply(void *priv, int delta);
void ogate_hivshd_bypass_revert(void);
#ifdef OGATE_DIAG
void ogate_hud_arm(void *priv, int delta);
#endif
void ogate_imgsize_apply(void *priv, int delta);
int ogate_layout_id(void);
void ogate_live_apply(void *priv, int delta);
void ogate_live_repatch(void);
void ogate_log(const char *s);
void ogate_log_flush(int allow_rec);
void ogate_log_ram(const char *s);
void ogate_log_rec_tick(int sec);
void ogate_lv_win_revert(void);
void ogate_mnav_recheck(void);
void ogate_mode_line(void);
void ogate_afblack_sync(void);
void ogate_orbit_ram_revert(void);
void ogate_orcactrl_apply(void *priv, int delta);
void ogate_orcaparam_apply(void *priv, int delta);
void ogate_postdev_apply(void *priv, int delta);
void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH);
int ogate_ram_ptr_ok(uint32_t v);
void ogate_rec_track(void);
int ogate_refuse_recording(const char *what);
int ogate_refuse_video_mode(const char *what, int allow_hfr);
#ifdef OGATE_DIAG
void ogate_report(void *priv, int delta);
#endif
void ogate_restore_blobs_ram(void);
int ogate_restore_ram_u32(uint32_t addr, uint32_t ours, uint32_t stock);
void ogate_revert(void *priv, int delta);
void ogate_revert_impl(int force_ram);
int ogate_anything_applied(void);
int ogate_is_active(void);
extern int og_next_th;
void ogate_apply_after_revert(int th, int hfr, int hfr10, int sblob, int raw_only);
void ogate_run_deferred_revert(void);
#ifdef OGATE_DIAG
void ogate_run_boot_hooks(void);

#endif
int ogate_safe_point(void);
/* from mlv_lite, if that module is loaded */
extern WEAK_FUNC(ret_0) int raw_video_is_on(void);
extern WEAK_FUNC(ret_0) int raw_f4k_unpatch(void);
void ogate_scaler_apply(void *priv, int delta);
void ogate_scaler_upgrade_inh(void);
void ogate_sensor_blob_apply(void *priv, int delta);
int ogate_sensor_check(void);
#ifdef OGATE_DIAG
void ogate_senwin_apply(void *priv, int delta);
#endif
void ogate_sizeindex_apply(void *priv, int delta);
void ogate_pbmem_apply(void);
void ogate_playback_sync(void);
void ogate_playback_remove(void);
void ogate_slot0_apply(void *priv, int delta);
void ogate_table_apply(void *priv, int delta);
#ifdef OGATE_DIAG
void ogate_table_report(void *priv, int delta);
#endif
void ogate_unpatch(uintptr_t addr);
void ogate_unpatch_addrs(const uint32_t *addrs, int n);
void ogate_verify(void *priv, int delta);
int ogate_vsize(int mode, int subarg);
int ogate_want_sblob(void);
void ogate_wd_ensure(void);

struct og_mnav_sub { const char *name; uint32_t ofs; };
extern const struct og_mnav_sub og_mnav_subs[10];
#ifdef OGATE_DIAG
MENU_UPDATE_FUNC(ogate_hud_upd);
#endif
void ogate_menu_register(void);
#endif
