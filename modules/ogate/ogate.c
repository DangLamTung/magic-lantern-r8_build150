/* Open Gate core: state, RAM log, PROP_HANDLER, CBRs, init/deinit, MODULE_*. */
#include "ogate_internal.h"

CONFIG_INT("ogate.aspect", og_aspect, 7);
CONFIG_INT("ogate.lvfull", og_lvfull, 1);
CONFIG_INT("ogate.hivshd_byp", og_hivshd_byp, 0);
CONFIG_INT("ogate.shd_off", og_shd_off, 0);
CONFIG_INT("ogate.hfr60_t2", og_hfr60_t2, 0);
CONFIG_INT("ogate.hfr60_t6", og_hfr60_t6, 0);
CONFIG_INT("ogate.shd_h", og_shd_h, 4020);
CONFIG_INT("ogate.lvl", og_lvl, 0);
CONFIG_INT("ogate.slot_mode", og_slot_mode, 1);
CONFIG_INT("ogate.orca_disp", og_orca_disp, 0);
CONFIG_INT("ogate.dmlog", og_dmlog, 0);
CONFIG_INT("ogate.livelog", og_livelog, 0);



CONFIG_INT("ogate.value", og_value, 5440);
/* 3840 wide at the sensor's native 3:2 => 2560 tall. 2736 was an earlier
 * experiment value; 2560 is the actual open gate target (matches R6's
 * 3840x2560). */
CONFIG_INT("ogate.th", og_th, 2560);
/* Which 3840x2160 record to rewrite: -1 = all seven (the original shotgun, kept
 * as default), or a single index 7..13. Each record carries a different video
 * code (97/96/95/94/193/93/316), so one run per record isolates which code the
 * current 4K mode really uses - without touching the other six. */
CONFIG_INT("ogate.rec", og_rec, -1);
/* 0 = keep the scaler input window stock (3375 rows, full-frame stretch).
 * 1 = widen it to 4000 rows (only useful once the sensor reads 4000 rows). */
CONFIG_INT("ogate.inh", og_inh, 0);
/* Video Aspect Ratio preset for 3840-wide movie recording:
 *   0 = 3:2 Open Gate (3840x2560)
 *   1 = 1.90:1 DCI (3840x2024)
 *   2 = 2.00:1 Univisium (3840x1920)
 *   3 = 2.39:1 CinemaScope (3840x1608)
 *   4 = 2.70:1 XPan Video (3840x1424) */
CONFIG_INT("ogate.video_ar", og_video_ar, 0);
CONFIG_INT("ogate.playback", og_playback, 1);
/* NOT a config: the patches only live in the remapped RAM page, so it is gone
 * after a reboot and must never be loaded as "already applied". */
int og_applied;

char ogate_msg[64] = "idle";

/* ceil(a/b) helper inside Prima::ShootVsizeSetting.c */
int ogate_ceil_div(int a, int b) {
  int (*fn)(int, int) = (int (*)(int, int))(0xE0C9BD7C | 1u);
  return fn(a, b);
}

void ogate_log(const char *s);

/* Keep every log block self-labelled, like ogprobe does: without this the log
 * cannot say which shooting mode a measurement belongs to. */
void ogate_mode_line(void) {
  char b[160];
  snprintf(b, sizeof(b),
           "mode: movie=%d shooting=%d video res=%d fps=%d crop=%d lv=%d\n",
           is_movie_mode() ? 1 : 0, shooting_mode, video_mode_resolution,
           video_mode_fps, video_mode_crop, lv_dispsize);
  ogate_log(b);
}

int ogate_vsize(int mode, int subarg) {
  int (*fn)(int, int) = (int (*)(int, int))(OG_LOOKUP | 1u);
  return fn(mode, subarg);
}

extern void dcache_clean(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);

void ogate_clean_ram_range(uint32_t addr, uint32_t size) {
  /* Uncached DRAM aliases (0x4xxxxxxx) bypass D-cache; clean cached RAM. */
  if ((addr & 0x40000000u) == 0 && size != 0u) {
    dcache_clean(addr, size);
    dcache_clean_multicore(addr, size);
  }
}

void ogate_clean_ram_u32(uint32_t addr) {
  ogate_clean_ram_range(addr, 4u);
}

/* Encode "movw Rd, #imm" -> little-endian u32. */
uint32_t ogate_encode_movw(uint32_t rd, uint32_t imm) {
  uint32_t imm4 = (imm >> 12) & 0xFu;
  uint32_t i = (imm >> 11) & 0x1u;
  uint32_t imm3 = (imm >> 8) & 0x7u;
  uint32_t imm8 = imm & 0xFFu;
  uint16_t hw1 = (uint16_t)(0xF240u | (i << 10) | imm4);
  uint16_t hw2 = (uint16_t)((imm3 << 12) | (rd << 8) | imm8);
  return ((uint32_t)hw2 << 16) | hw1;
}

#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_strbuf.h"

static char ogate_buf[16384];
static struct r8_strbuf ogate_sb = { ogate_buf, (int)sizeof(ogate_buf), 0, 0 };

static int og_log_rotated;
volatile int og_log_dirty;

void ogate_log_ram(const char *s) {
  if (!s) return;
  uint32_t fl = cli();
  r8_sb_append_str(&ogate_sb, s);
  og_log_dirty = 1;
  sei(fl);
}

void ogate_log_flush(int allow_rec) {
  FILE *f;
  (void)allow_rec;
  /* Never perform SD card FIO while recording. */
  if (!og_log_dirty || RECORDING || raw_video_is_on())
    return;
  if (!og_log_rotated) {
    uint32_t sz = 0;
    og_log_rotated = 1;
    if (FIO_GetFileSize("ML/LOGS/OGATE.LOG", &sz) == 0 && sz > 0) {
      FIO_RemoveFile("ML/LOGS/OGATE.PRV");
      FIO_RenameFile("ML/LOGS/OGATE.LOG", "ML/LOGS/OGATE.PRV");
    }
  }
  f = FIO_CreateFile("ML/LOGS/OGATE.LOG");
  if (!f)
    return;
  uint32_t fl = cli();
  int len = ogate_sb.len;
  og_log_dirty = 0;
  sei(fl);
  if (len > 0)
    FIO_WriteFile(f, ogate_buf, len);
  FIO_CloseFile(f);
}

void ogate_log(const char *s) {
  ogate_log_ram(s);
  if (!RECORDING && !raw_video_is_on())
    ogate_log_flush(0);
}

PROP_HANDLER(PROP_VIDEO_MODE) {
  if (len >= 12) {
    int crop = (int)buf[0];
    int res = (int)buf[1];
    int fps = ((int)buf[2] + 50) / 100;
    if (og_armed_valid &&
        (crop != 0 || res != 0 || fps > (og_allow_hfr ? 60 : 30)))
      og_mode_changed = 1;
  }
}

int og_auto_return_lv;
int og_safe_ticks;
static volatile int og_rec_log_pending;
static int og_was_rec;
static int og_rec_secs;
static int og_post_rec_dump;
static int og_post_rec_ticks;

/* Lifecycle/heap snapshot for the 4K50 Open Gate investigation (analysis/CLAUDE_PLAN_CVRAM.md
 * B-instr, fixed per analysis/CLAUDE_REREVIEW_CVRAM.md section 7). Read-only RAM reads; emitted
 * through ogate_log_ram so nothing touches the card while recording. Layout (ROM 0xE076EA72 TBB
 * + 0xE076EC22):
 *   ctx = *(u32*)0x15D64; refA = ctx+0x0C (Suite A), refB = ctx+0x18 (Suite B),
 *   sA = *(ctx+0x38) partition object of Suite A, sB = *(ctx+0x3C) partition object of Suite B,
 *   heap id -> struct at ctx + {5:0x13C, 11:0x154}, struct = {magic, used@+4, size@+8, base@+0x10},
 *   b5sz = ctx+0x74 (block 1 of sA = heap 5), b11sz = ctx+0xA4 (block 1 of sB = heap 11),
 *   partition entry idx: ptr +idx*24+8, base64 +idx*24+0x10 (what the heap really uses,
 *   getter 0xE01226D2), size +idx*24+0x18.
 * Dangling pointers: Free RecWork (0xE07715B6) frees ctx+0x150/0x154/0x158 but only clears
 * ctx+0x3C; the Suite A close (0xE07713BC) frees +0x138/+0x13C and only clears ctx+0x38. So a
 * heap is reported only while its suite pointer is non-zero (and, for heap 11, refB > 0);
 * otherwise "FREED". A magic mismatch on an open suite prints the values flagged "MAG?". */
volatile int og_rec_idx;   /* REC number since boot, bumped on the RECORDING rising edge */
volatile int og_rec_live;  /* og_rec_idx already counted for the current REC          */
char og_rs0_str[300];      /* HEAP RS0 line, survives a crash in every dump header     */
char og_rs0_hud[112];      /* short RS0 summary for the LCD HUD                         */
static unsigned int ogate_repatch_cbr(unsigned int ctx) {
  (void)ctx;

  ogate_playback_sync();

  /* ~4 s after boot: run the .RUN-file hooks that used to run in MODULE_INIT.
   */
  if (ogate_boot_hooks_pending && ++ogate_boot_hook_ticks >= 4) {
#ifdef OGATE_DIAG
    uint32_t fl = cli();
    int run_hooks = ogate_boot_hooks_pending;
    ogate_boot_hooks_pending = 0;
    sei(fl);
    if (run_hooks) ogate_run_boot_hooks();
#else
    ogate_boot_hooks_pending = 0;
#endif
  }
  ogate_afblack_sync();
  if (og_armed_valid && is_movie_mode() &&
      (video_mode_crop != 0 || video_mode_resolution != 0 ||
       video_mode_fps > (og_allow_hfr ? 60 : 30) ||
       ((og_applied_th > 2160 || og_raw_only) &&
        shooting_mode != SHOOTMODE_M && shooting_mode != SHOOTMODE_TV))) {
    og_mode_changed = 1;
  }
  /* The mode changed but LiveView kept running (Q menu): the patches stay until
   * LiveView stops, so a clip made now would mix both modes. */
  {
    static int told;
    if (!og_mode_changed)
      told = 0;
    else if (!told && !RECORDING && !ogate_safe_point()) {
      told = 1;
      ogate_log("mode changed in LiveView: waiting for a safe point\n");
      NotifyBox(6000, "OG: video mode changed\nPress Canon MENU once before REC");
    }
  }
  if (og_mode_changed && ogate_safe_point()) {
    char b[96];
    og_mode_changed = 0;
    og_armed_valid = 0;
    snprintf(b, sizeof(b),
             "auto-revert: mode changed (sm=%d res=%d fps=%d crop=%d)\n",
             shooting_mode, video_mode_resolution, video_mode_fps,
             video_mode_crop);
    ogate_log(b);
    ogate_revert_impl(0);
    NotifyBox(4000, "OG auto-reverted: mode changed");
    return 0;
  }
  if (og_apply_pending || og_defer_revert) {
    if (ogate_safe_point())
      og_safe_ticks++;
    else
      og_safe_ticks = 0;
  }
  if (og_apply_pending && og_safe_ticks >= 2) {
    int ret_lv = og_auto_return_lv;
    og_apply_pending = 0;
    og_auto_return_lv = 0;
    og_safe_ticks = 0;
    ogate_enable_all(0, 0);
    if (ret_lv) {
      msleep(400);
      fake_simple_button(OG_BGMT_MENU);
    }
    return 0;
  }
  if (og_sblob_pending && ogate_safe_point()) {
    ogate_sensor_blob_apply(0, 0);
    ogate_sensor_check();
  }
  if (og_slot_pending && ogate_safe_point()) {
    ogate_slot0_apply(0, 0);
    ogate_sensor_check();
  }
  if (og_defer_revert && og_safe_ticks >= 2) {
    int ret_lv = og_auto_return_lv;
    og_auto_return_lv = 0;
    og_safe_ticks = 0;
    ogate_run_deferred_revert();
    if (ret_lv) {
      msleep(400);
      fake_simple_button(OG_BGMT_MENU);
    }
    return 0;
  }
  if (og_mnav_applied && ogate_safe_point())
    ogate_mnav_recheck();
  /* Only run the diagnostic watchdog in OGATE_DIAG builds when Open Gate is actually active. */
#ifdef OGATE_DIAG
  if (is_movie_mode() && lv && (og_slot_applied || og_sblob_applied || og_encpool_applied))
    ogate_wd_ensure();
#endif
  ogate_rec_track();
  if (RECORDING) {
    if (!og_was_rec) {
      og_was_rec = 1;
      og_rec_secs = 0;
      og_post_rec_dump = 0;
      og_post_rec_ticks = 0;
      og_dm_arm_window = 0;   /* REC started: the normal stop path will dump */
      ogate_dm_rec_mark("start", 0);
      /* independent of any applied flag: a stock REC must log HEAP too (P1) */
      ogate_heap_snap("RS1");
    }
    og_rec_secs++;
    og_rec_log_pending = 0;
    if (og_rec_secs == 2)
      ogate_heap_snap("RS2");
    if (og_rec_secs <= 30)
      ogate_log_rec_tick(og_rec_secs);
  } else {
    if (og_was_rec) {
      char sb[96];
      og_was_rec = 0;
      snprintf(sb, sizeof(sb), "REC stop after %ds (fps=%d lv=%d)\n",
               og_rec_secs, (int)video_mode_fps, (int)lv);
      ogate_log_ram(sb);
      ogate_dm_rec_mark("stop", og_rec_secs);
      ogate_heap_snap("ST1");
      og_post_rec_dump = 1;
      og_post_rec_ticks = 0;
    }
    if (og_post_rec_dump) {
      /* ticks=1 is this same call (stop seen); ticks=4 is the 3rd tick after the stop:
       * take ST3 there, then flush OGATE.LOG and run the auto dump, so both ST lines are on
       * the card. */
      og_post_rec_ticks++;
      if (og_post_rec_ticks >= 2 && !RECORDING) {
        og_post_rec_dump = 0;
        og_post_rec_ticks = 0;
        ogate_heap_snap("ST3");
        ogate_log_flush(0);
        ogate_dm_auto_dump();
      }
    } else if (og_dm_arm_window > 0) {
      /* Freeze the ring (dmstop only, no SD I/O in LiveView) once the capture window
       * closes. The actual dumpf happens at a safe point - during movie LiveView the
       * body is tearing down/rebuilding the record path right then, which is the worst
       * moment to add a large synchronous card write. */
      og_dm_arm_window--;
      if (og_dm_arm_window == 0) {
        call("dmstop");
        og_dm_dump_pending = 1;
        ogate_log_ram("dmlog: diag capture frozen (dmstop), dump at next safe point\n");
        ogate_log_flush(0);
      }
    } else if (og_dm_dump_pending && ogate_safe_point()) {
      ogate_log_ram("dmlog: dumping frozen diagnostic ring at safe point\n");
      call("dmstop");
      call("dumpf");
      ogate_dm_config_classes(0);
      og_dm_dump_pending = 0;
      call("dmstart");
      ogate_log_flush(0);
    } else if (og_log_dirty && ogate_safe_point()) {
      ogate_log_flush(0);
    }
  }
  if (og_rec_log_pending && !RECORDING && !raw_video_is_on()) {
    og_rec_log_pending = 0;
    ogate_log_rec_tick(0);
  }
  if (!raw_video_is_on())
    ogate_live_repatch();
  return 0;
}

/* RAW keypress hook: re-apply the live RAM values on the REC press itself, so
 * the encoder cannot read a value Canon rebuilt a moment earlier. Always
 * returns 1 (pass) - this module must never swallow a button. */

static unsigned int ogate_keypress_cbr(unsigned int ctx) {
  struct event *ev = (struct event *)ctx;

  /* Second, safe trigger for the deferred .RUN hooks: the first user keypress
   * after boot happens long after Canon's sensor init window, and it is what
   * the QEMU harness delivers (CBR_SECONDS_CLOCK never ticks there, so the
   * ~4 s fallback alone makes the hooks untestable). */
  if (ogate_boot_hooks_pending) {
#ifdef OGATE_DIAG
    uint32_t fl = cli();
    int run_hooks = ogate_boot_hooks_pending;
    ogate_boot_hooks_pending = 0;
    sei(fl);
    if (run_hooks) ogate_run_boot_hooks();
#else
    ogate_boot_hooks_pending = 0;
#endif
  }

  if (ev && ev->param == OG_BGMT_REC && !raw_video_is_on()) {
    ogate_live_repatch();
    if (og_encpool_applied)
      og_rec_log_pending = 1;
    if (og_dm_recwatch && (int32_t)(og_dm_key_log_until - get_ms_clock()) > 0) {
      char kb[96];
      snprintf(kb, sizeof(kb), "key ev param=0x%X t=%d",
               ev ? (unsigned)ev->param : 0u, (int)get_ms_clock());
      ogate_log_ram(kb);
    }
    if (og_dm_recwatch && og_dm_press_ms == 0u) {
      og_dm_press_ms = get_ms_clock();
      DryosDebugMsg(0, 15, "[OGATE] REC key t=%dms fps=%d lv=%d slot=%d",
                    (int)og_dm_press_ms, (int)video_mode_fps, (int)lv,
                    og_slot_applied);
      ogate_log_ram("dmlog: REC key seen, capture window 1.2s\n");
    }
  }
  return 1;
}

/* Patch #11 (V3.6): the ORCA parameter builder of Prima::ImgDevOrcaParam.c.
 * Module string: "Prima::ImgDevOrcaParam.c" @0xE017DFD8 / @0xE017E99C.
 *
 *   e017e86c  push  {r4,lr}
 *   e017e870  str   r2,[r0,#0]        ; out[0]  = 1
 *   e017e880  mov.w r2, #4096         ; default width
 *   e017e884  ldrb.w r3,[r1,#44]      ; size index
 *   e017e888  mov.w r1, #2160         ; <<< default HEIGHT  (the 400 green
 * rows) e017e88c  cmp   r3, #8 e017e890  tbb   [pc, r3]          ; switch index
 * 0..7 e017e89c  str   r2,[r0,#4]        ; out[+4]  = width e017e89e  strd
 * r2,r1,[r0,#16]    ; out[+16] = width, out[+20] = HEIGHT e017e8a4  mov.w r1,
 * #2048 ; 0xE017E8AC mov.w r1,#1080   (FHD case) e017e8b4  mov.w r2, #3840 (UHD
 * case)
 *
 * 2160 cannot stay: measured on the R8 (MVI_7357/7358) the encoder already
 * writes 2560 rows but the develop only fills 2160 of them, so the bottom
 * 400 rows are uninitialised DDR. 2560 is not a Thumb modified immediate
 * (its two bits are 2 apart in a rotated 8-bit pattern) -> use movw. */

static unsigned int ogate_init(void) {
  ogate_menu_register();
  ogate_playback_sync();

  /* Run boot .RUN hooks ONLY in OGATE_DIAG builds, never in production init. */
#ifdef OGATE_DIAG
  if (lv && !RECORDING) {
    ogate_run_boot_hooks();
  } else {
    ogate_boot_hooks_pending = 1;
    ogate_boot_hook_ticks = 0;
  }
#endif
  return 0;
}

static unsigned int ogate_deinit(void) {
  if (og_wd_running) {
    int w;
    og_wd_stop = 1;
    for (w = 0; w < 40 && og_wd_running; w++)
      msleep(50);
  }
  /* Never yank 64 ROM/RAM patches out from under an active recording or
   * live Movie sensor stream on power-off (causes crash on shutdown;
   * power-off resets RAM/MMU). */
  if (RECORDING || (is_movie_mode() && lv))
    return 0;
  if (ogate_anything_applied() || og_live_armed || og_sblob_pending ||
      og_slot_pending || og_apply_pending || og_defer_revert) {
    ogate_revert_impl(1);
  }
  ogate_playback_remove();
  if (og_dev_copy) { free(og_dev_copy); og_dev_copy = NULL; }
  if (og_md_copy) { free(og_md_copy); og_md_copy = NULL; }
  if (og_devpath_copy) { free(og_devpath_copy); og_devpath_copy = NULL; }
  if (og_mvraw_copy) { free(og_mvraw_copy); og_mvraw_copy = NULL; }
  if (og_post_copy) { free(og_post_copy); og_post_copy = NULL; }
  if (og_crop_copy) { free(og_crop_copy); og_crop_copy = NULL; }
  if (og_sapio_copy) { free(og_sapio_copy); og_sapio_copy = NULL; }
  if (og_obi_copy) { free(og_obi_copy); og_obi_copy = NULL; }
  return 0;
}

MODULE_PROPHANDLERS_START()
MODULE_PROPHANDLER(PROP_VIDEO_MODE)
MODULE_PROPHANDLERS_END()

MODULE_CBRS_START()
MODULE_CBR(CBR_SECONDS_CLOCK, ogate_repatch_cbr, 0)
MODULE_CBR(CBR_KEYPRESS_RAW, ogate_keypress_cbr, 0)
MODULE_CBRS_END()

MODULE_INFO_START()
MODULE_INIT(ogate_init)
MODULE_DEINIT(ogate_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
MODULE_CONFIG(og_value)
MODULE_CONFIG(og_hivshd_byp)
MODULE_CONFIG(og_th)
MODULE_CONFIG(og_lvl)
MODULE_CONFIG(og_rec)
MODULE_CONFIG(og_inh)
MODULE_CONFIG(og_video_ar)
MODULE_CONFIG(og_playback)
MODULE_CONFIG(og_aspect)
MODULE_CONFIG(og_lvfull)
MODULE_CONFIG(og_slot_mode)
MODULE_CONFIG(og_shd_off)
MODULE_CONFIG(og_shd_h)
MODULE_CONFIG(og_hfr60_t2)
MODULE_CONFIG(og_hfr60_t6)
MODULE_CONFIG(og_orca_disp)
MODULE_CONFIG(og_dmlog)
MODULE_CONFIG(og_livelog)
MODULE_CONFIGS_END()
