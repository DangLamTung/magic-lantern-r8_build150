/* Open Gate sensor/pipeline patches: sblob, aegrid, canvas, postdev, encpool, timing, sap, mvraw, mnav, slot0. */
#include "ogate_internal.h"

static void ogate_ae_grid_apply(void *priv, int delta);
static void ogate_timing_apply(void *priv, int delta);
static void ogate_sap_all_apply(void *priv, int delta);
static void ogate_mvraw_apply(void *priv, int delta);
static void ogate_sapinout_apply(void *priv, int delta);
static void ogate_obinteg_apply(void *priv, int delta);
static void ogate_shditg_apply(void *priv, int delta);
static void ogate_cshd_apply(void *priv, int delta);
static void ogate_mnav_apply(void *priv, int delta);
static void ogate_sblob_rollback(int did_imgh, int did_ae, int did_timing,
                                 int did_sapall, int did_mvraw, int did_sapio,
                                 int did_obi, int did_shditg, int did_cshd);

void ogate_auto_cycle_lv(void) {
  extern void gui_stop_menu(void);
  og_safe_ticks = 0;
  gui_stop_menu();
  msleep(400);
  fake_simple_button(OG_BGMT_MENU);
}

/* Boot hooks are DEFERRED: a .RUN file on the card used to make this module
 * patch ROM and write ML/LOGS/OGATE.LOG from inside MODULE_INIT, i.e. while
 * Canon was still initialising the sensor - the INT-10h assert pattern
 * (Prima::SensorDriverState.c:2858, the crash lvlut hit the same way).
 * They now run ~4 s after boot from ogate_repatch_cbr. */
int ogate_boot_hooks_pending;
int ogate_boot_hook_ticks;

/* Open Gate is all or nothing: 2560-row output on stock encoder buffers, or
 * 4120-row RAW pipe settings on the stock 3496-row slot, must never be left
 * behind. Undo everything now, or at the next safe point if LiveView or REC
 * started meanwhile (ogate_repatch_cbr handles og_defer_revert). */
void ogate_enable_abort(const char *step) {
  char b[96];

  snprintf(b, sizeof(b), "enable-all: FAILED at %s - reverting all\n", step);
  ogate_log(b);
  og_live_armed = 0;
  if (!ogate_safe_point()) {
    og_defer_revert = 1;
    ogate_log("enable-all: revert deferred until safe point\n");
    NotifyBox(5000, "Open Gate failed: don't record, press MENU");
    return;
  }
  ogate_revert_impl(1);
  NotifyBox(5000, "Open Gate failed, reverted - see OGATE.LOG");
}

/* After a sensor step (slot 0 or sblob): 1 if it is applied or waits for a
 * safe point, otherwise the rest of Open Gate is undone. */
int ogate_sensor_check(void) {
  if (og_slot_applied || og_sblob_applied || og_slot_pending ||
      og_sblob_pending)
    return 1;
  ogate_enable_abort("sensor");
  return 0;
}

const struct og_digic_cell og_r8_digic_cells[7] = {
    {0x1CFCu, 0xD2412B04u, 0x0DA7182Fu, 0x1017182Fu}, /* Block B: HEAD win */
    {0x1D0Cu, 0xD2412B0Cu, 0x0DA7182Fu, 0x1017182Fu}, /* Block B: HEAD win */
    {0x1D14u, 0xD2412B10u, 0x0DA70000u, 0x10170000u}, /* Block B: HEAD height */
    {0x3EC4u, 0xD2413064u, 0x0000041Bu,
     0x000004B7u}, /* Block C: READOUT 1 (+156) */
    {0x3F5Cu, 0xD2412594u, 0x0DA7182Fu,
     0x1017182Fu}, /* Block C: DIGIC read win */
    {0x3F6Cu, 0xD24125A4u, 0x0DA7182Fu,
     0x1017182Fu}, /* Block C: DIGIC read win */
    {0x4B4Cu, 0xD2413064u, 0x0000041Bu,
     0x000004B7u}, /* Block D: READOUT 2 (+156) */
};

static const struct og_cmos_cell og_r8_cmos_cells[9] = {
    {0x4388u, 0x00181F00u, 0x00001F00u}, /* ModeInit +0x0a8 */
    {0x438Cu, 0x06813367u, 0x06800000u}, /* ModeInit +0x0ac */
    {0x4390u, 0x001B040Au,
     0x001B02CBu}, /* ModeInit +0x0b0 V_START (-319 rows) */
    {0x4394u, 0x069B0040u, 0x069D0020u}, /* ModeInit +0x0b4 */
    {OG_R8_CMOS_ROWS_OFF, OG_R8_CMOS_ROWS_OLD,
     OG_R8_CMOS_ROWS_NEW}, /* ModeInit +0x0d0 3496 -> 4120 */
    {0x43B8u, 0x34452223u,
     0x34453445u}, /* ModeInit +0x0d8 (matches slot0/slot3) */
    {0x43C4u, 0x07750145u,
     0x07710145u}, /* ModeInit +0x0e4 (matches slot0/slot3) */
    {0x43E0u, 0xF2582581u,
     0x02582580u}, /* ModeInit +0x100 (matches slot0/slot3) */
    {0x43E4u, 0x07E0000Fu,
     0x07E00000u}, /* ModeInit +0x104 (matches slot0/slot3) */
};

static uint32_t og_sblob_cmos;
static uint32_t og_sblob_digic;
static uint32_t og_sblob_digic_orig[7];
static uint32_t og_sblob_digic_new[7];

int ogate_ram_ptr_ok(uint32_t v) {
  uint32_t p = v & ~0x40000000u;
  return p >= 0x00010000u && p < 0x20000000u;
}

/* Safe point: never hot-patch while H.264 recording is active.
 * Outside REC, allow immediate 1-click apply/revert from the ML menu. */
int ogate_safe_point(void) {
  /* Never apply 62 ROM/RAM patches + SGI CPU1 stops while Movie LiveView is
   * actively streaming (starves Prima::SensorDriverState INT-10h, miss=52).
   * Safe in Photo mode, PLAY mode, or Canon MENU (lv==0). */
  return !RECORDING && !raw_video_is_on() && !(is_movie_mode() && lv);
}

/* Only while Canon still uses the tables we wrote to: after they moved, the
 * old memory may belong to something else. */
void ogate_restore_blobs_ram(void) {
  int i, n = 0;
  char b[64];
  if (og_sblob_digic &&
      og_sblob_digic == *(volatile uint32_t *)(uintptr_t)OG_R8_DIGIC_PTR) {
    for (i = 0; i < 7; i++)
      n += ogate_restore_ram_u32(og_sblob_digic + og_r8_digic_cells[i].off + 4u,
                                 og_sblob_digic_new[i], og_sblob_digic_orig[i]);
  }
  if (og_sblob_cmos &&
      og_sblob_cmos == *(volatile uint32_t *)(uintptr_t)OG_R8_CMOS_PTR) {
    for (i = 0; i < 9; i++)
      n += ogate_restore_ram_u32(og_sblob_cmos + og_r8_cmos_cells[i].off,
                                 og_r8_cmos_cells[i].val,
                                 og_r8_cmos_cells[i].stock);
  }
  snprintf(b, sizeof(b), "revert sblob: %d of 16 words were still ours\n", n);
  ogate_log(b);
}

/* Shared RAW-pipe prerequisite block (Direction A and legacy both use it).
 * These must be in place BEFORE the sensor readout widens: OutImageSize 4120,
 * AE 24x16 grid, SAP/HIVSHD, MvRawPro, SapInOut, ObInteg, MemoryNavigator m7,
 * and the 3:2 scaler upgrade.  with_timing adds the T0/T4 row-time bump that
 * only the legacy Slot #6 path needs (factory Slot #0 readout is 1030 HDs).
 */
static int ogate_rawpipe_apply(int with_timing) {
  int did_imgh = 0, did_ae = 0, did_timing = 0, did_sapall = 0;
  int did_mvraw = 0, did_sapio = 0, did_obi = 0;
  int did_shditg = 0, did_cshd = 0;

  if (!og_imgh_applied) {
    ogate_imgsize_apply(0, 0);
    if (!og_imgh_applied) {
      ogate_log("rawpipe: aborted - OutImageSize 4120 patch failed\n");
      NotifyBox(4000, "OG: OutImageSize failed");
      return 0;
    }
    did_imgh = 1;
  }
  if (!og_ae_applied) {
    ogate_ae_grid_apply(0, 0);
    if (!og_ae_applied) {
      ogate_log(
          "rawpipe: aborted - AE grid patch failed (preventing Err 70)\n");
      NotifyBox(4000, "OG: AE grid failed");
      goto fail_rollback;
    }
    did_ae = 1;
  }
  if (with_timing && !og_timing_applied) {
    ogate_timing_apply(0, 0);
    if (!og_timing_applied) {
      ogate_log("rawpipe: aborted - timing T0..T6 patch failed\n");
      NotifyBox(4000, "OG: timing failed");
      goto fail_rollback;
    }
    did_timing = 1;
  }
  if (!og_sapall_applied) {
    ogate_sap_all_apply(0, 0);
    if (!og_sapall_applied) {
      ogate_log("rawpipe: aborted - SAP/HIVSHD patch failed\n");
      NotifyBox(4000, "OG: SAP failed");
      goto fail_rollback;
    }
    did_sapall = 1;
  }
  if (!og_mvraw_applied) {
    ogate_mvraw_apply(0, 0);
    if (!og_mvraw_applied) {
      ogate_log("rawpipe: aborted - MvRawPro patch failed\n");
      NotifyBox(4000, "OG: MvRawPro failed");
      goto fail_rollback;
    }
    did_mvraw = 1;
  }
  if (!og_sapio_applied) {
    ogate_sapinout_apply(0, 0);
    if (!og_sapio_applied) {
      ogate_log("rawpipe: aborted - SapInOut patch failed\n");
      NotifyBox(4000, "OG: SapInOut failed");
      goto fail_rollback;
    }
    did_sapio = 1;
  }
  if (!og_obi_applied) {
    ogate_obinteg_apply(0, 0);
    if (!og_obi_applied) {
      ogate_log("rawpipe: aborted - ObInteg patch failed\n");
      NotifyBox(4000, "OG: ObInteg failed");
      goto fail_rollback;
    }
    did_obi = 1;
  }
  if (og_shd_off && !og_shditg_applied) {
    ogate_log("shditg: SKIPPED (ogate.shd_off=1)\n");
    og_shditg_skipped = 1;
  }
  if (!og_shditg_applied && !og_shditg_skipped) {
    ogate_shditg_apply(0, 0);
    if (!og_shditg_applied) {
      ogate_log("rawpipe: aborted - ShadingItg patch failed\n");
      NotifyBox(4000, "OG: ShadingItg failed");
      goto fail_rollback;
    }
    did_shditg = 1;
  }
  if (og_shd_off && !og_cshd_applied) {
    ogate_log("cshd: SKIPPED (ogate.shd_off=1)\n");
    og_cshd_skipped = 1;
  }
  if (!og_cshd_applied && !og_cshd_skipped) {
    ogate_cshd_apply(0, 0);
    if (!og_cshd_applied) {
      ogate_log("rawpipe: aborted - ColorCshd patch failed\n");
      NotifyBox(4000, "OG: ColorCshd failed");
      goto fail_rollback;
    }
    did_cshd = 1;
  }
  if (!og_mnav_applied)
    ogate_mnav_apply(0, 0);
  if (!og_mnav_applied)
    ogate_log("rawpipe: mnav m7 skipped\n");

  og_inh = 1;
  ogate_scaler_upgrade_inh();
  return 1;

fail_rollback:
  ogate_sblob_rollback(did_imgh, did_ae, did_timing, did_sapall, did_mvraw,
                       did_sapio, did_obi, did_shditg, did_cshd);
  return 0;
}

void ogate_sensor_blob_apply(void *priv, int delta) {
  char b[200];
  uint32_t cmos, dig;
  int i;

  (void)priv;
  (void)delta;
  if (og_sblob_applied) {
    NotifyBox(2500, "OG: sensor 3:2 blob already patched");
    return;
  }
  if (RECORDING) {
    og_sblob_pending = 0;
    ogate_log("sblob: refused while RECORDING\n");
    NotifyBox(3000, "OG: Stop recording first");
    return;
  }
  if (!ogate_safe_point()) {
    og_sblob_pending = 1;
    ogate_log("sblob: deferred until safe point (press MENU or Photo mode)\n");
    NotifyBox(4000, "OG: Press Canon MENU or Photo mode to apply Sensor 3:2");
    return;
  }
  og_sblob_pending = 0;
  ogate_mode_line();

  cmos = *(volatile uint32_t *)(uintptr_t)OG_R8_CMOS_PTR;
  dig = *(volatile uint32_t *)(uintptr_t)OG_R8_DIGIC_PTR;
  if (!ogate_ram_ptr_ok(cmos) || !ogate_ram_ptr_ok(dig)) {
    snprintf(b, sizeof(b), "sblob: bad ptrs cmos=0x%08X dig=0x%08X\n",
             (unsigned)cmos, (unsigned)dig);
    ogate_log(b);
    NotifyBox(3500, "OG sblob: bad ptrs");
    return;
  }

  /* Verify ALL 7 DIGIC cells + 9 CMOS cells match stock before writing
   * anything. */
  uint32_t dig_new[7];
  for (i = 0; i < 7; i++) {
    uint32_t r =
        *(volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[i].off);
    uint32_t v =
        *(volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[i].off + 4u);
    if (og_r8_digic_cells[i].reg == 0xD2413064u) {
      if (r != 0xD2413064u || (v != 0x0000041Bu && v != 0x0000048Du)) {
        snprintf(
            b, sizeof(b),
            "sblob: DIGIC[%d] mismatch @+0x%04X got reg=0x%08X val=0x%08X\n", i,
            (unsigned)og_r8_digic_cells[i].off, (unsigned)r, (unsigned)v);
        ogate_log(b);
        NotifyBox(3500, "OG sblob: DIGIC[%d] mismatch", i);
        return;
      }
      dig_new[i] = v + 0x9Cu; /* +156 quads: 0x041B -> 0x04B7 (row 6), 0x048D
                                 -> 0x0529 (row 13) */
    } else {
      if (r != og_r8_digic_cells[i].reg || v != og_r8_digic_cells[i].stock) {
        snprintf(
            b, sizeof(b),
            "sblob: DIGIC[%d] mismatch @+0x%04X got reg=0x%08X val=0x%08X\n", i,
            (unsigned)og_r8_digic_cells[i].off, (unsigned)r, (unsigned)v);
        ogate_log(b);
        NotifyBox(3500, "OG sblob: DIGIC[%d] mismatch", i);
        return;
      }
      dig_new[i] = og_r8_digic_cells[i].val;
    }
    og_sblob_digic_orig[i] = v;
  }
  for (i = 0; i < 9; i++) {
    uint32_t cv =
        *(volatile uint32_t *)(uintptr_t)(cmos + og_r8_cmos_cells[i].off);
    if (cv != og_r8_cmos_cells[i].stock) {
      snprintf(b, sizeof(b), "sblob: CMOS[%d] +0x%04X mismatch got 0x%08X\n", i,
               (unsigned)og_r8_cmos_cells[i].off, (unsigned)cv);
      ogate_log(b);
      NotifyBox(3500, "OG sblob: CMOS[%d] mismatch", i);
      return;
    }
  }

  if (!ogate_rawpipe_apply(1))
    return;

  for (i = 0; i < 7; i++) {
    uint32_t da = dig + og_r8_digic_cells[i].off + 4u;
    og_sblob_digic_new[i] = dig_new[i];
    *(volatile uint32_t *)(uintptr_t)da = dig_new[i];
    ogate_clean_ram_u32(da);
  }
  for (i = 0; i < 9; i++) {
    uint32_t ca = cmos + og_r8_cmos_cells[i].off;
    *(volatile uint32_t *)(uintptr_t)ca = og_r8_cmos_cells[i].val;
    ogate_clean_ram_u32(ca);
  }

  og_sblob_cmos = cmos;
  og_sblob_digic = dig;
  og_sblob_applied = 1;
  og_inh = 1;
  ogate_scaler_upgrade_inh();
  ogate_arm_mode_snapshot();
  snprintf(b, sizeof(b),
           "sblob apply OK: cmos=0x%08X dig=0x%08X (7 DIGIC [0x%03X] + 9 CMOS "
           "-> 4120, rawpipe ON)\n",
           (unsigned)cmos, (unsigned)dig, (unsigned)dig_new[3]);
  ogate_log(b);
  NotifyBox(4000, "OG Sensor 3:2 + RAW Pipe ON");
}

/* Patch #14 (V4.1, R6 og_ae_words 1:1 port — 7 ROM slots):
 * R8 16:9 4K AE 24x16 block grid & window @ 0xE13AB650..0xE13AB68C, matched to
 * Canon's own 3:2 4000-row entry immediately above it @ 0xE13AB610..0xE13AB64C:
 *   0xE13AB654: grid y     428  -> 108
 *   0xE13AB65C: grid H     3360 -> 4000
 *   0xE13AB670: block H1   210  -> 250
 *   0xE13AB674: block H2   210  -> 250
 *   0xE13AB678: block H3   210  -> 250
 *   0xE13AB684: win  y     420  -> 108
 *   0xE13AB68C: win  H     3376 -> 4000
 * On R6 (og_r6_190.h.txt:244-259), leaving the 16:9 AE window shorter than the
 * 3:2 sensor readout overflowed the HEAD buffer (BUF_A -> Err 70). */

int ogate_apply_cells(const struct og_ae_cell *cells, int count,
                             const char *desc, uint32_t *out_addrs, int *out_n,
                             int *rc_res_out, int is_insn) {
  int idx[24];
  struct patch p[24];
  uint8_t *bufs[24];
  int i, j, k, m, np = 0, nbuf = 0, err = 0, rc_res = 0;

  if (out_n)
    *out_n = 0;
  if (rc_res_out)
    *rc_res_out = 0;
  if (count <= 0 || count > 24)
    return -1;

  for (i = 0; i < count; i++)
    idx[i] = i;
  for (i = 0; i < count; i++)
    for (j = i + 1; j < count; j++)
      if (cells[idx[j]].addr < cells[idx[i]].addr) {
        int t = idx[i];
        idx[i] = idx[j];
        idx[j] = t;
      }

  memset(p, 0, sizeof(p));
  memset(bufs, 0, sizeof(bufs));
  for (i = 0; i < count && !err;) {
    uint32_t start = cells[idx[i]].addr;
    uint32_t end = start + 4u;
    uint32_t len;
    k = i + 1;
    while (k < count &&
           (cells[idx[k]].addr & 0xFFFF0000u) == (start & 0xFFFF0000u) &&
           cells[idx[k]].addr >= end &&
           (cells[idx[k]].addr - end) < OG_CELL_MERGE_GAP) {
      end = cells[idx[k]].addr + 4u;
      k++;
    }
    len = end - start;
    p[np].addr = (uint8_t *)(uintptr_t)start;
    p[np].size = len;
    p[np].is_instruction = (uint8_t)(is_insn ? 1 : 0);
    p[np].keep_rom_memtype = 1;
    p[np].description = desc;
    if (len == 4u) {
      uint32_t cur = *(volatile uint32_t *)(uintptr_t)start;
      if (cur != cells[idx[i]].stock) {
        err = E_PATCH_OLD_VALUE_MISMATCH;
        break;
      }
      p[np].old_value = cells[idx[i]].stock;
      p[np].new_value = cells[idx[i]].val;
    } else {
      uint8_t *buf = malloc(2u * len);
      uint8_t *oldb, *newb;
      if (!buf) {
        err = E_PATCH_CANNOT_MALLOC;
        break;
      }
      bufs[nbuf++] = buf;
      oldb = buf;
      newb = buf + len;
      memcpy(oldb, (const void *)(uintptr_t)start, len);
      memcpy(newb, (const void *)(uintptr_t)start, len);
      for (m = i; m < k; m++) {
        uint32_t off = cells[idx[m]].addr - start;
        uint32_t cur = 0;
        memcpy(&cur, oldb + off, 4u);
        if (cur != cells[idx[m]].stock) {
          err = E_PATCH_OLD_VALUE_MISMATCH;
          break;
        }
        memcpy(newb + off, &cells[idx[m]].val, 4u);
      }
      if (err)
        break;
      p[np].old_values = oldb;
      p[np].new_values = newb;
    }
    if (out_addrs)
      out_addrs[np] = start;
    np++;
    i = k;
  }

  if (!err) {
    rc_res = mmu_reserve_pages_for_patches(p, (unsigned)np);
    if (rc_res_out)
      *rc_res_out = rc_res;
    if (rc_res != 0)
      err = E_PATCH_UNKNOWN_ERROR;
    else
      err = apply_patches(p, (unsigned)np);
  }
  for (i = 0; i < nbuf; i++)
    free(bufs[i]);
  if (err == E_PATCH_OK && out_n)
    *out_n = np;
  return err;
}

void ogate_unpatch_addrs(const uint32_t *addrs, int n) {
  int i;
  for (i = n - 1; i >= 0; i--)
    ogate_unpatch((uintptr_t)addrs[i]);
}

static void ogate_apply_lit_patch(uint32_t lit_addr, uint32_t stock,
                                  uint32_t new_val, const char *desc,
                                  const char *tag, int *flag) {
  struct patch p[1];
  char b[180];
  int rc, rc_res;
  uint32_t cur = *(volatile uint32_t *)(uintptr_t)lit_addr;

  if (*flag)
    return;
  if (cur != stock) {
    snprintf(b, sizeof(b), "%s: lit @0x%08X is 0x%08X not 0x%08X\n", tag,
             (unsigned)lit_addr, (unsigned)cur, (unsigned)stock);
    ogate_log(b);
    return;
  }
  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)lit_addr;
  p[0].old_value = stock;
  p[0].new_value = new_val;
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = desc;
  rc_res = mmu_reserve_pages_for_patches(p, 1u);
  if (rc_res != 0) {
    snprintf(b, sizeof(b), "%s: mmu reserve failed rc_res=%d\n", tag, rc_res);
    ogate_log(b);
    return;
  }
  rc = apply_patches(p, 1u);
  snprintf(b, sizeof(b), "%s apply lit=0x%08X rc_res=%d rc=%d dst=0x%08X\n",
           tag, (unsigned)lit_addr, rc_res, rc,
           (unsigned)*(volatile uint32_t *)(uintptr_t)lit_addr);
  ogate_log(b);
  if (rc == E_PATCH_OK)
    *flag = 1;
}

static const struct og_ae_cell og_r8_ae_cells[14] = {
    /* AEITGSmt Table 1 e[2] @ 0xE13AB650..0xE13AB68C */
    {0xE13AB654u, 428u, 108u},
    {0xE13AB65Cu, 3360u, 4000u},
    {0xE13AB670u, 210u, 250u},
    {0xE13AB674u, 210u, 250u},
    {0xE13AB678u, 210u, 250u},
    {0xE13AB684u, 420u, 108u},
    {0xE13AB68Cu, 3376u, 4000u},
    /* AEITGSmt Table 3 e[2] @ 0xE13ABCD0..0xE13ABD0C */
    {0xE13ABCD4u, 330u, 26u},
    {0xE13ABCDCu, 3360u, 3968u},
    {0xE13ABCF0u, 210u, 248u},
    {0xE13ABCF4u, 210u, 248u},
    {0xE13ABCF8u, 210u, 248u},
    {0xE13ABD04u, 422u, 110u},
    {0xE13ABD0Cu, 3372u, 3996u},
};
uint32_t og_ae_paddrs[14];
int og_ae_np;

static void ogate_ae_grid_apply(void *priv, int delta) {
  char b[160];
  int rc, rc_res = 0;

  (void)priv;
  (void)delta;
  if (og_ae_applied) {
    NotifyBox(2500, "OG: AE grid already patched");
    return;
  }
  rc = ogate_apply_cells(og_r8_ae_cells, 14, "ogate AE 3:2 grid", og_ae_paddrs,
                         &og_ae_np, &rc_res, 0);
  snprintf(b, sizeof(b),
           "aegrid apply n=14 (%d slots) rc_res=%d rc=%d winH=%d\n", og_ae_np,
           rc_res, rc, (int)*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu);
  ogate_log(b);
  if (rc == E_PATCH_OK)
    og_ae_applied = 1;
}

/* Patch #17 (V4.4, R6 og_canvas_words 1:1 port - 1 merged ROM slot):
 * R6 header: Canon puts AF area / AF frame / face+eye frames in FaceYuv
 * coordinates and maps them onto a canvas that is (3H/2, H) when 3H > 2W,
 * else a HARD-CODED 640x426 - so a 640x360 movie FaceYuv is squeezed into the
 * middle 360 of 426 and faces were drawn up to 15 px low. R6's else branch
 * makes the canvas (W, W - H/2 - 1): 640x360 -> 640x459.
 *
 * R8 stock else branch @ 0xE066BF4A (module = the E066Bxxx FaceYuv/DAF
 * cluster): e066bf4a  mov.w r1,#640       (0x7120F44F) e066bf4e  strh
 * r1,[r0,#0] e066bf50  mov.w r1,#426       (0x71D5F44F) e066bf54  strh
 * r1,[r0,#2] R8 patch (verified by objdump simulation, identical semantics to
 * R6): e066bf48  b.n + ; strh r2,[r0]        strh r2,[r0] e066bf4c  sub.w
 * r1,r2,r1,lsr #1       H = W - H/2 e066bf50  subs r1,#1 ; nop            ...
 * -
 * 1 */
static const struct og_ae_cell og_r8_canvas_cells[3] = {
    {0xE066BF48u, 0xF44FE004u,
     0x8002E004u}, /* strh r2,[r0]  (canvas W = frame W) */
    {0xE066BF4Cu, 0x80017120u,
     0x0151EBA2u}, /* sub.w r1,r2,r1,lsr #1 = W - H/2 */
    {0xE066BF50u, 0x71D5F44Fu, 0xBF003901u}, /* subs r1,#1 ; nop */
};
uint32_t og_canvas_paddrs[3];
int og_canvas_np;

void ogate_canvas_apply(void *priv, int delta) {
  char b[170];
  int rc, rc_res = 0;

  (void)priv;
  (void)delta;
  if (og_canvas_applied) {
    NotifyBox(2500, "OG: canvas already patched");
    return;
  }
  rc = ogate_apply_cells(og_r8_canvas_cells, 3, "ogate AF/face canvas",
                         og_canvas_paddrs, &og_canvas_np, &rc_res, 1);
  snprintf(b, sizeof(b),
           "canvas apply n=3 (%d slots) rc_res=%d rc=%d w0=0x%08X\n",
           og_canvas_np, rc_res, rc,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE066BF48u);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_canvas_applied = 1;
    NotifyBox(3000, "OG canvas: W x (W-H/2-1)");
  }
}

/* Patch #21 (Dot 2 — R6 OG_POST_* + OG_CROP_TBL 1:1 port, 0 ROM patch slots):
 * R8 MvPostDevelop .data pointer table in live RAM:
 *   slots 0..3 @ { 0x0003D1C4, 0x0003D1C8, 0x0003D1CC, 0x0003D1D4 } (Digital IS
 * OFF) slot  4    @   0x0003D1D8 (p=5, Digital IS Standard: 4264x2400 ->
 * 4264x2844) stock ROM  = { 0xE22636C4, 0xE22637D4, 0xE22638E4, 0xE22656A4,
 * 0xE22657B4 } (0x110 B each) display crop tables: 0xE2262FE4 (slots 0..2) and
 * 0xE2263444 (slots 3..4), 0xA0 B each. */
const uint32_t og_post_slots[OG_POST_SLOTS_N] = {
    0x0003D1C4u, 0x0003D1C8u, 0x0003D1CCu, 0x0003D1D4u, 0x0003D1D8u};
const uint32_t og_post_stock[OG_POST_SLOTS_N] = {
    0xE22636C4u, 0xE22637D4u, 0xE22638E4u, 0xE22656A4u, 0xE22657B4u};
static const uint32_t og_crop_stock[2] = {0xE2262FE4u, 0xE2263444u};
/* 12-byte PostDev offset table ({zoom, (y_off<<16)|x_off, 0}) for centered
 * widescreen crop (th < 2160: XPan 1424, Scope 1608, Univisium 1920, DCI
 * 2024).
 */
static uint32_t og_post_ofs[3] __attribute__((aligned(32)));

/* Live View LCD/EVF 16:9 letterbox window rows in .data RAM (0 ROM slots).
 * Same verified addresses as xpan_mmu.c lv_rows_alt:
 *   0x00022B84 LCD  (900x600 area, stock 506 @ y=47)
 *   0x00022D64 EVF1 (1024x682 area, stock 576 @ y=53)
 *   0x00022F44 EVF2 (900x600 area, stock 506 @ y=131, y_pad=84) */
static const struct og_lv_win_row og_lv_win_rows[3] = {
    {0x00022B84u, 900u, 600u, 0u, 506u, 47u},
    {0x00022D64u, 1024u, 682u, 0u, 576u, 53u},
    {0x00022F44u, 900u, 600u, 84u, 506u, 131u},
};
static int og_lv_win_applied;

static void ogate_lv_win_apply(uint32_t th) {
  int i;
  char b[160];
  if (!og_lvfull || og_lv_win_applied || th <= 2160u)
    return;
  for (i = 0; i < 3; i++) {
    uint32_t a = og_lv_win_rows[i].addr;
    if (*(volatile uint32_t *)(uintptr_t)(a + 0x14u) !=
            og_lv_win_rows[i].stk_h ||
        *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) !=
            og_lv_win_rows[i].stk_h ||
        *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) !=
            og_lv_win_rows[i].stk_y) {
      snprintf(b, sizeof(b), "lv_win: row[%d]@0x%08X not stock - skipped\n", i,
               (unsigned)a);
      ogate_log(b);
      return;
    }
  }
  for (i = 0; i < 3; i++) {
    uint32_t a = og_lv_win_rows[i].addr;
    uint32_t h =
        (((uint32_t)og_lv_win_rows[i].win_w * th + 1920u) / 3840u) & ~1u;
    uint32_t y;
    if (h > og_lv_win_rows[i].area_h)
      h = og_lv_win_rows[i].area_h;
    if (h < 120u)
      h = 120u;
    y = (uint32_t)og_lv_win_rows[i].y_pad +
        ((uint32_t)og_lv_win_rows[i].area_h - h) / 2u;
    *(volatile uint32_t *)(uintptr_t)(a + 0x14u) = h;
    *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) = h;
    *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) = y;
  }
  ogate_clean_ram_range(0x00022B80u, 0x420u);
  og_lv_win_applied = 1;
  snprintf(b, sizeof(b),
           "lv_win apply OK: th=%d LCD=%dx%d y=%d EVF1=%dx%d y=%d (0 ROM)\n",
           (int)th, 900, (int)*(volatile uint32_t *)(uintptr_t)0x00022B98u,
           (int)*(volatile uint32_t *)(uintptr_t)0x00022BB0u, 1024,
           (int)*(volatile uint32_t *)(uintptr_t)0x00022D78u,
           (int)*(volatile uint32_t *)(uintptr_t)0x00022D90u);
  ogate_log(b);
}

void ogate_lv_win_revert(void) {
  int i;
  if (!og_lv_win_applied)
    return;
  for (i = 0; i < 3; i++) {
    uint32_t a = og_lv_win_rows[i].addr;
    *(volatile uint32_t *)(uintptr_t)(a + 0x14u) = og_lv_win_rows[i].stk_h;
    *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) = og_lv_win_rows[i].stk_h;
    *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) = og_lv_win_rows[i].stk_y;
  }
  ogate_clean_ram_range(0x00022B80u, 0x420u);
  og_lv_win_applied = 0;
}

void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH) {
  uint32_t g, dis_h = ((th * 10u + 4u) / 9u) & ~1u, g5;
  int i;
  if (!og_postdev_applied || !og_post_copy)
    return;
  g = ogate_gcd(th, inH);
  g5 = ogate_gcd(dis_h, inH);
  for (i = 0; i < OG_POST_SLOTS_N; i++) {
    uint8_t *post = og_post_copy + (uint32_t)i * OG_POST_REC_LEN;
    if (i == 4) {
      *(uint32_t *)(void *)(post + 0xC8u) = dis_h / g5;
      *(uint32_t *)(void *)(post + 0xD0u) = inH / g5;
    } else {
      *(uint32_t *)(void *)(post + 0xC8u) = th / g;
      *(uint32_t *)(void *)(post + 0xD0u) = inH / g;
    }
  }
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_copy,
                        (uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);
}

void ogate_postdev_apply(void *priv, int delta) {
  char b[200];
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint32_t dis_h = ((th * 10u + 4u) / 9u) & ~1u;
  uint32_t inH = 3374u;
  uint32_t g, g5;
  int i;

  (void)priv;
  (void)delta;
  if (og_postdev_applied)
    return;
  if (th >= 2160u && (og_inh != 0 || og_sblob_applied))
    inH = 4000u;

  for (i = 0; i < OG_POST_SLOTS_N; i++) {
    uint32_t cur = *(volatile uint32_t *)(uintptr_t)og_post_slots[i];
    const uint8_t *rom = (const uint8_t *)(uintptr_t)og_post_stock[i];
    int cidx = (i >= 3) ? 1 : 0;
    uint32_t exp_h = (i == 4) ? 2400u : 2160u;
    uint32_t exp_f4 = (i == 4) ? 0x095F10A7u : 0x086F0EFFu;
    uint32_t exp_104 = (i == 4) ? 0x00000000u : 0x086F0EFFu;
    if (cur != og_post_stock[i] ||
        *(const uint32_t *)(const void *)(rom + 0x34u) != 1080u ||
        *(const uint32_t *)(const void *)(rom + 0x3Cu) != 1080u ||
        *(const uint32_t *)(const void *)(rom + 0x58u) != exp_h ||
        *(const uint32_t *)(const void *)(rom + 0x68u) != (exp_h - 1u) ||
        *(const uint32_t *)(const void *)(rom + 0xB0u) != og_crop_stock[cidx] ||
        *(const uint32_t *)(const void *)(rom + 0xF4u) != exp_f4 ||
        *(const uint32_t *)(const void *)(rom + 0x104u) != exp_104) {
      snprintf(b, sizeof(b), "postdev: slot[%d]=0x%08X stock mismatch\n", i,
               (unsigned)cur);
      ogate_log(b);
      return;
    }
  }

  if (!og_post_copy)
    og_post_copy = malloc((uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);
  if (!og_crop_copy)
    og_crop_copy = malloc(2u * OG_CROP_LEN);
  if (!og_post_copy || !og_crop_copy) {
    ogate_log("postdev: malloc failed\n");
    return;
  }

  for (i = 0; i < 2; i++) {
    uint8_t *crop = og_crop_copy + (uint32_t)i * OG_CROP_LEN;
    memcpy(crop, (const void *)(uintptr_t)og_crop_stock[i], OG_CROP_LEN);
    if (th > 2160u)
      *(uint32_t *)(void *)(crop + 0x04u) = (th - 2160u) / 2u;
  }
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_crop_copy, 2u * OG_CROP_LEN);

  if (th < 2160u) {
    og_post_ofs[0] =
        0x00010000u; /* 1.0x zoom, pure 1:1 centered vertical crop */
    og_post_ofs[1] = (((2160u - th) / 2u) << 16);
    og_post_ofs[2] = 0u;
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_ofs,
                          sizeof(og_post_ofs));
  }

  g = ogate_gcd(th, inH);
  g5 = ogate_gcd(dis_h, inH);
  for (i = 0; i < OG_POST_SLOTS_N; i++) {
    uint8_t *post = og_post_copy + (uint32_t)i * OG_POST_REC_LEN;
    int cidx = (i >= 3) ? 1 : 0;
    memcpy(post, (const void *)(uintptr_t)og_post_stock[i], OG_POST_REC_LEN);
    *(uint32_t *)(void *)(post + 0x34u) = th / 2u;
    *(uint32_t *)(void *)(post + 0x3Cu) = th / 2u;
    if (i == 4) {
      if (th > 2160u) {
        *(uint32_t *)(void *)(post + 0x58u) = dis_h;
        *(uint32_t *)(void *)(post + 0x68u) = dis_h - 1u;
        *(uint32_t *)(void *)(post + 0xC8u) = dis_h / g5;
        *(uint32_t *)(void *)(post + 0xD0u) = inH / g5;
        *(uint32_t *)(void *)(post + 0xF4u) = ((dis_h - 1u) << 16) | 4263u;
      }
    } else if (th > 2160u) {
      *(uint32_t *)(void *)(post + 0x58u) = th;
      *(uint32_t *)(void *)(post + 0x68u) = th - 1u;
      *(uint32_t *)(void *)(post + 0xC8u) = th / g;
      *(uint32_t *)(void *)(post + 0xD0u) = inH / g;
      *(uint32_t *)(void *)(post + 0xF4u) = ((th - 1u) << 16) | 3839u;
      *(uint32_t *)(void *)(post + 0x104u) = ((th - 1u) << 16) | 3839u;
    } else if (th < 2160u) {
      /* Disable direct passthrough (+0x10/+0xE4/+0x100 = 0, +0xF8 =
       * 0x08010001 matching Canon p5 Digital IS crop) so +0xB4/+0xB8
       * center-crops th rows.
       */
      *(uint32_t *)(void *)(post + 0x10u) = 0u;
      *(uint32_t *)(void *)(post + 0xE4u) = 0u;
      *(uint32_t *)(void *)(post + 0xF8u) = 0x08010001u;
      *(uint32_t *)(void *)(post + 0x100u) = 0u;
      *(uint32_t *)(void *)(post + 0xB4u) = (uint32_t)(uintptr_t)og_post_ofs;
      *(uint32_t *)(void *)(post + 0xB8u) = (uint32_t)(uintptr_t)og_post_ofs;
    }
    *(uint32_t *)(void *)(post + 0xB0u) =
        (uint32_t)(uintptr_t)(og_crop_copy + (uint32_t)cidx * OG_CROP_LEN);
  }
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_copy,
                        (uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);

  for (i = 0; i < OG_POST_SLOTS_N; i++) {
    *(volatile uint32_t *)(uintptr_t)og_post_slots[i] =
        (uint32_t)(uintptr_t)(og_post_copy + (uint32_t)i * OG_POST_REC_LEN);
    ogate_clean_ram_u32(og_post_slots[i]);
  }
  og_postdev_applied = 1;
  ogate_lv_win_apply(og_raw_only ? 2560u : th);
  snprintf(b, sizeof(b),
           "postdev apply OK: th=%d dis=%d inH=%d ratio=%d:%d crop_y=%d "
           "ofs_y=%d (5 slots, 0 ROM)\n",
           (int)th, (int)dis_h, (int)inH, (int)(th / g), (int)(inH / g),
           (int)*(uint32_t *)(void *)(og_crop_copy + 0x04u),
           (th < 2160u) ? (int)((2160u - th) / 2u) : 0);
  ogate_log(b);
}

/* Patch #22 (Dot 2 — R6 og_enc_words: CodecMgr M1..M4/S8..R1 + MovRecState R2
 * + B1/B2/Pool11 + H264 & HEVC UHD): Applied for Open Gate (og_th > 2160)
 * using 8 merged ROM patch slots. */
static const struct og_ae_cell og_r8_enc_m23_cells[2] = {
    {0xE0902C80u, 0xF8DF082Au, 0xF8DF0850u}, /* M2 CME: 0xAA0000 -> 0xD00000 */
    {0xE0902C88u, 0x280209B4u,
     0x280209D8u}, /* M3 redimg: 0x5A0000 -> 0x6C0000 */
};
static const struct og_ae_cell og_r8_enc_ring_cells[4] = {
    {0xE0902D1Cu, 0x1A16130Eu, 0x2116130Eu}, /* S8 ring TBB idx3 -> 8K slot */
    {0xE0902D60u, 0xF44F5600u, 0xF44F6670u}, /* S9 ring width 8192 -> 3840 */
    {0xE0902D64u, 0xE0075787u, 0xE0076720u}, /* S10 ring height 4320 -> 2560 */
    {0xE0902D7Cu, 0x2A072107u, 0x2A072105u}, /* R1 ring depth 7 -> 5 (proven 24/25/30p) */
};
static const struct og_ae_cell og_r8_enc_r2_cells[1] = {
    {0xE053BBB4u, 0xF8C42107u,
     0xF8C42105u}, /* R2 MovRecState: enc ring 7 -> 5 (matches R1) */
};
/* HFR-only (50/60p) FULL STOCK Ring=7 + CME=10 encoder pool:
 *   Keep M1 (105.50 MiB for 7 * 15.00 MiB) in Heap 5 (106.58 MiB total) and move
 *   M2 (13.00 MiB for 10 * 1.25 MiB) + M3 (6.75 MiB for 10 * 0.625 MiB) + M4 (100 KiB)
 *   to Heap 11 (482.38 MiB total), funded by -28 MiB on Pool 11 sl/sl2 (-8 MiB B1/B2 +
 *   -20 MiB M2..M4). C1/R1 (CodecMgr) and C2/R2 (MovRecState) stay completely stock
 *   (CME=10, Ring=7), preventing Frame 7 CvramPrmTable overflow (CodecMgr.c:653). */
static const struct og_ae_cell og_r8_enc_ring_hfr_cells[3] = {
    {0xE0902D1Cu, 0x1A16130Eu, 0x2116130Eu}, /* S8 ring TBB idx3 -> 8K slot */
    {0xE0902D60u, 0xF44F5600u, 0xF44F6670u}, /* S9 ring width 8192 -> 3840 */
    {0xE0902D64u, 0xE0075787u, 0xE0076720u}, /* S10 ring height 4320 -> 2560 */
};
static const struct og_ae_cell og_r8_enc_p11_hfr_cells[2] = {
    /* First cut was -28 MiB (0x199BC8C0), enough for H.264: after M2/M3/M4 moved in, Heap 11
     * had 2.73 MiB spare and three H.264 4K50 clips ran clean. With HEVC the body hangs inside
     * AllocCVrmCBR right after ImgTbl[6], i.e. at the first of the three IBusMem_Alloc calls
     * that now allocate M2/M3/M4 from Heap 11 - the suspicion is that HEVC's Suite B (B1/B2,
     * which scale with the stream bitrate) already fills the heap, so the 13 MiB M2 alloc
     * returns NULL and Canon dereferences it without an assert. Give the heap 16 MiB more
     * headroom as a single-variable test: if HEVC then records, the cause is heap pressure;
     * if it still dies at the same line, it is not. */
    {0xE05AC4A0u, 0x1B5BC8C0u, 0x189BC8C0u}, /* Pool 11 sl: 437.74 -> 393.74 MiB (-44 MiB) */
    {0xE05AC4C0u, 0x08677D40u, 0x05A77D40u}, /* Pool 11 sl2: 134.47 -> 90.47 MiB (-44 MiB) */
};
/* 10-bit 50p: redirect Suite A to the 166.08 MiB heap-5 layout (kind 1 constructor).
 * Stock opener 0xE0770BA0: kind 0 -> bl 0xE076F78A (heap 5 = 106.58 MiB), kind 1 -> bl
 * 0xE076F8C4 (request 0x80 / template 0xE0F3FB28, heap 5 = 166.08 MiB). With 166 MiB in
 * Heap 5, Ring=7 (M1 105.00) + M2 13.00 + M3 6.75 + M4 0.10 = 124.85 MiB all fit there, so
 * 10-bit 50p can keep M2..M4 in Heap 5 as the working 10-bit 25p clip did. The instruction
 * at 0xE0770BCC is `bl 0xE076F78A` = word 0xFDDDF7FE; `bl 0xE076F8C4` = 0xFE7AF7FE. */
static const struct og_ae_cell og_r8_enc_suitea80_hfr10_cells[1] = {
    {0xE0770BCCu, 0xFDDDF7FEu, 0xFE7AF7FEu},
};
static const struct og_ae_cell og_r8_enc_heap11_hfr_cells[3] = {
    {0xE0902F38u, 0x9814348Cu, 0x200B348Cu}, /* M2 alloc: ldr r0,[sp,#0x50] -> movs r0,#11 */
    {0xE0902F6Cu, 0x9814462Au, 0x200B462Au}, /* M3 alloc: ldr r0,[sp,#0x50] -> movs r0,#11 */
    {0xE0902F84u, 0x9814A362u, 0x200BA362u}, /* M4 alloc: ldr r0,[sp,#0x50] -> movs r0,#11 */
};
static const struct og_ae_cell og_r8_enc_b12_cells[2] = {
    {0xE05AC300u, 0x900370AAu,
     0x900370C8u}, /* B1: 0x1540000 -> 0x1900000 (25.00 MB = 4096*2560*2.5
                      exact 10-bit 4:2:2!) */
    {0xE05AC304u, 0x7088F04Fu,
     0x70A0F04Fu}, /* B2: 0x1100000 -> 0x1400000 (20.00 MB = 4096*2560*2.0
                      exact!) */
};
static const struct og_ae_cell og_r8_enc_p11_cells[2] = {
    {0xE05AC4A0u, 0x1B5BC8C0u,
     0x1ADBC8C0u}, /* Pool 11 sl: 437.74 -> 429.74 MB (-8 MB for B1+B2+B2/4 =
                      +7.5 MB) */
    {0xE05AC4C0u, 0x08677D40u,
     0x07E77D40u}, /* Pool 11 sl2: 134.47 -> 126.47 MB (-8 MB) */
};
static const struct og_ae_cell og_r8_enc_m14_cells[2] = {
    {0xE09030D4u, 0x05940000u, 0x05500000u}, /* M1 image pool: 89.25 -> 85.00 MB
                                                (-4.25 MB for M2+M3+M4) */
    {0xE09030D8u, 0x00015180u, 0x00019000u}, /* M4: 86400 -> 102400 */
};
static const struct og_ae_cell og_r8_enc_m14_hfr_cells[2] = {
    /* 8-bit HFR preset: unchanged from the configuration that recorded the H.264 clips
     * (MVI_7686..7691, up to 13.68 s). 7 x 15.00 MiB = 105.00 fits in 105.50. */
    {0xE09030D4u, 0x05940000u, 0x06980000u}, /* M1 image pool: 89.25 -> 105.50 MiB */
    {0xE09030D8u, 0x00015180u, 0x00019000u}, /* M4: 86400 -> 102400 (kept for the 8-bit layout) */
};
static const struct og_ae_cell og_r8_enc_cvrm_cells[1] = {
    /* Codec::CVrmCalc.c @ 0xE05E77F8 (plane 6 HeightCMEReduct):
     * stock `cmp.w r6, #0x870` (2160) sends 2560 > 2160 into the 8K branch
     * (h >> 3 = 320 instead of 4K h >> 2 = 640), halving M3 height vs Sitter
     * GvCme mode 1 (4K 1/8H x 1/4V). Raise threshold to 2880 (0xB40) so 2560
     * stays in the 4K branch (5 x 640 KB = 3.125 MB <= M3 6.75 MB). */
    {0xE05E77F8u, 0x6F07F5B6u, 0x6F34F5B6u},
};
static const struct og_ae_cell og_r8_enc_h264_cells[12] = {
    {0xE222996Cu, 51u, 61u},
    {0xE2229974u, 120000u, 142000u}, /* UHD 30p IPB */
    {0xE222999Cu, 51u, 61u},
    {0xE22299A4u, 120000u, 142000u}, /* UHD 25p IPB */
    {0xE22299CCu, 51u, 61u},
    {0xE22299D4u, 60000u, 71000u}, /* UHD 30p IPB Light */
    {0xE22299FCu, 51u, 61u},
    {0xE2229A04u, 60000u, 71000u}, /* UHD 25p IPB Light */
    {0xE2229A5Cu, 51u, 61u},
    {0xE2229A64u, 120000u, 142000u}, /* UHD 24p IPB */
    {0xE2229A8Cu, 51u, 61u},
    {0xE2229A94u, 60000u, 71000u}, /* UHD 24p IPB Light */
};
static const struct og_ae_cell og_r8_enc_hevc_cells[15] = {
    {0xE222ACECu, 52u, 61u}, /* UHD 30p ALL-I */
    {0xE222AD1Cu, 52u, 61u}, /* UHD 25p ALL-I */
    {0xE222AD4Cu, 51u, 61u},
    {0xE222AD54u, 170000u, 201000u}, /* UHD 30p IPB */
    {0xE222AD7Cu, 51u, 61u},
    {0xE222AD84u, 170000u, 201000u}, /* UHD 25p IPB */
    {0xE222ADACu, 51u, 61u},
    {0xE222ADB4u, 85000u, 101000u}, /* UHD 30p IPB Light */
    {0xE222ADDCu, 51u, 61u},
    {0xE222ADE4u, 85000u, 101000u}, /* UHD 25p IPB Light */
    {0xE222AE0Cu, 52u, 61u},        /* UHD 24p ALL-I */
    {0xE222AE3Cu, 51u, 61u},
    {0xE222AE44u, 170000u, 201000u}, /* UHD 24p IPB */
    {0xE222AE6Cu, 51u, 61u},
    {0xE222AE74u, 85000u, 101000u}, /* UHD 24p IPB Light */
};
/* The HEVC 10-bit UHD rows that the encpool groups above do NOT cover. They are still
 * at HEVC level 5.1/5.2 in stock, and level 5.x MaxLumaPs is 8,912,896 while an open-gate
 * frame is 3840x2560 = 9,830,400, so any of these rows cannot encode 4K50 open gate. The
 * 50p/60p rows (139..142) and the 24/25/30p rows (143..151) are patched by
 * ogate_encpool_apply(), but these 30 HEVC rows with 4K-class bitrates (170..470 Mbit) were
 * left out, and there is no public mapping telling which of them Canon picks for a given
 * quality/fps pair. Raising them all costs ~7 patch slots after the merge in
 * ogate_apply_cells(). Generated from gang100.bin: rows where f8==1 (10-bit), f1==6,
 * kbps>=170000 and level<60. */
static const struct og_ae_cell og_r8_enc_hevc_uhd_extra_cells[30] = {
    {0xE222A56Cu, 52u, 61u},  /* HEVC UHD row 103 */
    {0xE222A59Cu, 52u, 61u},  /* HEVC UHD row 104 */
    {0xE222A5CCu, 51u, 61u},  /* HEVC UHD row 105 */
    {0xE222A5FCu, 51u, 61u},  /* HEVC UHD row 106 */
    {0xE222A62Cu, 52u, 61u},  /* HEVC UHD row 107 */
    {0xE222A65Cu, 52u, 61u},  /* HEVC UHD row 108 */
    {0xE222A68Cu, 51u, 61u},  /* HEVC UHD row 109 */
    {0xE222A6BCu, 51u, 61u},  /* HEVC UHD row 110 */
    {0xE222A74Cu, 52u, 61u},  /* HEVC UHD row 113 */
    {0xE222A77Cu, 52u, 61u},  /* HEVC UHD row 114 */
    {0xE222A7ACu, 52u, 61u},  /* HEVC UHD row 115 */
    {0xE222A7DCu, 52u, 61u},  /* HEVC UHD row 116 */
    {0xE222A80Cu, 52u, 61u},  /* HEVC UHD row 117 */
    {0xE222A83Cu, 52u, 61u},  /* HEVC UHD row 118 */
    {0xE222A86Cu, 51u, 61u},  /* HEVC UHD row 119 */
    {0xE222A89Cu, 51u, 61u},  /* HEVC UHD row 120 */
    {0xE222A92Cu, 52u, 61u},  /* HEVC UHD row 123 */
    {0xE222A95Cu, 52u, 61u},  /* HEVC UHD row 124 */
    {0xE222A98Cu, 51u, 61u},  /* HEVC UHD row 125 */
    {0xE222A9BCu, 51u, 61u},  /* HEVC UHD row 126 */
    {0xE222AA4Cu, 52u, 61u},  /* HEVC UHD row 129 */
    {0xE222AA7Cu, 52u, 61u},  /* HEVC UHD row 130 */
    {0xE222AAACu, 51u, 61u},  /* HEVC UHD row 131 */
    {0xE222AADCu, 51u, 61u},  /* HEVC UHD row 132 */
    {0xE222AB0Cu, 52u, 61u},  /* HEVC UHD row 133 */
    {0xE222AB3Cu, 52u, 61u},  /* HEVC UHD row 134 */
    {0xE222AB6Cu, 51u, 61u},  /* HEVC UHD row 135 */
    {0xE222AB9Cu, 51u, 61u},  /* HEVC UHD row 136 */
    {0xE222B13Cu, 51u, 61u},  /* HEVC UHD row 166 */
    {0xE222B16Cu, 51u, 61u},  /* HEVC UHD row 167 */
};
static const struct og_ae_cell og_r8_enc_hfr_cells[8] = {
    {0xE222984Cu, 52u, 61u}, /* H264 UHD 60p IPB 230M */
    {0xE222987Cu, 52u, 61u}, /* H264 UHD 50p IPB 230M */
    {0xE22298ACu, 52u, 61u}, /* H264 UHD 60p IPB Light 120M */
    {0xE22298DCu, 52u, 61u}, /* H264 UHD 50p IPB Light 120M */
    {0xE222AC2Cu, 52u, 61u}, /* HEVC UHD 60p IPB 340M */
    {0xE222AC5Cu, 52u, 61u}, /* HEVC UHD 50p IPB 340M */
    {0xE222AC8Cu, 52u, 61u}, /* HEVC UHD 60p IPB Light 170M */
    {0xE222ACBCu, 52u, 61u}, /* HEVC UHD 50p IPB Light 170M */
};
uint32_t og_encpool_paddrs[24];
int og_encpool_np;

void ogate_encpool_apply(void *priv, int delta) {
  static const struct {
    const struct og_ae_cell *cells;
    int count;
    const char *desc;
    int is_insn;
  } grps[9] = {
      {og_r8_enc_m23_cells, 2, "ogate enc M2/M3", 1},
      {og_r8_enc_ring_cells, 4, "ogate enc ring S8..R1", 1},
      {og_r8_enc_r2_cells, 1, "ogate enc R2 MovRecState", 1},
      {og_r8_enc_b12_cells, 2, "ogate enc B1/B2", 1},
      {og_r8_enc_p11_cells, 2, "ogate enc Pool11 sl", 0},
      {og_r8_enc_m14_cells, 2, "ogate enc M1/M4", 0},
      {og_r8_enc_h264_cells, 12, "ogate enc H264 L6.1+bps", 0},
      {og_r8_enc_hevc_cells, 15, "ogate enc HEVC L6.1+bps", 0},
      {og_r8_enc_cvrm_cells, 1, "ogate enc CVrmCalc CMEReduct", 1},
  };
  char b[190];
  int i, rc = 0, rc_res = 0, sub_n = 0;

  (void)priv;
  (void)delta;
  if (og_encpool_applied || og_lvl_applied) {
    NotifyBox(2500, "OG: enc pool/levels already active");
    return;
  }
  og_encpool_np = 0;
  /* 10-bit 50p test: use the exact 24-30p layout that the working 10-bit 25p clip used
   * (Ring=5, CME=10, M1 85 MiB, M2..M4 in Heap 5, Pool11 -8) and only change the fps, so
   * the heap placement is the single variable against the failing HFR layout. */
  int use_hfr = og_allow_hfr && !og_hfr_10bit;
  for (i = 0; i < 9; i++) {
    const struct og_ae_cell *cells = grps[i].cells;
    int count = grps[i].count;
    const char *desc = grps[i].desc;
    int is_insn = grps[i].is_insn;

    if (og_allow_hfr) {
      if (i == 1) {
        cells = og_r8_enc_ring_hfr_cells;
        count = 3;
        desc = "ogate enc HFR S8..S10 (ring7)";
        is_insn = 1;
      } else if (i == 2) {
        /* Keep MovRecState C2=10 and R2=7 stock to match CodecMgr C1=10 / R1=7. */
        continue;
      } else if (i == 4) {
        /* 8-bit: Pool11 -28M funds M2..M4 in Heap 11. 10-bit: M2..M4 stay in Heap 5, so only
         * the -8M for B1/B2 is needed. */
        cells = og_hfr_10bit ? og_r8_enc_p11_cells : og_r8_enc_p11_hfr_cells;
        count = 2;
        desc = og_hfr_10bit ? "ogate enc HFR10 Pool11 sl -8M" : "ogate enc HFR Pool11 sl -28M";
        is_insn = 0;
      } else if (i == 5) {
        cells = og_r8_enc_m14_hfr_cells;
        count = 2;
        desc = "ogate enc HFR M1=105.5M/M4";
        is_insn = 0;
      }
    }
    rc = ogate_apply_cells(cells, count, desc,
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res,
                           is_insn);
    if (rc != E_PATCH_OK) {
      snprintf(b, sizeof(b), "encpool grp[%d] (%s) failed rc_res=%d rc=%d\n", i,
               desc, rc_res, rc);
      ogate_log(b);
      ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
      og_encpool_np = 0;
      NotifyBox(3500, "OG encpool failed grp=%d rc=%d", i, rc);
      return;
    }
    og_encpool_np += sub_n;
  }
  if (use_hfr) {
    rc = ogate_apply_cells(og_r8_enc_heap11_hfr_cells, 3,
                           "ogate enc HFR M2..M4->Heap11",
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res,
                           1);
    if (rc != E_PATCH_OK) {
      snprintf(b, sizeof(b),
               "encpool HFR M2..M4->Heap11 failed rc_res=%d rc=%d\n", rc_res,
               rc);
      ogate_log(b);
      ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
      og_encpool_np = 0;
      NotifyBox(3500, "OG encpool Heap11 failed rc=%d", rc);
      return;
    }
    og_encpool_np += sub_n;
  }
  if (og_allow_hfr) {
    rc = ogate_apply_cells(og_r8_enc_hfr_cells, 8, "ogate enc HFR 50/60p L6.1",
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res,
                           0);
    if (rc == E_PATCH_OK)
      og_encpool_np += sub_n;
    else
      ogate_log("encpool: HFR 50/60p L6.1 patch skipped (non-fatal)\n");
    /* Every remaining HEVC 10-bit UHD row that level 5.x cannot encode. Without this a
     * 4K50 open-gate REC can hit a row still at 51/52 and be refused immediately. */
    rc = ogate_apply_cells(&og_r8_enc_hevc_uhd_extra_cells[0], 16,
                           "ogate enc HEVC UHD extra1 L6.1",
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res, 0);
    if (rc == E_PATCH_OK) {
      og_encpool_np += sub_n;
    } else {
      snprintf(b, sizeof(b),
               "encpool: HEVC UHD extra1 skipped rc_res=%d rc=%d\n", rc_res, rc);
      ogate_log(b);
    }
    rc = ogate_apply_cells(&og_r8_enc_hevc_uhd_extra_cells[16], 14,
                           "ogate enc HEVC UHD extra2 L6.1",
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res, 0);
    if (rc == E_PATCH_OK) {
      og_encpool_np += sub_n;
    } else {
      snprintf(b, sizeof(b),
               "encpool: HEVC UHD extra2 skipped rc_res=%d rc=%d\n", rc_res, rc);
      ogate_log(b);
    }
  }
  if (og_hfr_10bit) {
    rc = ogate_apply_cells(og_r8_enc_suitea80_hfr10_cells, 1,
                           "ogate enc HFR10 SuiteA 0x80 (heap5 166M)",
                           &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res, 1);
    if (rc != E_PATCH_OK) {
      snprintf(b, sizeof(b), "encpool SuiteA 0x80 redirect failed rc_res=%d rc=%d\n",
               rc_res, rc);
      ogate_log(b);
      ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
      og_encpool_np = 0;
      NotifyBox(3500, "OG encpool SuiteA 0x80 failed rc=%d", rc);
      return;
    }
    og_encpool_np += sub_n;
  }
  og_encpool_applied = 1;
  snprintf(b, sizeof(b),
           "encpool apply OK (%d slots, %s): M1..M4/S8..R1/R2/B1/B2/P11/CVrm + "
           "H264/HEVC L6.1+bps\n",
           og_encpool_np,
           og_hfr_10bit ? "ring=7/cme=10+SuiteA80"
                        : (og_allow_hfr ? "ring=7/cme=10+H11" : "ring=5/cme=10"));
  ogate_log(b);
}

/* Patch #15 (V4.2): R8 Sensor Timing T0..T6 for col 13 (4K 30p/25p/24p, fps
 * 2,3,4). slot 0 (Dir A):
 *     - fps2 (30p): copy Canon factory row 11 (Slot #0 30p mode) timing:
 *       T0=2257, T2=1244 (18.38 ms, 844 HD V-blank), T3=169, T4=798,
 *       T6=12192 us (12.19 ms + 17.5 ms PostDev = 29.69 ms < 33.35 ms).
 *     - fps3/4 (25p/24p): copy Canon factory row 12 (Photo 3:2 LV, Slot #0)
 *       timing: T0=2706/2822, T2=2068, T3=169, T4=798, T6=18281 us (proven).
 * legacy sblob (slot_mode=2): T2=1330 lines, T6=13400 us for row 13.
 */
static const struct og_ae_cell og_r8_timing_slot0_cells[10] = {
    {0xE138D180u, 0x08CF0000u,
     0x08D10000u}, /* T0 VTOTAL fps2: 2255 -> 2257 (row 11/12) */
    {0xE138D184u, 0x0B020A8Fu,
     0x0B060A92u}, /* T0 VTOTAL fps3/4: 2703/2818 -> 2706/2822 (row 12) */
    {0xE138D608u, 0x04960000u,
     0x04DC0000u}, /* T2 RO_HD  fps2 (30p): 1174 -> 1244 (Canon row 11 fps2) */
    {0xE138D60Cu, 0x04960496u,
     0x08140814u}, /* T2 RO_HD  fps3/4 (25/24p): 1174 -> 2068 (proven row 12) */
    {0xE138D84Cu, 0x00CA0000u, 0x00A90000u}, /* T3 START  fps2: 202 -> 169 */
    {0xE138D850u, 0x00CA00CAu, 0x00A900A9u}, /* T3 START  fps3/4: 202 -> 169 */
    {0xE138DA90u, 0x031F0000u, 0x031E0000u}, /* T4 HTOTAL fps2: 799 -> 798 */
    {0xE138DA94u, 0x031F031Fu, 0x031E031Eu}, /* T4 HTOTAL fps3/4: 799 -> 798 */
    {0xE138DF18u, 0x2DA60000u, 0x2FA00000u}, /* T6 ESYNC2 fps2 (30p): 11686 ->
                                                12192 us (Canon row 11 fps2) */
    {0xE138DF1Cu, 0x2DA62DA6u, 0x47694769u}, /* T6 RO_US  fps3/4 (25/24p): 11686
                                                -> 18281 us (proven row 12) */
};
static const struct og_ae_cell og_r8_timing_cells[4] = {
    {0xE138D608u, 0x04960000u, 0x05320000u}, /* T2 col13 fps2: 1174 -> 1330 */
    {0xE138D60Cu, 0x04960496u, 0x05320532u}, /* T2 col13 fps3/4: 1174 -> 1330 */
    {0xE138DF18u, 0x2DA60000u,
     0x34580000u}, /* T6 col13 fps2: 11686 -> 13400 us */
    {0xE138DF1Cu, 0x2DA62DA6u,
     0x34583458u}, /* T6 col13 fps3/4: 11686 -> 13400 us */
};
static struct og_ae_cell og_r8_hfr_col6_cells[2] = {
    /* NATIVE row 6 + slot 6 + sblob (4120 rows = 1207 HD = 12.78ms!) with TRUE
       stride-34 row 6 addresses: */
    {0xE138D518u, 0x04240424u,
     0x04D80460u}, /* row6 T2 60p/50p: 1060 -> 1120(<1128) / 1240(>1207 &
                      <1351!) */
    {0xE138DE28u, 0x2A5B2A5Bu, 0x32C832C8u}, /* row6 T6 60p/50p: 10843 -> 13000
                                                us (13.0ms < 16.67ms & 20ms!) */
};
/* Row 6 -> factory slot 0 (6192x4120, readout >= 1199 HD; Canon row 11 uses
 * T2=1244 HD = 18.38 ms, T6=12192 us) 50/60p timing:
 *   - T0: 60p 1127 -> 1129, 50p 1351 -> 1353 (exact 50.00/59.94 at T4=798)
 *   - T2: 60p kept 1060 (< T0=1129), 50p 1060 -> 1244 (factory row 11 slot 0;
 *         fits inside T0=1353 with 109 HD V-blank; stock 1060 cut off slot 0
 *         readout at ~row 3564 -> ISP miss=0x52 -> SensorDriverState.c:2858)
 *   - T3: 168 -> 169 (slot 0), T4: 799 -> 798 (slot 0 HD-1=797)
 *   - T6: 60p 10843 -> 10832 us (T2=1060), 50p 10843 -> 12192 us (factory
 *         row 11 slot 0: 3000 + 1244*(798/54)/2) */
static const struct og_ae_cell og_r8_hfr_slot0_cells[5] = {
    {0xE138D090u, 0x05470467u,
     0x05490469u}, /* row6 T0 60p/50p: 1127/1351 -> 1129/1353 */
    {0xE138D518u, 0x04240424u,
     0x04DC0424u}, /* row6 T2 60p/50p: 1060/1060 -> 1060/1244 (50p slot0) */
    {0xE138D75Cu, 0x00A800A8u,
     0x00A900A9u}, /* row6 T3 60p/50p: 168 -> 169 (slot0) */
    {0xE138D9A0u, 0x031F031Fu,
     0x031E031Eu}, /* row6 T4 60p/50p: 799 -> 798 (slot0 HD-1=797) */
    {0xE138DE28u, 0x2A5B2A5Bu,
     0x2FA02A50u}, /* row6 T6 60p/50p: 10843 -> 10832/12192 us (50p slot0) */
};
uint32_t og_timing_paddrs[16];
int og_timing_np;

static void ogate_timing_apply(void *priv, int delta) {
  char b[160];
  int n, rc, rc_res = 0;
  const struct og_ae_cell *cells;

  (void)priv;
  (void)delta;
  if (og_timing_applied)
    return;
  if (ogate_want_sblob()) {
    cells = og_r8_timing_cells;
    n = 4;
  } else {
    cells = og_r8_timing_slot0_cells;
    n = 10;
  }
  rc = ogate_apply_cells(cells, n, "ogate timing T0..T6", og_timing_paddrs,
                         &og_timing_np, &rc_res, 0);
  snprintf(b, sizeof(b),
           "timing apply n=%d (%d slots) rc_res=%d rc=%d t2_30=0x%08X "
           "t2=0x%08X t4=0x%08X t6_30=0x%08X t6=0x%08X\n",
           n, og_timing_np, rc_res, rc,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D608u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D60Cu,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DA94u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DF18u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DF1Cu);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    if (og_allow_hfr) {
      int hfr_n = 0, hfr_res = 0;
      if (!ogate_want_sblob()) {
        int hrc = ogate_apply_cells(
            og_r8_hfr_slot0_cells, 5, "ogate row6 slot0 50/60p timing",
            &og_timing_paddrs[og_timing_np], &hfr_n, &hfr_res, 0);
        if (hrc == E_PATCH_OK)
          og_timing_np += hfr_n;
        snprintf(b, sizeof(b),
                 "timing: row6->slot0 50/60p rc=%d(res=%d,n=%d) t0=0x%08X "
                 "t2=0x%08X t4=0x%08X t6=0x%08X\n",
                 hrc, hfr_res, hfr_n,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D090u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D518u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D9A0u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DE28u);
        ogate_log(b);
        if (hrc != E_PATCH_OK) {
          /* row 6 on slot 0 with stock timing: Canon's INT-10h assert */
          ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
          og_timing_np = 0;
          return;
        }
      } else {
        /* Optional 4K60 timing experiment (sblob path). Rules, so a bad cfg
         * cannot brick the body (review OG1/OG2/OG3/OG6):
         *   - both values must be given, otherwise nothing is overridden;
         *   - T2 must stay below the 60p VTOTAL ceiling (1128): above that the
         *     sensor would be asked for more rows than T0 allows;
         *   - T6 must fit inside a 60p frame with blanking left (<=15000 us);
         *   - the pair must keep >= 10.5 us per row, i.e. not faster than the
         *     native row6 line rate (otherwise it is the high-risk H3 hack).
         * The stock table is copied into a local so .val is never left
         * modified for the next apply/revert. */
        struct og_ae_cell hfr_cells[2];
        memcpy(hfr_cells, og_r8_hfr_col6_cells, sizeof(hfr_cells));
        if (og_hfr60_t2 || og_hfr60_t6) {
          int ok =
              (og_hfr60_t2 >= 512 && og_hfr60_t2 <= 1128 &&
               og_hfr60_t6 >= 6000 && og_hfr60_t6 <= 15000 &&
               (uint32_t)og_hfr60_t6 * 10u >= (uint32_t)og_hfr60_t2 * 105u);
          char b2[128];
          if (!ok) {
            snprintf(b2, sizeof(b2),
                     "hfr60 override REJECTED: T2=%d (max 1128) T6=%d "
                     "(6000..15000, >=10.5us/row)\n",
                     (int)og_hfr60_t2, (int)og_hfr60_t6);
          } else {
            hfr_cells[0].val =
                (hfr_cells[0].val & 0xFFFF0000u) | (uint32_t)og_hfr60_t2;
            hfr_cells[1].val =
                (hfr_cells[1].val & 0xFFFF0000u) | (uint32_t)og_hfr60_t6;
            {
              int rate100 = (og_hfr60_t2 > 0) ? (int)((uint32_t)og_hfr60_t6 * 100u / (uint32_t)og_hfr60_t2) : 0;
              snprintf(b2, sizeof(b2),
                       "hfr60 override: T2=%d T6=%d us (%d.%02d us/row)\n",
                       (int)og_hfr60_t2, (int)og_hfr60_t6,
                       rate100 / 100, rate100 % 100);
            }
          }
          ogate_log(b2);
        }
        int hrc = ogate_apply_cells(
            hfr_cells, 2, "ogate row6 slot6 sblob 50/60p timing",
            &og_timing_paddrs[og_timing_np], &hfr_n, &hfr_res, 0);
        if (hrc == E_PATCH_OK)
          og_timing_np += hfr_n;
        else {
          ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
          og_timing_np = 0;
          snprintf(b, sizeof(b),
                   "timing: col6->slot0 50/60p FAILED rc=%d(res=%d) - rolled back\n",
                   hrc, hfr_res);
          ogate_log(b);
          return;
        }
        snprintf(b, sizeof(b),
                 "timing: col6->slot0 50/60p rc=%d(res=%d,n=%d)\n", hrc,
                 hfr_res, hfr_n);
        ogate_log(b);
      }
    }
    og_timing_applied = 1;
  }
}

/* Patch #17 (Dot 1 — R6 #4 SAP input + #5 SAP Stages 1/2/6/8 + HIVSHD):
 * All 24 words lie on 0xE1F60000 (0xE1F61F2C..0xE1F64AB4, already remapped by
 * imgsize): 10 SAP (6192,3496) tables x 2 slots (6 & 13) + 4 HIVSHD VOFF knot
 * counts. */
static const struct og_ae_cell og_r8_sapall_cells[24] = {
    {0xE1F61F2Cu, 3496u, 4120u},
    {0xE1F61F9Cu, 3496u, 4120u}, /* DfmkParam 1 */
    {0xE1F620F4u, 3496u, 4120u},
    {0xE1F62164u, 3496u, 4120u}, /* DfmkParam 2 */
    {0xE1F624F0u, 3496u, 4120u},
    {0xE1F62560u, 3496u, 4120u}, /* DfmkParam 3 */
    {0xE1F62628u, 3496u, 4120u},
    {0xE1F62698u, 3496u, 4120u}, /* ChgainParam 1 */
    {0xE1F62950u, 3496u, 4120u},
    {0xE1F629C0u, 3496u, 4120u}, /* ChgainParam 2 */
    {0xE1F634C0u, 3496u, 4120u},
    {0xE1F63530u, 3496u, 4120u}, /* HivshdParam */
    {0xE1F63718u, 3496u, 4120u},
    {0xE1F63788u, 3496u, 4120u}, /* Exte_1Param 1 */
    {0xE1F64618u, 3496u, 4120u},
    {0xE1F64688u, 3496u, 4120u}, /* Exte_1Param 2 */
    {0xE1F64908u, 3496u, 4120u},
    {0xE1F64978u, 3496u, 4120u}, /* DsintegPath */
    {0xE1F64A44u, 3496u, 4120u},
    {0xE1F64AB4u, 3496u, 4120u}, /* OrbitParam */
    {0xE1F631B8u, 224u, 264u},
    {0xE1F631D4u, 224u, 264u}, /* HIVSHD VOFF tbl 1 */
    {0xE1F6330Cu, 224u, 264u},
    {0xE1F63328u, 224u, 264u}, /* HIVSHD VIR  tbl 2 */
};
static const struct og_ae_cell og_r8_defmk_cells[3] = {
    {0xE1F61B0Cu, 3496u, 4120u}, /* DefMk2 id=15 H1 */
    {0xE1F61B10u, 3496u, 4120u}, /* DefMk2 id=15 H2 */
    {0xE1F61B14u, 312u, 0u},     /* DefMk2 id=15 yCrop */
};
/* Patch #17b (HIVSHD 3:2 calibration lookup on single ROM page 0xE0610000, 2
 * merged slots): Prima::HivshdPath.c calls LvVOffset (0xE0614FF6, TBB
 * @0xE061500A) and VIR (0xE0615124, TBB @0xE0615136) with row (r2 = row - 6).
 * Stock row 6 & row 13 select 224-entry 16:9 tables (0x06), causing knot #56
 * overrun (purple stripe @ y=2227) when knot counts are raised to 264.
 * Redirecting row 6 & row 13 to the row 11/12 3:2 264-entry tables (LvVOffset
 * 0x14 -> 0x001071A0, VIR 0x13 -> 0x00107490) removes the purple stripe with
 * HIVSHD bypass OFF (keeping Canon factory shading active, zero yellow cast).
 */
static const struct og_ae_cell og_r8_hivshd_tbl_cells[4] = {
    {0xE0615008u, 0x0E06F002u,
     0x0E14F002u}, /* LvVOffset TBB row6:  0x06 -> 0x14 (264-knot 3:2) */
    {0xE0615010u, 0x090E0614u,
     0x090E1414u}, /* LvVOffset TBB row13: 0x06 -> 0x14 (264-knot 3:2) */
    {0xE0615134u, 0x0D06F002u,
     0x0D13F002u}, /* VIR       TBB row6:  0x06 -> 0x13 (264-knot 3:2) */
    {0xE061513Cu, 0x080D0613u,
     0x080D1313u}, /* VIR       TBB row13: 0x06 -> 0x13 (264-knot 3:2) */
};
uint32_t og_sapall_paddrs[26];
int og_sapall_np;
uint32_t og_hivtbl_paddrs[4];
int og_hivtbl_np;

/* Prima::HivshdPath.c @ 0xE0D75E66 ("imcg_sap_hivshd_bypass"):
 *   RAM 0x00021F3C (0x00021F34 + 8) = 1 bypasses HIVSHD vertical shading (0 ROM
 * slots). */
static uint32_t og_hivshd_bypass_orig;
static int og_hivshd_bypass_patched;

static void ogate_hivshd_bypass_apply(void) {
  char b[120];
  if (!og_hivshd_byp) {
    ogate_log("hivshd_bypass: OFF (Canon HIVSHD shading kept active)\n");
    return;
  }
  if (og_hivshd_bypass_patched)
    return;
  og_hivshd_bypass_orig = *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM;
  *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM = 1u;
  ogate_clean_ram_u32(OG_HIVSHD_BYPASS_RAM);
  og_hivshd_bypass_patched = 1;
  snprintf(b, sizeof(b), "hivshd_bypass: @0x%08X %d -> 1 (0 ROM)\n",
           (unsigned)OG_HIVSHD_BYPASS_RAM, (int)og_hivshd_bypass_orig);
  ogate_log(b);
}

void ogate_hivshd_bypass_revert(void) {
  if (!og_hivshd_bypass_patched)
    return;
  *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM = og_hivshd_bypass_orig;
  ogate_clean_ram_u32(OG_HIVSHD_BYPASS_RAM);
  og_hivshd_bypass_patched = 0;
}

/* Prima::OrbitParam.c (SAP Orbit stage) reads its register-write blob from
 * live RAM .data at 0x00022674 (copied from ROM 0xE2336F0C, delta 0xE2314898).
 * Entry 1 (row 6 / row 13, 0x0002269C) clips SAP to 3496 rows via
 * 0xD24148C8/D0 = 0x0DA7182F (3495 x 6191); entry 0 uses 0x1017182F (4120). */
static int og_orbit_ram_patched;

void ogate_orbit_ram_revert(void) {
  if (!og_orbit_ram_patched)
    return;
  *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0 = OG_ORBIT_STOCK_SZ;
  *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1 = OG_ORBIT_STOCK_SZ;
  ogate_clean_ram_range(OG_ORBIT_RAM_REG0, 0x20u);
  og_orbit_ram_patched = 0;
}

static void ogate_sap_all_apply(void *priv, int delta) {
  char b[180];
  int rc, rc2, rc3, rc_res = 0, rc_res2 = 0, rc_res3 = 0, def_n = 0;

  (void)priv;
  (void)delta;
  if (og_sapall_applied)
    return;
  rc = ogate_apply_cells(og_r8_sapall_cells, 24, "ogate SAP/HIVSHD 3:2",
                         og_sapall_paddrs, &og_sapall_np, &rc_res, 0);
  if (rc != E_PATCH_OK) {
    snprintf(b, sizeof(b), "sapall apply n=24 failed rc_res=%d rc=%d\n", rc_res,
             rc);
    ogate_log(b);
    return;
  }
  rc2 = ogate_apply_cells(og_r8_defmk_cells, 3, "ogate DefMk2 3:2",
                          &og_sapall_paddrs[og_sapall_np], &def_n, &rc_res2, 0);
  if (rc2 != E_PATCH_OK) {
    snprintf(b, sizeof(b), "sapall DefMk2 failed rc_res=%d rc=%d\n", rc_res2,
             rc2);
    ogate_log(b);
    ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
    og_sapall_np = 0;
    return;
  }
  og_sapall_np += def_n;
  if (!og_hivtbl_applied) {
    rc3 = ogate_apply_cells(og_r8_hivshd_tbl_cells, 4,
                            "ogate HIVSHD 3:2 VOFF/VIR", og_hivtbl_paddrs,
                            &og_hivtbl_np, &rc_res3, 1);
    if (rc3 != E_PATCH_OK) {
      snprintf(b, sizeof(b), "sapall HIVSHD tbl failed rc_res=%d rc=%d\n",
               rc_res3, rc3);
      ogate_log(b);
      ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
      og_sapall_np = 0;
      return;
    }
    og_hivtbl_applied = 1;
  }
  og_sapall_applied = 1;
  ogate_hivshd_bypass_apply();
  snprintf(b, sizeof(b),
           "sapall apply n=27 (%d slots) rc_res=%d rc=%d hiv=%d "
           "hivtbl=(0x%08X,0x%08X)\n",
           og_sapall_np, rc_res2, rc2,
           (int)*(volatile uint32_t *)(uintptr_t)0xE1F631B8u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0615010u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE061513Cu);
  ogate_log(b);
  {
    uint32_t r0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_REG0;
    uint32_t v0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0;
    uint32_t r1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_REG1;
    uint32_t v1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1;
    if (r0 == 0xD24148C8u && v0 == OG_ORBIT_STOCK_SZ && r1 == 0xD24148D0u &&
        v1 == OG_ORBIT_STOCK_SZ) {
      *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0 = OG_ORBIT_FULL_SZ;
      *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1 = OG_ORBIT_FULL_SZ;
      ogate_clean_ram_range(OG_ORBIT_RAM_REG0, 0x20u);
      og_orbit_ram_patched = 1;
      ogate_log(
          "orbit ram @0x000226A0/B0: 0x0DA7182F -> 0x1017182F (4120 rows)\n");
    } else {
      snprintf(b, sizeof(b), "orbit ram skip: r0=0x%08X v0=0x%08X v1=0x%08X\n",
               (unsigned)r0, (unsigned)v0, (unsigned)v1);
      ogate_log(b);
    }
  }
}

/* Patch #18 (Dot 1 — R6 #6 PprchMvRawPro RAM copy + 1 ROM literal redirect):
 * Copy 0xE22434E0..0xE2246300 (11808 B), rebase internal pointers, patch 3
 * movie 4K records (0xE2243C8C, 0xE2243F98, 0xE224409C) and 2 side records
 * (0xE22452E4, 0xE22453F8) to 4120/4020 rows, then redirect literal 0xE0C0BA50.
 */

static void ogate_mvraw_apply(void *priv, int delta) {
  static const uint32_t recs[3] = {0xE2243C8Cu, 0xE2243F98u, 0xE224409Cu};
  static const uint32_t stg2_recs[2] = {0xE2243C8Cu, 0xE224409Cu};
  static const uint32_t side_recs[2] = {0xE22452E4u, 0xE22453F8u};
  static const struct og_cmos_cell edits[11] = {
      {0x20u, 3496u, 4120u}, {0x3Cu, 102u, 98u},    {0x44u, 3388u, 4020u},
      {0x4Cu, 1796u, 2108u}, {0x5Cu, 3496u, 4120u}, {0x68u, 102u, 98u},
      {0x70u, 3388u, 4020u}, {0x80u, 3388u, 4020u}, {0x88u, 1694u, 2010u},
      {0xA0u, 3387u, 4019u}, {0xB0u, 3388u, 4020u},
  };
  static const struct og_cmos_cell stg2_edits[11] = {
      {0xB8u, 1u, 0u},
      {0xC0u, 3384u, 4020u},
      {0xC8u, 2u, 1u},
      {0xD0u, 2u, 1u},
      {0xD8u, 0x00020003u, 0x00010003u},
      {0xDCu, 0x00030004u, 0x00030002u},
      {0xE0u, 1u, 3u},
      {0xE4u, 4016u, 2008u},
      {0xE8u, 2256u, 1340u},
      {0xF4u, 4016u, 2008u},
      {0xF8u, 2256u, 1340u},
  };
  static const struct og_cmos_cell sub2_edits[11] = {
      {0x1Cu, 4015u, 2007u},
      {0x20u, 2255u, 1339u},
      {0x28u, 0u, 2u},
      {0x2Cu, 4016u, 2008u},
      {0x30u, 2256u, 1336u},
      {0x44u, 2007u, 1003u},
      {0x48u, 1127u, 667u},
      {0x54u, 2008u, 1004u},
      {0x58u, 1128u, 668u},
      {0x5Cu, 0x020F0202u, 0x010F0101u},
      {0x60u, 0x0A010201u, 0x00010101u},
  };
  char b[180];
  uint32_t base_dst, o;
  int r, e;

  (void)priv;
  (void)delta;
  if (og_mvraw_applied)
    return;
  if (!og_mvraw_copy)
    og_mvraw_copy = malloc(OG_MVRAW_LEN);
  if (!og_mvraw_copy) {
    ogate_log("mvraw: malloc failed\n");
    return;
  }

  base_dst = (uint32_t)(uintptr_t)og_mvraw_copy;
  memcpy(og_mvraw_copy, (const void *)(uintptr_t)OG_MVRAW_LO, OG_MVRAW_LEN);
  for (o = 0; o < OG_MVRAW_LEN; o += 4u) {
    uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + o);
    if (*w >= OG_MVRAW_LO && *w < OG_MVRAW_HI)
      *w = (*w - OG_MVRAW_LO) + base_dst;
  }

  for (r = 0; r < 3; r++) {
    for (e = 0; e < 11; e++) {
      uint32_t *w =
          (uint32_t *)(void *)(og_mvraw_copy +
                               (recs[r] + edits[e].off - OG_MVRAW_LO));
      if (*w != edits[e].stock) {
        snprintf(b, sizeof(b), "mvraw: rec[%d]+0x%02X is %d not %d\n", r,
                 (unsigned)edits[e].off, (int)*w, (int)edits[e].stock);
        ogate_log(b);
        return;
      }
      *w = edits[e].val;
    }
  }
  for (r = 0; r < 2; r++) {
    for (e = 0; e < 11; e++) {
      uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy +
                                         (stg2_recs[r] + stg2_edits[e].off -
                                          OG_MVRAW_LO));
      if (*w != stg2_edits[e].stock) {
        snprintf(b, sizeof(b), "mvraw: stg2[%d]+0x%02X is %d not %d\n", r,
                 (unsigned)stg2_edits[e].off, (int)*w,
                 (int)stg2_edits[e].stock);
        ogate_log(b);
        return;
      }
      *w = stg2_edits[e].val;
    }
  }
  for (e = 0; e < 11; e++) {
    uint32_t *w =
        (uint32_t *)(void *)(og_mvraw_copy +
                             (0xE2245A70u + sub2_edits[e].off - OG_MVRAW_LO));
    if (*w != sub2_edits[e].stock) {
      snprintf(b, sizeof(b), "mvraw: sub2+0x%02X is %d not %d\n",
               (unsigned)sub2_edits[e].off, (int)*w, (int)sub2_edits[e].stock);
      ogate_log(b);
      return;
    }
    *w = sub2_edits[e].val;
  }
  for (r = 0; r < 2; r++) {
    uint32_t *w =
        (uint32_t *)(void *)(og_mvraw_copy + (side_recs[r] - OG_MVRAW_LO));
    if (w[0x10u / 4u] != 7u || w[0x14u / 4u] != 6016u ||
        w[0x18u / 4u] != 3374u) {
      snprintf(b, sizeof(b), "mvraw: side[%d] mismatch y=%d %dx%d\n", r,
               (int)w[4], (int)w[5], (int)w[6]);
      ogate_log(b);
      return;
    }
    w[0x10u / 4u] = 323u;
  }

  ogate_clean_ram_range(base_dst, OG_MVRAW_LEN);
  ogate_apply_lit_patch(OG_MVRAW_LIT, OG_MVRAW_LO, base_dst,
                        "ogate MvRawPro 3:2 table", "mvraw", &og_mvraw_applied);
}

/* Patch #19 (Dot 1 — Engine::SapInOut.c RAW buffer tables copy + 2 ROM
 * literals): tbl0 (50 x 12 B @ 0xE1F6C6C8, lit 0xE0BE26D0): expand all 14
 * full-frame 4K entries (pprch 0..6, 13, 25..30) from (6048 x 3388) -> (6048 x
 * 4020). tbl1 (50 x 12 B @ 0xE1F6CAC4, lit 0xE0BE26D4): expand the exact same
 * 14 sub-RAW entries from (1004 x 564) -> (1004 x 668), matching RawShrink sub2
 * output height (2008x1340 -> crop(y=2, h=1336) -> 1004x668). */

static void ogate_sapinout_apply(void *priv, int delta) {
  char b[160];
  uint32_t i, hits = 0, base_dst0, base_dst1;
  int applied0 = 0, applied1 = 0;

  (void)priv;
  (void)delta;
  if (og_sapio_applied)
    return;
  if (!og_sapio_copy)
    og_sapio_copy = malloc(OG_SAPIO_LEN * 2u);
  if (!og_sapio_copy) {
    ogate_log("sapio: malloc failed\n");
    return;
  }

  base_dst0 = (uint32_t)(uintptr_t)og_sapio_copy;
  base_dst1 = base_dst0 + OG_SAPIO_LEN;
  memcpy(og_sapio_copy, (const void *)(uintptr_t)OG_SAPIO_TBL, OG_SAPIO_LEN);
  memcpy(og_sapio_copy + OG_SAPIO_LEN, (const void *)(uintptr_t)OG_SAPIO1_TBL,
         OG_SAPIO_LEN);
  for (i = 0; i < OG_SAPIO_CNT; i++) {
    uint32_t *w0 = (uint32_t *)(void *)(og_sapio_copy + i * 12u);
    uint32_t *w1 = (uint32_t *)(void *)(og_sapio_copy + OG_SAPIO_LEN + i * 12u);
    if (w0[1] == 6048u && w0[2] == 3388u) {
      if (w1[1] != 1004u || w1[2] != 564u) {
        snprintf(b, sizeof(b), "sapio: tbl1[%d] mismatch %dx%d\n", (int)i,
                 (int)w1[1], (int)w1[2]);
        ogate_log(b);
        return;
      }
      w0[2] = 4020u;
      w1[2] = 668u;
      hits++;
    }
  }
  if (hits != 14u) {
    snprintf(b, sizeof(b), "sapio: expected 14 hits, got %d\n", (int)hits);
    ogate_log(b);
    return;
  }
  ogate_clean_ram_range(base_dst0, OG_SAPIO_LEN * 2u);
  ogate_apply_lit_patch(OG_SAPIO_LIT, OG_SAPIO_TBL, base_dst0,
                        "ogate SapInOut tbl0 3:2", "sapio0", &applied0);
  if (!applied0)
    return;
  ogate_apply_lit_patch(OG_SAPIO1_LIT, OG_SAPIO1_TBL, base_dst1,
                        "ogate SapInOut tbl1 3:2", "sapio1", &applied1);
  if (!applied1) {
    ogate_unpatch((uintptr_t)OG_SAPIO_LIT);
    return;
  }
  og_sapio_applied = 1;
}

/* Patch #20 (Dot 1 — R6 #7 Prima::ObIntegParam.c OB size table copy + 1 ROM
 * literal): 86 entries x 8 B @ 0xE222C83C: expand all 15 entries of (6024 x
 * 3388) -> 4020. */

static void ogate_obinteg_apply(void *priv, int delta) {
  char b[160];
  uint32_t i, hits = 0, base_dst;

  (void)priv;
  (void)delta;
  if (og_obi_applied)
    return;
  if (!og_obi_copy)
    og_obi_copy = malloc(OG_OBI_LEN);
  if (!og_obi_copy) {
    ogate_log("obi: malloc failed\n");
    return;
  }

  base_dst = (uint32_t)(uintptr_t)og_obi_copy;
  memcpy(og_obi_copy, (const void *)(uintptr_t)OG_OBI_TBL, OG_OBI_LEN);
  for (i = 0; i < OG_OBI_CNT; i++) {
    uint32_t *w = (uint32_t *)(void *)(og_obi_copy + i * 8u);
    if (w[0] == 6024u && w[1] == 3388u) {
      w[1] = 4020u;
      hits++;
    }
  }
  if (hits != 15u) {
    snprintf(b, sizeof(b), "obi: expected 15 hits, got %d\n", (int)hits);
    ogate_log(b);
    return;
  }
  ogate_clean_ram_range(base_dst, OG_OBI_LEN);
  ogate_apply_lit_patch(OG_OBI_LIT, OG_OBI_TBL, base_dst,
                        "ogate ObInteg 3:2 table", "obi", &og_obi_applied);
}

/* Patch #23 (Engine::PprchMvShadingItg.c @ 0xE22AB9B0, literal 0xE0CC3138):
 * rec[0] (+0xC8) and rec[7] (+0x3D8) both carry 6024x3388 (crop 6008x3380).
 * Expand to 6024x4020 (crop 6008x4012) and update vertical tile counts:
 * [20]=(ceil(4012/16)<<16)|2=0x00FB0002, [24]=(16<<16)|8=0x00100008,
 * [25]=5<<16=0x00050000. */

static uint8_t og_shditg_ram[OG_SHDITG_LEN] __attribute__((aligned(32)));

static void ogate_shditg_apply(void *priv, int delta) {
  static const uint32_t rec_ofs[2] = {0xC8u, 0x3D8u};
  char b[160];
  int i;

  (void)priv;
  (void)delta;
  if (og_shditg_applied)
    return;
  memcpy(og_shditg_ram, (const void *)(uintptr_t)OG_SHDITG_BASE, OG_SHDITG_LEN);
  for (i = 0; i < 2; i++) {
    uint32_t *r = (uint32_t *)(void *)(og_shditg_ram + rec_ofs[i]);
    /* h below 4020 would ask for fewer tile rows than the stock 3:2 record.
     */
    uint32_t h =
        (og_shd_h >= 4020 && og_shd_h <= 4400) ? (uint32_t)og_shd_h : 4020u;
    uint32_t tiles =
        (h - 8u + 15u) / 16u; /* 4020 -> 251 (0xFB); 4120 -> 257 (0x101) */
    uint32_t blk = (tiles + 15u) / 16u; /* 251 -> 16; 257 -> 17 */
    uint32_t pad = blk * 16u - tiles;   /* 16*16-251 = 5; 17*16-257 = 15      */
    if (r[0] != 6024u || r[1] != 3388u || r[4] != 6008u || r[5] != 3380u ||
        r[11] != 6024u || r[12] != 3388u || r[20] != 0x00D40002u ||
        r[24] != 0x000E0008u || r[25] != 0x000C0000u) {
      snprintf(b, sizeof(b), "shditg: rec[%d] stock mismatch (%dx%d)\n", i,
               (int)r[0], (int)r[1]);
      ogate_log(b);
      return;
    }
    r[1] = h;
    r[5] = h - 8u; /* stock: 3388 -> 3380, i.e. h-8 */
    r[12] = h;
    r[20] = (tiles << 16) | 2u;
    r[24] = (blk << 16) | 8u;
    r[25] = (pad << 16);
    /* Anchor: only at the default height, where the formula must reproduce
     * the 4020 header exactly - a mismatch there means the derivation is
     * wrong and the patch would change behaviour nobody asked about. */
    if (h == 4020u && (r[24] != 0x00100008u || r[25] != 0x00050000u)) {
      snprintf(b, sizeof(b),
               "shditg: rec[%d] header mismatch r24=0x%08X r25=0x%08X - "
               "refusing\n",
               i, (unsigned)r[24], (unsigned)r[25]);
      ogate_log(b);
      return;
    }
  }
  {
    const uint32_t *r0 =
        (const uint32_t *)(const void *)(og_shditg_ram + rec_ofs[0]);
    snprintf(b, sizeof(b), "shditg: h=%d r20=0x%08X r24=0x%08X r25=0x%08X\n",
             (int)r0[1], (unsigned)r0[20], (unsigned)r0[24], (unsigned)r0[25]);
    ogate_log(b);
  }
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_shditg_ram, OG_SHDITG_LEN);
  ogate_apply_lit_patch(
      OG_SHDITG_LIT, OG_SHDITG_BASE, (uint32_t)(uintptr_t)og_shditg_ram,
      "ogate PprchMvShadingItg 3:2", "shditg", &og_shditg_applied);
}

/* Patch #24 (EColor::ColorCshd.c @ 0xE1F72518): update 16:9 record 6024x3388
 * yOff=102 -> 6024x4020 yOff=98 (matching Canon's 3:2 record @ 0xE1F7241C).
 */
static struct og_ae_cell og_r8_cshd_cells[2] = {
    {0xE1F7251Cu, 3388u,
     4020u}, /* value replaced by ogate.shd_h at apply time */
    {0xE1F7252Cu, 102u, 98u},
};
uint32_t og_cshd_paddrs[2];
int og_cshd_np;

static void ogate_cshd_apply(void *priv, int delta) {
  char b[160];
  int rc, rc_res = 0;

  (void)priv;
  (void)delta;
  if (og_cshd_applied)
    return;
  {
    uint32_t h =
        (og_shd_h >= 4020 && og_shd_h <= 4400) ? (uint32_t)og_shd_h : 4020u;
    og_r8_cshd_cells[0].val = h;
    rc = ogate_apply_cells(og_r8_cshd_cells, 2, "ogate ColorCshd 3:2",
                           og_cshd_paddrs, &og_cshd_np, &rc_res, 0);
  }
  snprintf(b, sizeof(b), "cshd apply n=2 (%d slots) rc_res=%d rc=%d h=%d\n",
           og_cshd_np, rc_res, rc,
           (int)*(volatile uint32_t *)(uintptr_t)0xE1F7251Cu);
  ogate_log(b);
  if (rc == E_PATCH_OK)
    og_cshd_applied = 1;
}

static void ogate_sblob_rollback(int did_imgh, int did_ae, int did_timing,
                                 int did_sapall, int did_mvraw, int did_sapio,
                                 int did_obi, int did_shditg, int did_cshd) {
  if (did_cshd) {
    ogate_unpatch_addrs(og_cshd_paddrs, og_cshd_np);
    og_cshd_np = 0;
    og_cshd_applied = 0;
  }
  if (did_shditg) {
    ogate_unpatch((uintptr_t)OG_SHDITG_LIT);
    og_shditg_applied = 0;
  }
  if (did_obi) {
    ogate_unpatch((uintptr_t)OG_OBI_LIT);
    og_obi_applied = 0;
  }
  if (did_sapio) {
    ogate_unpatch((uintptr_t)OG_SAPIO1_LIT);
    ogate_unpatch((uintptr_t)OG_SAPIO_LIT);
    og_sapio_applied = 0;
  }
  if (did_mvraw) {
    ogate_unpatch((uintptr_t)OG_MVRAW_LIT);
    og_mvraw_applied = 0;
  }
  if (did_sapall) {
    if (og_hivtbl_applied) {
      ogate_unpatch_addrs(og_hivtbl_paddrs, og_hivtbl_np);
      og_hivtbl_np = 0;
      og_hivtbl_applied = 0;
    }
    ogate_hivshd_bypass_revert();
    ogate_orbit_ram_revert();
    ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
    og_sapall_np = 0;
    og_sapall_applied = 0;
  }
  if (did_timing) {
    ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
    og_timing_np = 0;
    og_timing_applied = 0;
  }
  if (did_ae) {
    ogate_unpatch_addrs(og_ae_paddrs, og_ae_np);
    og_ae_np = 0;
    og_ae_applied = 0;
  }
  if (did_imgh) {
    ogate_unpatch((uintptr_t)OG_IMGH_COL6_ADDR);
    ogate_unpatch((uintptr_t)OG_IMGH_COL13_ADDR);
    og_imgh_applied = 0;
  }
}

/* Patch #16 (V4.2, R6 MemoryNavigator RAW ring port for R8 active_map=7):
 * Real hardware OGPROBE.LOG confirmed active_map=7 (Region 4 total =
 * 0x04D55300): m7[0x01] @ m+0x1398: {reg=4, ofs=0x0,        sz=0x00CC0000,
 * cnt=3}  (12.75M = 4096*2176*1.5) m7[0x12] @ m+0x14A8: {reg=4, ofs=0x02640000,
 * sz=0x0138A980, cnt=2}  (19.54M = 6048*3388) Lowering m7[0x01].cnt 3 -> 2
 * while raising m7[0x01].sz 0x00CC0000 -> 0x00F00000 (15.00M = 4096*2560*1.5)
 * avoids the 2.25M YUV overlap, and leaves room for m7[0x12] @ ofs=0x01E00000,
 * sz=0x017A0000 (23.625M x 2 > 6048*4020 = 0x0172FC80, total end 0x04D40000 <=
 * 0x04D55300). */

const struct og_mnav_sub og_mnav_subs[10] = {
    {"m5", 0x02A8u},  {"m10", 0x0578u}, {"m4", 0x0848u}, {"m1", 0x0B18u},
    {"mM3", 0x0DE8u}, {"m2", 0x10B8u},  {"m7", 0x1388u}, {"m8", 0x1658u},
    {"m6", 0x1928u},  {"m9", 0x1BF8u},
};
uint8_t og_mnav_kind[10]; /* 0=none, 1=CaseA(e01 sz/cnt + e12 ofs/sz),
                                    2=CaseB(e12 cnt 3->2 + sz),
                                    4=Case4(e00 40Mx2 + e01 r3:15Mx3 + e12 r4:23.6Mx3),
                                    5=Case5(raw-only: r4 e01 12.75Mx2 + e12 23.6Mx2) */

static int ogate_mnav_patch_sub(uint32_t m, int s) {
  uint32_t e00 = m + og_mnav_subs[s].ofs + 0x00u * 16u;
  uint32_t e01 = m + og_mnav_subs[s].ofs + 0x01u * 16u;
  uint32_t e12 = m + og_mnav_subs[s].ofs + 0x12u * 16u;
  uint32_t r00 = *(volatile uint32_t *)(uintptr_t)(e00 + 0u);
  uint32_t o00 = *(volatile uint32_t *)(uintptr_t)(e00 + 4u);
  uint32_t s00 = *(volatile uint32_t *)(uintptr_t)(e00 + 8u);
  uint32_t c00 = *(volatile uint32_t *)(uintptr_t)(e00 + 12u);
  uint32_t r01 = *(volatile uint32_t *)(uintptr_t)(e01 + 0u);
  uint32_t o01 = *(volatile uint32_t *)(uintptr_t)(e01 + 4u);
  uint32_t s01 = *(volatile uint32_t *)(uintptr_t)(e01 + 8u);
  uint32_t c01 = *(volatile uint32_t *)(uintptr_t)(e01 + 12u);
  uint32_t r12 = *(volatile uint32_t *)(uintptr_t)(e12 + 0u);
  uint32_t o12 = *(volatile uint32_t *)(uintptr_t)(e12 + 4u);
  uint32_t s12 = *(volatile uint32_t *)(uintptr_t)(e12 + 8u);
  uint32_t c12 = *(volatile uint32_t *)(uintptr_t)(e12 + 12u);

  if (og_raw_only &&
      r01 == 4u && o01 == 0u && s01 == OG_MNAV_E01_SZ_OLD &&
      c01 == OG_MNAV_E01_CNT_OLD && r12 == 4u && o12 == OG_MNAV_E12_OFS_OLD &&
      s12 == OG_MNAV_E12_SZ_OLD && c12 == 2u) {
    /* RAW-only 6192x4120: keep Region 3 and 2160p YUV size untouched; only
     * drop e01 cnt 3->2 (25.5M) so e12 fits 23.6M x 2 inside Region 4 (77.3M). */
    *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = 2u;
    ogate_clean_ram_u32(e01 + 12u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = 0x01980000u;
    ogate_clean_ram_u32(e12 + 4u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
    ogate_clean_ram_u32(e12 + 8u);
    return 5;
  }
  /* Case 4 takes one of the three m7[0x00] buffers. MVI_5599 (10-bit 50p) shows
   * frame n+2 inside frame n, a ring of 2 overrun; the 3-buffer preset uses case 1. */
  if (og_hfr_10bit != OG_HFR10_3BUF &&
      r00 == 3u && o00 == 0u && s00 == OG_MNAV_E00_SZ_OLD &&
      c00 == OG_MNAV_E00_CNT_OLD && r01 == 4u && o01 == 0u &&
      s01 == OG_MNAV_E01_SZ_OLD && c01 == OG_MNAV_E01_CNT_OLD &&
      r12 == 4u && o12 == OG_MNAV_E12_OFS_OLD &&
      s12 == OG_MNAV_E12_SZ_OLD && c12 == 2u) {
    *(volatile uint32_t *)(uintptr_t)(e00 + 8u) = OG_MNAV_E00_SZ_NEW;
    ogate_clean_ram_u32(e00 + 8u);
    *(volatile uint32_t *)(uintptr_t)(e00 + 12u) = OG_MNAV_E00_CNT_NEW;
    ogate_clean_ram_u32(e00 + 12u);
    *(volatile uint32_t *)(uintptr_t)(e01 + 0u) = 3u;
    ogate_clean_ram_u32(e01 + 0u);
    *(volatile uint32_t *)(uintptr_t)(e01 + 4u) = OG_MNAV_E01_R3_OFS;
    ogate_clean_ram_u32(e01 + 4u);
    *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_NEW;
    ogate_clean_ram_u32(e01 + 8u);
    *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = 3u;
    ogate_clean_ram_u32(e01 + 12u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 0u) = 4u;
    ogate_clean_ram_u32(e12 + 0u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_R4_OFS;
    ogate_clean_ram_u32(e12 + 4u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
    ogate_clean_ram_u32(e12 + 8u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = OG_MNAV_E12_R4_CNT;
    ogate_clean_ram_u32(e12 + 12u);
    return 4;
  }
  if (r01 == 4u && o01 == 0u && s01 == OG_MNAV_E01_SZ_OLD &&
      c01 == OG_MNAV_E01_CNT_OLD && r12 == 4u && o12 == OG_MNAV_E12_OFS_OLD &&
      s12 == OG_MNAV_E12_SZ_OLD && c12 == 2u) {
    *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_NEW;
    ogate_clean_ram_u32(e01 + 8u);
    *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_NEW;
    ogate_clean_ram_u32(e01 + 12u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_NEW;
    ogate_clean_ram_u32(e12 + 4u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
    ogate_clean_ram_u32(e12 + 8u);
    return 1;
  }
  if (s12 == OG_MNAV_E12_SZ_OLD && c12 == 3u) {
    *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
    ogate_clean_ram_u32(e12 + 8u);
    *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = 2u;
    ogate_clean_ram_u32(e12 + 12u);
    return 2;
  }
  return 0;
}

/* Read only: every used m7 entry, to see which rings are 2 deep. */
static void ogate_mnav_log_m7(uint32_t m, const char *when) {
  char b[200];
  int i, n = 0, len = 0;

  for (i = 0; i < 45; i++) {
    const volatile uint32_t *e =
        (const volatile uint32_t *)(uintptr_t)(m + OG_MNAV_M7_OFS + (uint32_t)i * 16u);
    if (!e[2] || !e[3])
      continue;
    if (!n)
      len = snprintf(b, sizeof(b), "m7 %s:", when);
    len += snprintf(b + len, sizeof(b) - (size_t)len, " %02X=r%d:%X/%Xx%d", i,
                    (int)e[0], (unsigned)e[1], (unsigned)e[2], (int)e[3]);
    if (++n == 4) {
      snprintf(b + len, sizeof(b) - (size_t)len, "\n");
      ogate_log(b);
      n = 0;
    }
  }
  if (n) {
    snprintf(b + len, sizeof(b) - (size_t)len, "\n");
    ogate_log(b);
  }
}

static void ogate_mnav_apply(void *priv, int delta) {
  char b[200];
  uint32_t m;
  int s, hits = 0;

  (void)priv;
  (void)delta;
  if (og_mnav_applied)
    return;
  m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
  if (!ogate_ram_ptr_ok(m)) {
    snprintf(b, sizeof(b), "mnav: bad ptr 0x%08X\n", (unsigned)m);
    ogate_log(b);
    return;
  }
  memset(og_mnav_kind, 0, sizeof(og_mnav_kind));
  ogate_mnav_log_m7(m, "stock");
  for (s = 0; s < 10; s++) {
    int k = ogate_mnav_patch_sub(m, s);
    if (k) {
      og_mnav_kind[s] = (uint8_t)k;
      hits++;
      snprintf(b, sizeof(b), "mnav %s apply OK (case %d) @0x%08X\n",
               og_mnav_subs[s].name, k, (unsigned)m);
      ogate_log(b);
    }
  }
  if (hits > 0) {
    ogate_mnav_log_m7(m, "patched");
    og_mnav_obj = m;
    og_mnav_applied = 1;
    snprintf(b, sizeof(b),
             "mnav apply OK: %d sub-map(s) expanded yuv 15.0M + raw 23.6M\n",
             hits);
    ogate_log(b);
  } else {
    uint32_t e01 = m + OG_MNAV_E01_OFS;
    uint32_t e12 = m + OG_MNAV_E12_OFS;
    snprintf(b, sizeof(b),
             "mnav: no matching sub-map; m7 e01=(%d,0x%X,0x%08X,%d) "
             "e12=(%d,0x%X,0x%08X,%d)\n",
             (int)*(volatile uint32_t *)(uintptr_t)(e01 + 0u),
             (unsigned)*(volatile uint32_t *)(uintptr_t)(e01 + 4u),
             (unsigned)*(volatile uint32_t *)(uintptr_t)(e01 + 8u),
             (int)*(volatile uint32_t *)(uintptr_t)(e01 + 12u),
             (int)*(volatile uint32_t *)(uintptr_t)(e12 + 0u),
             (unsigned)*(volatile uint32_t *)(uintptr_t)(e12 + 4u),
             (unsigned)*(volatile uint32_t *)(uintptr_t)(e12 + 8u),
             (int)*(volatile uint32_t *)(uintptr_t)(e12 + 12u));
    ogate_log(b);
  }
}

void ogate_mnav_recheck(void) {
  char b[96];
  uint32_t m;
  int s;

  if (!og_mnav_applied || !ogate_safe_point())
    return;
  m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
  if (!ogate_ram_ptr_ok(m))
    return;
  for (s = 0; s < 10; s++) {
    int k = ogate_mnav_patch_sub(m, s);
    if (k) {
      og_mnav_kind[s] = (uint8_t)k;
      og_mnav_obj = m;
      snprintf(b, sizeof(b), "mnav %s: re-applied (case %d)\n",
               og_mnav_subs[s].name, k);
      ogate_log(b);
    }
  }
}

/* Patch #21 (R6 og_memmap_words twin — Prima::DevPathParam.c 0xE1042D58 +
 * Prima::DevPathProductParam.c 0xE104B228, 85 x 0x190 byte-for-byte twin):
 * Only 4 ROM literals reference these two tables (0xE074D6D8/0xE074DAD4 ->
 * 0xE1042D58 and 0xE0173154/0xE01733A8 -> 0xE104B228). Copy once to RAM
 * (34,000 B), patch all 6 full-frame 4K records (+0x6C/+0x78, aligned +0x10/
 * +0x98, RAW +0x130, YUV +0x170), and redirect all 4 ROM literals. */

static const struct og_ae_cell og_r8_dafmode_cells[7] = {
    {0xE0C2277Cu, 0xD03B2833u,
     0xD0392833u}, /* mode 51 (0x33): beq -> movs r4,#2 */
    {0xE0C227A4u, 0x3F35373Fu,
     0x3F35353Fu}, /* mode 27 (0x1B) byte[1]: 0x37 -> 0x35 */
    {0xE0C227ACu, 0x3F3F373Bu,
     0x3F3F353Bu}, /* mode 35 (0x23) byte[1]: 0x37 -> 0x35 */
    {0xE0C227B4u, 0x00353537u,
     0x00353535u}, /* mode 42 (0x2A) byte[0]: 0x37 -> 0x35 */
    {0xE0C227C4u, 0x181A1A18u,
     0x18181A18u}, /* mode 54 (0x36) byte[2]: 0x1A -> 0x18 */
    {0xE0C227E8u, 0x18221A1Au,
     0x18221818u}, /* modes 88,89 (0x58,0x59) bytes[0..1]: 0x1A -> 0x18 */
    {0xE0C227ECu, 0x1822181Au,
     0x18221818u}, /* mode 92 (0x5C) byte[0]: 0x1A -> 0x18 */
};

static uint32_t og_dafcap_ram[(OG_DAFCAP_MAIN_CNT + OG_DAFCAP_FACT_CNT) * 3u]
    __attribute__((aligned(32)));
uint32_t og_dafcap_paddrs[2];
int og_dafcap_np;
uint32_t og_slot_paddrs[2];
int og_slot_np;
uint32_t og_dafmode_paddrs[1];
int og_dafmode_np;
int og_slot_applied;

static int ogate_is_row13_mode(uint32_t m) {
  return m == 27u || m == 35u || m == 42u || m == 51u || m == 54u || m == 88u ||
         m == 89u || m == 92u;
}

static int ogate_is_row6_mode(uint32_t m) {
  return m == 28u || m == 43u || m == 44u || m == 52u || m == 55u || m == 91u;
}

static uint32_t ogate_patch_dafcap_table(uint32_t rom_base, uint32_t *dst,
                                         uint32_t cnt) {
  uint32_t i, hits = 0;

  memcpy(dst, (const void *)(uintptr_t)rom_base, cnt * 12u);
  for (i = 0; i < cnt; i++) {
    uint32_t *e = dst + i * 3u;
    if (ogate_is_row13_mode(e[0]) && e[1] == 4u) {
      e[1] = 2u;
      e[2] = 6u; /* Hadi=0: 6024x824 matching ImageSequenceParam slot0 col2 */
      hits++;
    } else if (og_allow_hfr && ogate_is_row6_mode(e[0]) && e[1] == 2u &&
               e[2] == 4u) {
      e[2] = 6u; /* row 6 (50/60p) -> slot 0 6024x824 matching
                    ImageSequenceParam slot0 col2 */
    }
  }
  return hits;
}

/* Movie Servo AF on sensor slot 0. Canon gives slot 0 to photo live view (AF path
 * type 0), where the phase image has a lower black level up to ISO 1600
 * (Sv <= 0x1400). Three AF stages switch to it: satdet 0xE0D7D13E, orbit
 * 0xE0D7E78E, chgain 0xE0D7EB80. In movie the sensor keeps the normal black level,
 * so view A got 4,500 to 10,500 too much and focus failed in dim light. The
 * photo values become the normal ones of the same tables, in movie mode only. */
static const struct og_ae_cell og_r8_afblack_cells[4] = {
    {0xE1F9DAF4u, 0x00000C00u, 0x00002000u}, /* orbit  view A */
    {0xE1F9DB04u, 0x00000C00u, 0x00002000u}, /* orbit  view B */
    {0xE1F9E054u, 0x06000000u, 0x10000000u}, /* chgain view A */
    {0xE1F9E064u, 0x06000000u, 0x10000000u}, /* chgain view B */
};
static const struct og_ae_cell og_r8_afsat_ram[4] = { /* satdet, Canon's .data */
    {0x0002A75Cu, 0x5BB0u, 0x6FB0u},
    {0x0002A76Cu, 0x5F98u, 0x7398u},
    {0x0002A79Cu, 0xAB60u, 0xBF60u},
    {0x0002A7ACu, 0xB330u, 0xC730u},
};
static uint32_t og_afblack_paddrs[4];
static int og_afblack_np;
static int og_afblack_applied;
static int og_afblack_failed;

static int ogate_afsat_write(int on) {
  int i;
  for (i = 0; i < 4; i++) {
    const struct og_ae_cell *c = &og_r8_afsat_ram[i];
    if (*(volatile uint32_t *)(uintptr_t)c->addr != (on ? c->stock : c->val))
      return 0;
  }
  for (i = 0; i < 4; i++) {
    const struct og_ae_cell *c = &og_r8_afsat_ram[i];
    *(volatile uint32_t *)(uintptr_t)c->addr = on ? c->val : c->stock;
    ogate_clean_ram_u32(c->addr);
  }
  return 1;
}

/* Called when slot 0 is applied or reverted and once a second: photo live view
 * needs the stock values back. Single data words, safe while live view runs. */
void ogate_afblack_sync(void) {
  int want = og_slot_applied && is_movie_mode();
  int rc, rc_res = 0, sat;
  char b[120];

  if (!og_slot_applied)
    og_afblack_failed = 0;
  if (want == og_afblack_applied || (want && og_afblack_failed))
    return;
  if (want) {
    rc = ogate_apply_cells(og_r8_afblack_cells, 4, "ogate AF black level 3:2",
                           og_afblack_paddrs, &og_afblack_np, &rc_res, 0);
    if (rc != E_PATCH_OK) {
      og_afblack_failed = 1;
      snprintf(b, sizeof(b), "afblack apply failed rc_res=%d rc=%d\n", rc_res, rc);
      ogate_log(b);
      return;
    }
  } else {
    ogate_unpatch_addrs(og_afblack_paddrs, og_afblack_np);
    og_afblack_np = 0;
  }
  sat = ogate_afsat_write(want);
  og_afblack_applied = want;
  snprintf(b, sizeof(b), "afblack %s: orbit=0x%X chgain=0x%08X satdet=%d\n",
           want ? "on" : "off",
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE1F9DAF4u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE1F9E054u, sat);
  ogate_log(b);
}

static void ogate_slot_remap_apply(void *priv, int delta) {
  struct og_ae_cell cells[2], dc_cells[2];
  char b[180];
  int ncells = 0, rc, rc_res = 0, rc_dm, rc_res_dm = 0, rc_dc, rc_res_dc = 0;
  uint32_t cur, cur6, hits0, hits1;
  uint32_t *t0 = &og_dafcap_ram[0];
  uint32_t *t1 = &og_dafcap_ram[OG_DAFCAP_MAIN_CNT * 3u];

  (void)priv;
  (void)delta;
  if (og_slot_applied)
    return;
  cur = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR;
  if (cur != OG_SLOT_ROW13_OLD) {
    snprintf(b, sizeof(b), "slot13: @0x%08X is %d not %d - refused\n",
             (unsigned)OG_SLOT_ROW13_ADDR, (int)cur, (int)OG_SLOT_ROW13_OLD);
    ogate_log(b);
    NotifyBox(3500, "OG slot13: word not stock");
    return;
  }
  if (og_allow_hfr) {
    cur6 = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW6_ADDR;
    if (cur6 != OG_SLOT_ROW6_OLD) {
      snprintf(b, sizeof(b), "slot6: @0x%08X is %d not %d - refused\n",
               (unsigned)OG_SLOT_ROW6_ADDR, (int)cur6, (int)OG_SLOT_ROW6_OLD);
      ogate_log(b);
      NotifyBox(3500, "OG slot6: word not stock");
      return;
    }
  }

  hits0 = ogate_patch_dafcap_table(OG_DAFCAP_MAIN_BASE, t0, OG_DAFCAP_MAIN_CNT);
  hits1 = ogate_patch_dafcap_table(OG_DAFCAP_FACT_BASE, t1, OG_DAFCAP_FACT_CNT);
  if (hits0 != 8u || hits1 != 8u) {
    snprintf(b, sizeof(b), "dafcap: bad hits %d/%d (expected 8/8)\n",
             (int)hits0, (int)hits1);
    ogate_log(b);
    NotifyBox(3500, "OG dafcap: table mismatch");
    return;
  }
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_dafcap_ram,
                        (uint32_t)sizeof(og_dafcap_ram));

  dc_cells[0].addr = OG_DAFCAP_FACT_LIT;
  dc_cells[0].stock = OG_DAFCAP_FACT_BASE;
  dc_cells[0].val = (uint32_t)(uintptr_t)t1;
  dc_cells[1].addr = OG_DAFCAP_MAIN_LIT;
  dc_cells[1].stock = OG_DAFCAP_MAIN_BASE;
  dc_cells[1].val = (uint32_t)(uintptr_t)t0;
  rc_dc = ogate_apply_cells(dc_cells, 2, "ogate dafcap row13 col2->6",
                            og_dafcap_paddrs, &og_dafcap_np, &rc_res_dc, 0);
  snprintf(b, sizeof(b),
           "dafcap apply n=2 (%d slots) rc_res=%d rc=%d dst=0x%08X\n",
           og_dafcap_np, rc_res_dc, rc_dc, (unsigned)(uintptr_t)t0);
  ogate_log(b);
  if (rc_dc != E_PATCH_OK) {
    NotifyBox(3500, "OG dafcap patch err %d", rc_dc);
    return;
  }

  rc_dm = ogate_apply_cells(og_r8_dafmode_cells, 7, "ogate dafmode row13 4->2",
                            og_dafmode_paddrs, &og_dafmode_np, &rc_res_dm, 1);
  snprintf(b, sizeof(b),
           "dafmode apply n=7 (%d slots) rc_res=%d rc=%d w0=0x%08X\n",
           og_dafmode_np, rc_res_dm, rc_dm,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR);
  ogate_log(b);
  if (rc_dm != E_PATCH_OK) {
    if (og_dafcap_np > 0) {
      ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
      og_dafcap_np = 0;
    }
    NotifyBox(3500, "OG dafmode patch err %d", rc_dm);
    return;
  }

  if (og_allow_hfr) {
    cells[ncells].addr = OG_SLOT_ROW6_ADDR;
    cells[ncells].stock = OG_SLOT_ROW6_OLD;
    cells[ncells].val = OG_SLOT_ROW6_NEW;
    ncells++;
  }
  cells[ncells].addr = OG_SLOT_ROW13_ADDR;
  cells[ncells].stock = OG_SLOT_ROW13_OLD;
  cells[ncells].val = OG_SLOT_ROW13_NEW;
  ncells++;
  rc = ogate_apply_cells(cells, ncells,
                         og_allow_hfr ? "ogate slot6+13->slot0"
                                      : "ogate slot13 row13->slot0",
                         og_slot_paddrs, &og_slot_np, &rc_res, 0);
  snprintf(b, sizeof(b), "slot13 apply rc_res=%d rc=%d r6=%d r13=%d\n", rc_res,
           rc, (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW6_ADDR,
           (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR);
  ogate_log(b);
  if (rc != E_PATCH_OK) {
    if (og_dafmode_np > 0) {
      ogate_unpatch_addrs(og_dafmode_paddrs, og_dafmode_np);
      og_dafmode_np = 0;
    }
    if (og_dafcap_np > 0) {
      ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
      og_dafcap_np = 0;
    }
    return;
  }
  og_slot_applied = 1;
  ogate_afblack_sync();
}

/* Direction A entry point: RAW pipe first
 * (OutImageSize/AE/SAP/MvRaw/SapIO/OBI/ MNav/scaler), then move row 13 onto
 * factory Slot #0.  Nothing in the CMOS or DIGIC RAM blobs is written, so
 * Canon's SYNGEN1 (INT-10h) phase stays stock.
 */
void ogate_slot0_apply(void *priv, int delta) {
  char b[200];

  (void)priv;
  (void)delta;
  if (og_slot_applied) {
    NotifyBox(2500, "OG: slot 0 already patched");
    return;
  }
  if (RECORDING) {
    og_slot_pending = 0;
    ogate_log("slot0: refused while RECORDING\n");
    NotifyBox(3000, "OG: Stop recording first");
    return;
  }
  if (!ogate_safe_point()) {
    og_slot_pending = 1;
    ogate_log("slot0: deferred until safe point (press MENU or Photo mode)\n");
    NotifyBox(4000, "OG: Press Canon MENU or Photo mode to apply Slot0");
    return;
  }
  og_slot_pending = 0;
  ogate_mode_line();

  if (ogate_rawpipe_apply(og_slot_mode == 1))
    ogate_slot_remap_apply(0, 0);
  if (!og_slot_applied)
    return; /* callers undo the rest: ogate_sensor_check() */

  ogate_arm_mode_snapshot();
  snprintf(b, sizeof(b),
           "slot0 apply OK: r6=%d r13=%d (factory 6192x4120), timing=%d\n",
           (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW6_ADDR,
           (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR,
           og_slot_mode == 1 ? 1 : 0);
  ogate_log(b);
  NotifyBox(4000, "OG Slot0 3:2 + RAW Pipe ON");
}

/* Canon DebugMsg RAM-ring capture + zero-SD-I/O REC telemetry (R8 1.5.0).
 * 0x00004D80 holds the DryOS DM manager object (verified @0xE086B3F4).
 * dmstore(255, 1) + dmstart keeps all classes in RAM with zero card I/O
 * during recording; dumpf flushes the ring to SD root 2s after REC stops. */
int og_dm_armed;


