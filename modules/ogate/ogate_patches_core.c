/* Open Gate core ROM/RAM patches: sizeindex, enccls, imgsize, senwin, table, scaler, enclevel, live, orca, devpath. */
#include "ogate_internal.h"

/* ---- Layer 6: playback size index (round 121) -------------------------
 * R8's MVP_GetMovieSize is at 0xE0B195BA (reached from FA_MVP_GetMovieSize
 * 0xE013F094 by a tail call). It classifies the clip from the player object:
 *
 *   e0b195c4  ldr.w r1,[r0,#0xA90]   ; width
 *   e0b195c8  cmp.w r1,#3840
 *   e0b195cc  beq   3840_case
 *   e0b195ce  cmp.w r1,#1920
 *   e0b195d2  beq   1920_case
 *   3840_case:
 *   e0b195d6  ldr.w r1,[r0,#0xA94]   ; height
 *   e0b195da  cmp.w r1,#2160         ; ONLY 2160 is accepted
 *   e0b195de  bne   done             ; <-- this is what we neutralise
 *   e0b195e0  movs  r4,#1            ; UHD index
 *
 * canon-r5-mod does the same thing on R6 ("playback size index maps 3840 x any
 * height to the UHD index", og_pb_words 0xE04EFB84/B98). Patching the 4 bytes
 * at 0xE0B195DC turns `bne` (0xD1xx) into `b` (0xE0xx) while keeping the cmp.w
 * low half, so a 3840-wide clip of ANY height - e.g. the open gate 3840x2560 -
 * is classified as UHD instead of failing the height check. The 1920 branch is
 * already harmless: its `bne` has offset 0 (no-op).
 */
/* The stock branch SKIPS the acceptance: `bne` jumps to 0xE0B195F0 where r4 is
 * still -1 (reject). Round 121 turned it into `b.n` (0xE007...), which jumps
 * there UNCONDITIONALLY and so rejected even a stock 3840x2160 clip. The fix is
 * a NOP: the `cmp.w` stays for reference and `movs r4,#1` always runs, so 3840
 * x ANY height is accepted. Verified with objdump: e0b195da  f5b1 6f07  cmp.w
 * r1,#2160 e0b195de  d107       bne.n 0xe0b195f0   <-- stock: skip accept
 *   e0b195e0  2401       movs  r4,#1        <-- acceptance
 *   e0b195e2  e005       b.n   0xe0b195f0
 * New word keeps the cmp.w low half 0x6F07 and makes 0xDE = 0xBF00 (nop). */
/* MovieDS::MovPlayer.c @ 0xE0B15C98 (same 0xE0B10000 page -> 0 extra MMU
 * pages): After bl mvpCheckCompatiTable, force the OK branch (beq -> b.n
 * 0xe0b15caa) so non-2160 heights (2560/1608/1424) and >120 Mbps bitrates pass
 * compatibility check. */
/* MovieDS::MovPlayer.c:5203 MVP_GetMovieSizeIndex (same 0xE0B10000 page -> 0
 * extra MMU pages): 0xE0B19EB6: cmp r1,r2 (2160); beq 0xe0b19eca; else
 * ASSERT(5203) -> CRASH73.LOG! Turn beq into unconditional b.n 0xe0b19eca (movs
 * r4,#3) so 3840 x ANY passes. */

int og_pbidx_applied;

void ogate_sizeindex_apply(void *priv, int delta) {
  struct patch p[3];
  char b[200];
  int rc, rc_res;
  uint32_t h = *(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
  uint32_t ck = *(volatile uint32_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR;
  uint32_t s2 = *(volatile uint32_t *)(uintptr_t)OG_PB_SZIDX2_ADDR;

  (void)priv;
  (void)delta;
  if (og_pbidx_applied)
    return;
  ogate_mode_line();

  if (h != OG_PB_SIZEIDX_OLD || ck != OG_PB_COMPATI_OK_OLD ||
      s2 != OG_PB_SZIDX2_OLD) {
    snprintf(b, sizeof(b),
             "pbidx: stock mismatch @5DC=0x%08X @C98=0x%08X @EB6=0x%08X\n",
             (unsigned)h, (unsigned)ck, (unsigned)s2);
    ogate_log(b);
    NotifyBox(4000, "OG pbidx: word not stock");
    return;
  }
  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
  p[0].old_value = OG_PB_SIZEIDX_OLD;
  p[0].new_value = OG_PB_SIZEIDX_NEW;
  p[0].size = 4;
  p[0].is_instruction = 1;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate playback size index any height";

  p[1].addr = (uint8_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR;
  p[1].old_value = OG_PB_COMPATI_OK_OLD;
  p[1].new_value = OG_PB_COMPATI_OK_NEW;
  p[1].size = 4;
  p[1].is_instruction = 1;
  p[1].keep_rom_memtype = 1;
  p[1].description = "ogate playback compati bypass";

  p[2].addr = (uint8_t *)(uintptr_t)OG_PB_SZIDX2_ADDR;
  p[2].old_value = OG_PB_SZIDX2_OLD;
  p[2].new_value = OG_PB_SZIDX2_NEW;
  p[2].size = 4;
  p[2].is_instruction = 1;
  p[2].keep_rom_memtype = 1;
  p[2].description = "ogate playback sizeindex2 skip assert";

  rc_res = mmu_reserve_pages_for_patches(p, 3);
  rc = apply_patches(p, 3);
  snprintf(b, sizeof(b),
           "pbidx apply rc_res=%d rc=%d now=0x%08X ck=0x%08X s2=0x%08X\n",
           rc_res, rc,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SZIDX2_ADDR);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_pbidx_applied = 1;
  } else {
    NotifyBox(3500, "OG pbidx failed rc=0x%x", (unsigned)rc);
  }
}

/* Canon's player puts three display buffers of width x height x 2.5 bytes (10-bit)
 * at 0x3_48D88000, and the decoder's six pictures right behind them at
 * 0x3_4CDD0000. At 3840x2560 the third display buffer ends 0x608000 bytes inside
 * the first decoder picture, which later frames use as reference. Moving the
 * pictures up by that much keeps even Canon's full 0x0A600000 request inside the
 * 0x0AD00000 region (resource 0x33, ROM table 0xE0F3EB68). */
int og_pbmem_applied;

void ogate_pbmem_apply(void) {
  static const uint32_t w[2][3] = {
      {OG_PB_IMGBASE_LO_ADDR, OG_PB_IMGBASE_LO_OLD, OG_PB_IMGBASE_LO_NEW},
      {OG_PB_IMGBASE_HI_ADDR, OG_PB_IMGBASE_HI_OLD, OG_PB_IMGBASE_HI_NEW},
  };
  struct patch p[2];
  char b[120];
  int i, n = 0, rc = -1, rc_res;

  if (og_pbmem_applied)
    return;
  memset(p, 0, sizeof(p));
  for (i = 0; i < 2; i++) {
    if (*(volatile uint32_t *)(uintptr_t)w[i][0] != w[i][1]) {
      snprintf(b, sizeof(b), "pbmem: stock mismatch @0x%08X=0x%08X\n",
               (unsigned)w[i][0],
               (unsigned)*(volatile uint32_t *)(uintptr_t)w[i][0]);
      ogate_log(b);
      return;
    }
    p[n].addr = (uint8_t *)(uintptr_t)w[i][0];
    p[n].old_value = w[i][1];
    p[n].new_value = w[i][2];
    p[n].size = 4;
    p[n].is_instruction = 1;
    p[n].keep_rom_memtype = 1;
    p[n++].description = "ogate playback picture memory";
  }
  rc_res = mmu_reserve_pages_for_patches(p, (uint32_t)n);
  if (rc_res == 0)
    rc = apply_patches(p, (uint32_t)n);
  snprintf(b, sizeof(b), "pbmem apply rc_res=%d rc=%d now=0x%08X 0x%08X\n",
           rc_res, rc, (unsigned)*(volatile uint32_t *)(uintptr_t)w[0][0],
           (unsigned)*(volatile uint32_t *)(uintptr_t)w[1][0]);
  ogate_log(b);
  if (rc == E_PATCH_OK)
    og_pbmem_applied = 1;
}

void ogate_playback_remove(void) {
  if (og_pbidx_applied) {
    ogate_unpatch((uintptr_t)OG_PB_SIZEIDX_ADDR);
    ogate_unpatch((uintptr_t)OG_PB_COMPATI_OK_ADDR);
    ogate_unpatch((uintptr_t)OG_PB_SZIDX2_ADDR);
    og_pbidx_applied = 0;
    ogate_log("playback: size check back to stock\n");
  }
  if (og_pbmem_applied) {
    ogate_unpatch((uintptr_t)OG_PB_IMGBASE_LO_ADDR);
    ogate_unpatch((uintptr_t)OG_PB_IMGBASE_HI_ADDR);
    og_pbmem_applied = 0;
    ogate_log("playback: picture memory back to stock\n");
  }
}

/* Canon's player needs these patches for a 3840x2560 clip even when no preset is
 * on, else such a clip fails its size check after every start of the camera. One
 * try per setting, so that a refused patch is not repeated every second. */
void ogate_playback_sync(void) {
  static int done = -1;
  /* not ogate_safe_point(): that is never true while RAW video is switched on */
  if (done == og_playback || RECORDING || (is_movie_mode() && lv))
    return;
  done = og_playback;
  if (og_playback) {
    ogate_sizeindex_apply(0, 0);
    ogate_pbmem_apply();
  } else if (!og_encsz_applied) {
    ogate_playback_remove();
  }
}

/* ---- M5: encoder size classifier (round 130) -------------------------
 * 0xE05ADA50 maps an encoder width to the matching height:
 *   cmp #1920 ; mov r1,#1080 ; ... lsls r1,#1 (=2160) ; cmp #3840 -> 0xE05ADABC
 * and the 3840 branch is:
 *   e05adabc 428e      cmp  r6, r1        ; r6 = height, r1 = 2160
 *   e05adabe d10e      bne  0xe05adade    ; <-- anything but 2160 is REJECTED
 *   e05adac0 2003      movs r0, #3       ; size index 3 (UHD)
 * R6's equivalent (0xE03B85AC, stock 0x2703D10D {bne,movs r7,#3}) was patched
 * the same way. Turning `bne` into `nop` makes 3840 x ANY height take index 3,
 * which is what a 3840x2560 open gate clip needs.
 */

int og_enccls_applied;

void ogate_encsize_apply(void *priv, int delta) {
  struct patch p;
  char b[200];
  int rc, rc_res;
  uint32_t h = *(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR;

  (void)priv;
  (void)delta;
  if (og_enccls_applied) {
    NotifyBox(2500, "OG: enc class already patched");
    return;
  }
  ogate_mode_line();

  if (h != OG_ENC_CLASS_OLD) {
    snprintf(b, sizeof(b), "enccls: @0x%08X is 0x%08X not 0x%08X - refused\n",
             OG_ENC_CLASS_ADDR, (unsigned)h, (unsigned)OG_ENC_CLASS_OLD);
    ogate_log(b);
    NotifyBox(4000, "OG enccls: word not stock");
    return;
  }
  memset(&p, 0, sizeof(p));
  p.addr = (uint8_t *)(uintptr_t)OG_ENC_CLASS_ADDR;
  p.old_value = OG_ENC_CLASS_OLD;
  p.new_value = OG_ENC_CLASS_NEW;
  p.size = 4;
  p.is_instruction = 1;
  p.keep_rom_memtype = 1;
  p.description = "ogate encoder size class 3840 x any";

  rc_res = mmu_reserve_pages_for_patches(&p, 1);
  rc = apply_patches(&p, 1);
  snprintf(b, sizeof(b), "enccls apply rc_res=%d rc=%d now=0x%08X\n", rc_res,
           rc, (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_enccls_applied = 1;
    NotifyBox(4000, "OG enccls: 3840 x any -> UHD");
  } else {
    NotifyBox(3500, "OG enccls failed rc=0x%x", (unsigned)rc);
  }
}

/* ---- R1/MS: OutImageSize height (round 146) ----------------------------
 * 0xE1F64724 is Canon's per-mode OutImageSize table, 16-byte records {W,H,0,0},
 * indexed by COL[mode] (table 0xE138DFE4). Proven in round 144: the reader at
 * 0xE03900AC logs "OutImageSize[%d:%d:%d]" and defaults to movw r1,#6192 /
 * movw r0,#4120 - i.e. 4120 IS the full-sensor output height (4000 image + OB).
 *
 *   col  6 (mode 55/56) : rec 0xE1F64784  W=6192  H=3496  (16:9 readout)
 *   col 13 (mode 54)    : rec 0xE1F647F4  W=6192  H=3496  (16:9 readout)
 *   col 12 (mode 58)    : rec 0xE1F647E4  W=6192  H=4120  (full height, stock
 * ref)
 *
 * Raising H to 4120 is the smallest possible Open Gate lever: two data words,
 * no code and no mode->col table touched. Stock-checked and revertible.
 */

int og_imgh_applied;

void ogate_imgsize_apply(void *priv, int delta) {
  struct patch p[2];
  char b[220];
  uint32_t h6, h13;
  int rc, rc_res, n = 0;

  (void)priv;
  (void)delta;
  if (og_imgh_applied) {
    NotifyBox(2500, "OG: image size already patched");
    return;
  }
  ogate_mode_line();

  h6 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
  h13 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
  snprintf(b, sizeof(b),
           "imgsize stock: col6=0x%08X col13=0x%08X (want 0x%08X)\n",
           (unsigned)h6, (unsigned)h13, (unsigned)OG_IMGH_STOCK);
  ogate_log(b);

  memset(p, 0, sizeof(p));
  if (h6 == OG_IMGH_STOCK) {
    p[n].addr = (uint8_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
    p[n].old_value = OG_IMGH_STOCK;
    p[n].new_value = OG_IMGH_FULL;
    p[n].size = 4;
    p[n].is_instruction = 0;
    p[n].keep_rom_memtype = 1;
    p[n].description = "ogate OutImageSize col6 full height";
    n++;
  }
  if (h13 == OG_IMGH_STOCK) {
    p[n].addr = (uint8_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
    p[n].old_value = OG_IMGH_STOCK;
    p[n].new_value = OG_IMGH_FULL;
    p[n].size = 4;
    p[n].is_instruction = 0;
    p[n].keep_rom_memtype = 1;
    p[n].description = "ogate OutImageSize col13 full height";
    n++;
  }
  if (n == 0) {
    ogate_log("imgsize: no word was stock - refused\n");
    NotifyBox(4000, "OG imgsize: words not stock");
    return;
  }

  rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
  rc = apply_patches(p, (unsigned)n);
  snprintf(b, sizeof(b),
           "imgsize apply n=%d rc_res=%d rc=%d now: 0x%08X 0x%08X\n", n, rc_res,
           rc, (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_imgh_applied = 1;
    NotifyBox(4000, "OG imgsize: %d word(s) -> %d", n, (int)OG_IMGH_FULL);
  } else {
    NotifyBox(3500, "OG imgsize failed rc=0x%x", (unsigned)rc);
  }
}

/* ---- R149/R150: sensor readout window (round 151) ---------------------
 * 0xE1034920 is Canon's per-mode sensor readout window table, 64-byte blocks.
 * Each of the three words at +0x30/+0x34/+0x38 decodes as {u16 W, u16 H}
 * (verified over 16 blocks: every one yields a sane aspect ratio, W<=6000,
 * H<=4000). Block 2 (0xE10349A0) is the 16:9 movie window and block 0 is the
 * full 3:2 window with the SAME width:
 *
 *   blk0 @0xE1034920: w1=(5832,4000) w2=(5400,4000)   <- 3:2 full, already
 * exists blk2 @0xE10349A0: w1=(5832,3368) w2=(5400,3368)   <- 16:9 movie
 *
 * Everything else in blk0 and blk2 is identical, so raising blk2's two heights
 * from 3368 to 4000 turns the movie window into the full 3:2 window. Width is
 * untouched. Stock-checked, revertible, RAM-only (no flash write).
 */

int og_senwin_applied;
/* Set once the live RAM values are managed (patch #9/#10); drives the 1 Hz
 * re-apply. */
int og_live_armed;

#ifdef OGATE_DIAG
void ogate_senwin_apply(void *priv, int delta) {
  struct patch p[2];
  char b[220];
  uint32_t w1, w2;
  int rc, rc_res, n = 0;

  (void)priv;
  (void)delta;
  if (og_senwin_applied) {
    NotifyBox(2500, "OG: sensor window already patched");
    return;
  }
  ogate_mode_line();

  w1 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
  w2 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
  snprintf(b, sizeof(b),
           "senwin stock: w1=0x%08X w2=0x%08X (want 0x%08X/0x%08X)\n",
           (unsigned)w1, (unsigned)w2, (unsigned)OG_SENWIN_W1_OLD,
           (unsigned)OG_SENWIN_W2_OLD);
  ogate_log(b);

  memset(p, 0, sizeof(p));
  if (w1 == OG_SENWIN_W1_OLD) {
    p[n].addr = (uint8_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
    p[n].old_value = OG_SENWIN_W1_OLD;
    p[n].new_value = OG_SENWIN_W1_NEW;
    p[n].size = 4;
    p[n].keep_rom_memtype = 1;
    p[n].description = "ogate sensor window w1 3368->4000";
    n++;
  }
  if (w2 == OG_SENWIN_W2_OLD) {
    p[n].addr = (uint8_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
    p[n].old_value = OG_SENWIN_W2_OLD;
    p[n].new_value = OG_SENWIN_W2_NEW;
    p[n].size = 4;
    p[n].keep_rom_memtype = 1;
    p[n].description = "ogate sensor window w2 3368->4000";
    n++;
  }
  if (n == 0) {
    ogate_log("senwin: no word was stock - refused\n");
    NotifyBox(4000, "OG senwin: words not stock");
    return;
  }

  rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
  rc = apply_patches(p, (unsigned)n);
  snprintf(b, sizeof(b),
           "senwin apply n=%d rc_res=%d rc=%d now: 0x%08X 0x%08X\n", n, rc_res,
           rc, (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_senwin_applied = 1;
    NotifyBox(4000, "OG senwin: %d word(s) -> 4000 rows", n);
  } else {
    NotifyBox(3500, "OG senwin failed rc=0x%x", (unsigned)rc);
  }
}
#endif

#ifdef OGATE_DIAG
void ogate_apply(void *priv, int delta) {
  struct patch p;
  char b[256];
  int before, after, rc, rc_res;
  uint32_t enc = ogate_encode_movw(4u, (uint32_t)og_value);
  (void)priv;
  (void)delta;

  if (og_applied) {
    NotifyBox(2500, "OG: already applied (reboot to clear)");
    return;
  }
  if (enc == 0 || (enc & 0xFFFF) != (0xF240u | (((og_value >> 11) & 1) << 10) |
                                     ((og_value >> 12) & 0xF))) {
    NotifyBox(3000, "OG: value 0x%x not encodable", og_value);
    return;
  }

  ogate_mode_line();
  before = ogate_vsize(2, 6);

  memset(&p, 0, sizeof(p));
  p.addr = (uint8_t *)(uintptr_t)OG_INSN_ADDR;
  p.old_value = OG_INSN_OLD;
  p.new_value = enc;
  p.size = 4;
  p.is_instruction = 1;
  p.keep_rom_memtype = 1;
  p.description = "ogate vsize constant";

  rc_res = mmu_reserve_pages_for_patches(&p, 1);
  rc = apply_patches(&p, 1);
  after = ogate_vsize(2, 6);

  snprintf(b, sizeof(b),
           "apply rc_res=%d rc=%d old_insn=0x%08X new_insn=0x%08X target=%d "
           "vsize %d -> %d irqoff=%dus\n",
           rc_res, rc, (unsigned)OG_INSN_OLD, (unsigned)enc, og_value, before,
           after, (int)mmu_patch_max_irqoff_us);
  ogate_log(b);

  if (rc == E_PATCH_OK) {
    og_applied = 1;
    snprintf(ogate_msg, sizeof(ogate_msg), "on (%d -> %d)", before, after);
    NotifyBox(4000, "OG vsize: %d -> %d\n(reboot to clear)", before, after);
  } else {
    snprintf(ogate_msg, sizeof(ogate_msg), "fail rc=%d", rc);
    NotifyBox(3500, "OG patch failed rc=0x%x", (unsigned)rc);
  }
}
#endif

/* ------------------------------------------------------------------ *
 * Second, independent experiment: the movie recording-size table.
 *
 * 0xE1F80BAC holds 41 records of 20 bytes  {width, height, code, idx, idx}.
 * Records 7..13 are the 3840x2160 (4K UHD) family; records 0..6 are 4096x2160.
 * This rewrites the HEIGHT of the 3840x2160 records so one hardware run can
 * answer "does the encoder read its frame height from this table?". The table
 * is inside page 0xE1F80000, already in the MMU remap set.
 * ------------------------------------------------------------------ */
/* R171: the four scaler records that map 6000 wide -> 3840 wide.
 * Shape: { outW, inW, outH, inH-1 } = { 3840, 6000, 2160, 3374 }.
 * 6000 x 3375 -> 3840 x 2160. No static pointer exists to them (the cluster is
 * reached through a dynamic base), so they are REPORTED ONLY until a hardware
 * run proves they are the live source. */

/* A patch that can't be removed stays in the ROM copy: count it, so that the
 * revert doesn't claim to be complete. */
int og_unpatch_failed;

void ogate_unpatch(uintptr_t addr) {
  char b[80];
  int rc = unpatch_memory(addr);

  if (rc == E_UNPATCH_OK)
    return;
  og_unpatch_failed++;
  snprintf(b, sizeof(b), "unpatch @0x%08X FAILED rc=0x%x\n", (unsigned)addr,
           (unsigned)rc);
  ogate_log(b);
}


uint32_t og_tbl_paddrs[OG_TBL_COUNT];
int og_tbl_np;
int og_tbl_applied;

void ogate_table_apply(void *priv, int delta) {
  struct og_ae_cell cells[OG_TBL_COUNT];
  char b[256];
  int i, rc, rc_res = 0, row_count = 0;
  (void)priv;
  (void)delta;

  if (og_tbl_applied) {
    NotifyBox(2500, "OG: table already patched");
    return;
  }

  ogate_mode_line();
  /* The menu clamps og_th to 480..4320, but a hand-written OGATE.CFG (or a file
   * from an older build) is not clamped: writing an absurd height into the
   * 3840x2160 records would corrupt the size table. Clamp before use. */
  if (og_th < 480 || og_th > 4320) {
    int clamped = og_th < 480 ? 480 : 4320;
    snprintf(b, sizeof(b),
             "table: ogate.th=%d out of 480..4320, clamped to %d\n", og_th,
             clamped);
    ogate_log(b);
    og_th = clamped;
  }
  memset(cells, 0, sizeof(cells));
  /* A hardware run left ogate.rec = 0 in ML/SETTINGS/ogate.cfg, which aborted
   * the whole 4K table patch ("out of range 7..13") even though the user asked
   * for all seven records. Anything outside the record window now means "all".
   */
  if (og_rec != -1 && (og_rec < (int)OG_TBL_FIRST ||
                       og_rec >= (int)(OG_TBL_FIRST + OG_TBL_COUNT))) {
    ogate_log("table: ogate.rec outside 7..13, treating as all (-1)\n");
    og_rec = -1;
  }
  for (i = 0; i < OG_TBL_COUNT; i++) {
    uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
    if (og_rec != -1 && (int)(OG_TBL_FIRST + i) != og_rec) {
      snprintf(b, sizeof(b), "table: skip rec[%d] (ogate.rec=%d)\n",
               OG_TBL_FIRST + i, og_rec);
      ogate_log(b);
      continue;
    }
    uint32_t h = *(volatile uint32_t *)(rec + 4);
    /* Never write a record whose height is not the stock 2160: a second
     * apply, a different firmware or a half-reverted table must not be
     * silently overwritten. Refuse the whole batch instead. */
    if (h != 2160u || *(volatile uint32_t *)(rec + 0) != 3840u) {
      snprintf(
          b, sizeof(b),
          "table: rec[%d] @0x%08X is %d x %d, expected 3840 x 2160 - refused\n",
          OG_TBL_FIRST + i, (unsigned)rec, (int)*(volatile uint32_t *)(rec + 0),
          (int)h);
      ogate_log(b);
      NotifyBox(4000, "OG table: record %d not stock", OG_TBL_FIRST + i);
      return;
    }
    cells[row_count].addr = rec + 4u;
    cells[row_count].stock = h;
    cells[row_count].val = (uint32_t)og_th;
    row_count++;
    snprintf(b, sizeof(b), "  rec[%d] @0x%08X: %d -> %d\n", OG_TBL_FIRST + i,
             (unsigned)(rec + 4), (int)h, og_th);
    ogate_log(b);
  }

  if (row_count == 0) {
    ogate_log("table: nothing selected\n");
    return;
  }
  rc = ogate_apply_cells(cells, row_count, "ogate 4K table height",
                         og_tbl_paddrs, &og_tbl_np, &rc_res, 0);

  snprintf(b, sizeof(b),
           "table apply rc_res=%d rc=%d count=%d target=%d rec=%d\n", rc_res,
           rc, row_count, og_th, og_rec);
  ogate_log(b);

  if (rc == E_PATCH_OK) {
    og_tbl_applied = 1;
    NotifyBox(4000, "OG table: %d rec -> %d\n(reboot to clear)", row_count,
              og_th);
  } else {
    NotifyBox(3500, "OG table patch failed rc=0x%x", (unsigned)rc);
  }
}

#ifdef OGATE_DIAG
void ogate_table_report(void *priv, int delta) {
  char b[256];
  int i;
  (void)priv;
  (void)delta;
  ogate_mode_line();
  ogate_log("table report:\n");
  for (i = 0; i < 8; i++) {
    uint32_t rec = OG_TBL_BASE + (uint32_t)i * OG_TBL_STRIDE;
    snprintf(b, sizeof(b), "  rec[%d] %d x %d\n", i,
             (int)*(volatile uint32_t *)(rec + 0),
             (int)*(volatile uint32_t *)(rec + 4));
    ogate_log(b);
  }
  NotifyBox(3000, "OG table logged");
}
#endif

#ifdef OGATE_DIAG
void ogate_report(void *priv, int delta) {
  static const int modes[6] = {0, 2, 3, 5, 6, 7};
  char b[256];
  int mi;
  (void)priv;
  (void)delta;

  ogate_mode_line();
  snprintf(b, sizeof(b), "report applied=%d irqoff=%dus\n", og_applied,
           (int)mmu_patch_max_irqoff_us);
  ogate_log(b);
  for (mi = 0; mi < 6; mi++) {
    int a = ogate_vsize(modes[mi], 6);
    int t = ogate_ceil_div(200000, a);
    snprintf(b, sizeof(b), "  mode %d subarg 6: A=%d  ceil(200000/A)=%d\n",
             modes[mi], a, t);
    ogate_log(b);
  }
  NotifyBox(4500, "m2s6 A=%d X=%d", ogate_vsize(2, 6),
            ogate_ceil_div(200000, ogate_vsize(2, 6)));
}
#endif

void ogate_table_apply(void *priv, int delta);
void ogate_enclevel_apply(void *priv, int delta);
void ogate_encsize2_apply(void *priv, int delta);
void ogate_orcaparam_apply(void *priv, int delta);
void ogate_devpath_apply(void *priv, int delta);
void ogate_orcactrl_apply(void *priv, int delta);
extern int GetFreeMemForAllocateMemory(void); /* src/mem.c */
void ogate_live_apply(void *priv, int delta);
void ogate_encsize_live_apply(void *priv, int delta);
/* ML patch bookkeeping (src/patch.c / patch.h): MAX_PATCHES is 96 on this
 * non-LOW_MEM build (CRASH logs show pch=67/96), and apply_patches() refuses the
 * WHOLE batch with E_PATCH_TOO_MANY_PATCHES once the table is full. Report it in the verify log so the budget is visible on
 * camera. */
extern int num_patches;

/* ML allows MAX_PATCHES = 32 total. The five mandatory groups already use 13
 * slots (1 + 1 + 7 + 2 + 2), so this optional group may add at most 19.
 * Only the 4K-style records (MAX_KBPS == 120000) are touched: 15 of them, so
 * 13 + 15 = 28 fits. Patching all 22 level-51/52 records returned
 * E_PATCH_TOO_MANY_PATCHES (4) when combined with the other groups. */

int og_lvl_applied;
uint32_t og_enclevel_paddrs[OG_ENC_N];
int og_enclevel_np;
int og_shditg_skipped;
int og_cshd_skipped;
int og_scaler_applied;
/* Set when ogate_scaler_apply() really patched the inH-1 word, so revert() does
 * not depend on the CURRENT value of ogate.inh. */
int og_scaler_inh_patched;
int og_encpool_applied;
uint8_t *og_dev_copy;
uint8_t *og_md_copy;

/* Patch #7 (Dot 2 — R6 OG_DEV_* full 2-pipe band/pyramid/DMA/scaler RAM copy):
 * Engine::PprchMvDevelop.c (0xE22C3E80, 32 x 0x57C, rec[19]=0xE22CA6B4) and
 * Engine::PprchMvDevelopMultDirect.c (0xE22D9D50, copy from -0x20 header at
 * 0xE22D9D30, md[0]=0xE22D9D60). Only 2 ROM literal patches (0xE021370C and
 * 0xE02138A8), saving 6 MAX_PATCHES slots vs patching 8 ROM words individually.
 */


uint32_t ogate_gcd(uint32_t a, uint32_t b) {
  while (b != 0u) {
    uint32_t t = a % b;
    a = b;
    b = t;
  }
  return a ? a : 1u;
}

static int og_cell32(uint8_t *base, uint32_t off, uint32_t val, int write) {
  uint32_t *p = (uint32_t *)(void *)(base + off);
  if (write) {
    *p = val;
    return 0;
  }
  return (*p == val) ? 0 : -1;
}

/* Self-checking 73-field vertical develop rule for PprchMvDevelop rec[19]. */
static int og_dev_apply_v(uint8_t *rec, uint32_t b0, uint32_t b1, uint32_t outH,
                          int write) {
  uint32_t inH = b0 + b1;
  uint32_t p1_0 = b0 / 8u + 4u;
  uint32_t p1_1 = (b1 + 36u) / 8u;
  uint32_t p2_0 = (p1_0 + 4u) / 2u;
  uint32_t p2_1 = (p1_1 + 4u) / 2u;
  uint32_t l3 = inH / 256u;
  uint32_t v488 = (b0 / 128u) * 16u - 1u;
  uint32_t v4E0 = p2_0 - 8u;
  uint32_t v4D0 = v4E0 & ~15u;
  uint32_t ob0 = ((2u * b0 - 1u) * outH + inH) / (2u * inH);
  uint32_t ob1 = outH - ob0;
  uint32_t v52C = inH - outH;
  uint32_t v54C = inH / outH;
  uint32_t v550 = 2u * v52C;
  int32_t P =
      (int32_t)((2u * ob0 + 1u) * inH) - (int32_t)((2u * b0 + 1u) * outH);
  int32_t den = (int32_t)(2u * outH);
  int32_t q = (P >= 0) ? (P / den) : -(((-P) + den - 1) / den);
  int32_t r = P - q * den;
  uint32_t v534 = (uint32_t)(3 + q);
  uint32_t v538 = (uint32_t)r;
  uint32_t v554 = ((1u << 27) + outH / 2u) / outH;
  uint32_t lo4fc = *(const uint32_t *)(const void *)(rec + 0x4FCu) & 0xFFFFu;
  struct {
    uint32_t off;
    uint32_t val;
  } rules[73] = {
      {0x04Cu, b0},
      {0x050u, b1},
      {0x0BCu, (uint32_t)(-(int32_t)(1502u * p1_0 + 22u))},
      {0x0C4u, (uint32_t)(-(int32_t)(1502u * p1_1 + 22u))},
      {0x0D8u, p1_0},
      {0x0E0u, p1_1},
      {0x0F8u, (uint32_t)(-(int32_t)(752u * p2_0 + 20u))},
      {0x100u, (uint32_t)(-(int32_t)(752u * p2_1 + 20u))},
      {0x114u, p2_0},
      {0x11Cu, p2_1},
      {0x134u, (uint32_t)(-(int32_t)(48u * (l3 + 1u)))},
      {0x13Cu, (uint32_t)(-(int32_t)(48u * (l3 + 1u)))},
      {0x140u, (uint32_t)(-(int32_t)(48u * (l3 + 1u)))},
      {0x150u, l3},
      {0x158u, l3},
      {0x170u, b0 + 23u},
      {0x178u, b1 + 23u},
      {0x198u, b0 + 23u},
      {0x1A0u, b1 + 23u},
      {0x1C8u, b0 + 22u},
      {0x1D8u, b1 + 24u},
      {0x1E8u, b0 + 21u},
      {0x1F0u, b1 + 21u},
      {0x208u, b0 + 21u},
      {0x210u, b1 + 21u},
      {0x238u, b0 + 21u},
      {0x248u, b1 + 21u},
      {0x258u, p1_0},
      {0x260u, p1_1},
      {0x290u, p1_0},
      {0x298u, p1_1},
      {0x2B0u, p1_0},
      {0x2B8u, p1_1},
      {0x2D0u, p1_0 * 8u + 7u},
      {0x2D8u, p1_1 * 8u + 7u},
      {0x300u, b0 + 35u},
      {0x310u, b1 + 51u},
      {0x32Cu, p1_0},
      {0x334u, p1_1},
      {0x35Cu, p1_0},
      {0x36Cu, p1_1},
      {0x37Cu, p2_0},
      {0x384u, p2_1},
      {0x39Cu, p2_0},
      {0x3A4u, p2_1},
      {0x3BCu, p2_0 * 2u + 1u},
      {0x3C4u, p2_1 * 2u + 1u},
      {0x3ECu, p1_0 + 4u},
      {0x3FCu, p1_1 + 8u},
      {0x418u, p2_0},
      {0x420u, p2_1},
      {0x448u, p2_0},
      {0x458u, p2_1},
      {0x468u, l3},
      {0x470u, l3},
      {0x488u, v488},
      {0x490u, v488},
      {0x4B8u, p2_0 + 8u},
      {0x4C8u, p2_1 + 8u},
      {0x4D0u, v4D0},
      {0x4E0u, v4E0},
      {0x4F0u, outH},
      {0x4F4u, inH},
      {0x4FCu, (ob0 << 16) | lo4fc},
      {0x500u, ob1},
      {0x52Cu, v52C},
      {0x534u, v534},
      {0x538u, v538},
      {0x54Cu, v54C},
      {0x550u, v550},
      {0x554u, v554},
      {0x560u, outH},
      {0x564u, inH},
  };
  int i;
  for (i = 0; i < 73; i++)
    if (og_cell32(rec, rules[i].off, rules[i].val, write) != 0)
      return -1 - i;
  return 0;
}

/* Self-checking 63-field vertical develop rule for PprchMvDevelopMultDirect
 * md[0]. */
static int og_md_apply_v(uint8_t *md, uint32_t inH, uint32_t outH, int write) {
  uint32_t p1 = (inH + 7u) / 8u;
  uint32_t p2 = (inH + 15u) / 16u;
  uint32_t l3 = inH / 256u;
  uint32_t v52C = ((p2 + 15u) / 16u) * 16u - 1u;
  uint32_t v554 = ((1u << 27) + outH / 2u) / outH;
  struct {
    uint32_t off;
    uint32_t val;
  } rules[63] = {
      {0x03Cu, inH},        {0x0C8u, p1},
      {0x104u, p2},         {0x140u, l3},
      {0x17Cu, p1},         {0x1B8u, p2},
      {0x1F4u, l3},         {0x214u, inH + 5u},
      {0x23Cu, inH + 5u},   {0x274u, inH + 6u},
      {0x28Cu, inH + 5u},   {0x2ACu, inH + 5u},
      {0x2E4u, inH + 5u},   {0x2FCu, p1},
      {0x334u, p1},         {0x354u, p1},
      {0x374u, inH + 9u},   {0x3ACu, inH + 19u},
      {0x3D0u, p1},         {0x408u, p1},
      {0x420u, p2},         {0x440u, p2},
      {0x460u, p1 + 1u},    {0x498u, p1 + 4u},
      {0x4BCu, p2},         {0x4F4u, p2},
      {0x50Cu, l3},         {0x52Cu, v52C},
      {0x564u, p2 + 8u},    {0x598u, inH + 5u},
      {0x5C0u, inH + 5u},   {0x5F8u, inH + 6u},
      {0x610u, inH + 5u},   {0x630u, inH + 5u},
      {0x668u, inH + 5u},   {0x680u, p1},
      {0x6B8u, p1},         {0x6D8u, p1},
      {0x6F8u, inH + 9u},   {0x730u, inH + 19u},
      {0x754u, p1},         {0x78Cu, p1},
      {0x7A4u, p2},         {0x7C4u, p2},
      {0x7E4u, p1 + 1u},    {0x81Cu, p1 + 4u},
      {0x840u, p2},         {0x878u, p2},
      {0x890u, l3},         {0x8B0u, v52C},
      {0x8E8u, p2 + 12u},   {0x910u, outH},
      {0x914u, inH},        {0x920u, outH},
      {0x958u, inH - outH}, {0x970u, 2u * (inH - outH)},
      {0x974u, v554},       {0x980u, outH},
      {0x9B8u, inH - outH}, {0x9D0u, 2u * (inH - outH)},
      {0x9D4u, v554},       {0x9E0u, outH},
      {0x9E4u, inH},
  };
  int i;
  for (i = 0; i < 63; i++)
    if (og_cell32(md, rules[i].off, rules[i].val, write) != 0)
      return -1 - i;
  return 0;
}

static void og_dev_edit_copies(uint8_t *rec19, uint8_t *md0, uint32_t th,
                               int full_32) {
  if (full_32) {
    /* Also update rec[20] (Digital IS Standard: 4264x2400 -> 4264x2844, 0 ROM
     * slots). */
    uint8_t *rec20 = rec19 + OG_DEV_STRIDE;
    uint32_t dis_h = ((th * 10u + 4u) / 9u) & ~1u;
    og_dev_apply_v(rec19, 2176u, 1824u, th, 1);
    *(uint32_t *)(void *)(rec20 + 0x528u) = 0u;
    og_dev_apply_v(rec20, 2176u, 1824u, dis_h, 1);
    og_md_apply_v(md0, 4000u, th, 1);
  } else {
    og_dev_apply_v(rec19, 1840u, 1534u, th, 1);
    og_md_apply_v(md0, 3374u, th, 1);
  }
}

void ogate_scaler_apply(void *priv, int delta) {
  struct patch p[2];
  char b[220];
  int rc, rc_res, rc_dev, rc_md;
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint32_t target_inh = 3374u;
  int full_32 = 0, patch_inh = 0;
  uint8_t *rec19, *md0;
  uint32_t dev_dst, md_lit_dst;

  (void)priv;
  (void)delta;
  if (og_scaler_applied) {
    NotifyBox(2500, "OG: scaler already patched");
    return;
  }
  ogate_mode_line();
  if (th >= 2160u && og_inh != 0) {
    target_inh = 4000u;
    full_32 = 1;
    patch_inh = 1;
  }

  if (*(volatile uint32_t *)(uintptr_t)OG_DEV_LIT != OG_DEV_BASE ||
      *(volatile uint32_t *)(uintptr_t)OG_MD_LIT != OG_MD_LIT_STOCK) {
    ogate_log("scaler: literal @0xE021370C/38A8 not stock\n");
    NotifyBox(3000, "OG scaler: literal mismatch");
    return;
  }

  if (!og_dev_copy)
    og_dev_copy = malloc(OG_DEV_SIZE);
  if (!og_md_copy)
    og_md_copy = malloc(OG_MD_SIZE);
  if (!og_dev_copy || !og_md_copy) {
    ogate_log("scaler: malloc failed\n");
    NotifyBox(3000, "OG scaler: malloc failed");
    return;
  }
  memcpy(og_dev_copy, (const void *)(uintptr_t)OG_DEV_BASE, OG_DEV_SIZE);
  memcpy(og_md_copy, (const void *)(uintptr_t)OG_MD_COPY_BASE, OG_MD_SIZE);

  rec19 = og_dev_copy + OG_DEV_REC_IDX * OG_DEV_STRIDE;
  md0 = og_md_copy + OG_MD_REC0_OFF;
  rc_dev = og_dev_apply_v(rec19, 1840u, 1534u, 2160u, 0);
  rc_md = og_md_apply_v(md0, 3374u, 2160u, 0);
  if (rc_dev != 0 || rc_md != 0) {
    snprintf(b, sizeof(b), "scaler: stock rule mismatch dev=%d md=%d\n", rc_dev,
             rc_md);
    ogate_log(b);
    NotifyBox(3000, "OG scaler: rule mismatch");
    return;
  }

  og_dev_edit_copies(rec19, md0, th, full_32);
  dev_dst = (uint32_t)(uintptr_t)og_dev_copy;
  md_lit_dst = (uint32_t)(uintptr_t)(og_md_copy + OG_MD_LIT_OFF);
  ogate_clean_ram_range(dev_dst, OG_DEV_SIZE);
  ogate_clean_ram_range((uint32_t)(uintptr_t)og_md_copy, OG_MD_SIZE);

  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)OG_DEV_LIT;
  p[0].old_value = OG_DEV_BASE;
  p[0].new_value = dev_dst;
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate PprchMvDevelop table";

  p[1].addr = (uint8_t *)(uintptr_t)OG_MD_LIT;
  p[1].old_value = OG_MD_LIT_STOCK;
  p[1].new_value = md_lit_dst;
  p[1].size = 4;
  p[1].keep_rom_memtype = 1;
  p[1].description = "ogate PprchMvDevelopMultDirect table";

  rc_res = mmu_reserve_pages_for_patches(p, 2u);
  rc = apply_patches(p, 2u);
  snprintf(b, sizeof(b),
           "scaler apply dev=0x%08X md=0x%08X th=%d inh=%d full32=%d rc_res=%d "
           "rc=%d\n",
           (unsigned)dev_dst, (unsigned)md_lit_dst, (int)th, (int)target_inh,
           full_32, rc_res, rc);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_scaler_applied = 1;
    og_scaler_inh_patched = patch_inh;
    NotifyBox(3500, "OG MvDev: %d -> %d (2 slots)", (int)target_inh, (int)th);
  } else {
    NotifyBox(3500, "OG scaler failed rc=0x%x", (unsigned)rc);
  }
}

/* Upgrade MvDevelop + MultDirect RAM copies to full 3:2 (4000 rows, b0=2176,
 * b1=1824) when Sensor 3:2 activates after Open Gate stage 1 (uses 0 extra
 * patch slots). */
void ogate_scaler_upgrade_inh(void) {
  char b[160];
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint8_t *rec19, *md0;

  if (!og_scaler_applied || og_scaler_inh_patched || th < 2160u)
    return;
  if (!og_dev_copy || !og_md_copy)
    return;
  rec19 = og_dev_copy + OG_DEV_REC_IDX * OG_DEV_STRIDE;
  md0 = og_md_copy + OG_MD_REC0_OFF;
  memcpy(
      rec19,
      (const void *)(uintptr_t)(OG_DEV_BASE + OG_DEV_REC_IDX * OG_DEV_STRIDE),
      OG_DEV_STRIDE);
  memcpy(md0, (const void *)(uintptr_t)(OG_MD_COPY_BASE + OG_MD_REC0_OFF),
         0x9FCu);
  og_dev_edit_copies(rec19, md0, th, 1);
  ogate_clean_ram_range((uint32_t)(uintptr_t)rec19, OG_DEV_STRIDE);
  ogate_clean_ram_range((uint32_t)(uintptr_t)md0, 0x9FCu);
  og_scaler_inh_patched = 1;
  ogate_postdev_refresh_ratio(th, 4000u);
  snprintf(b, sizeof(b),
           "scaler upgrade 3:2 RAM b=(2176,1824) inH=4000 outH=%d\n", (int)th);
  ogate_log(b);
}

/* Patch #6 (experimental): raise low encoder levels to ogate.lvl.
 * Only records whose LEVEL is 51 or 52 are touched; 61/62 are left alone.
 *
 * R6 completeness fix (round 52): the original filter also required
 * MAXKBPS == 120000, which silently skipped the 4K rows at 230000 (IPB high)
 * and 60000 (IPB Light) - 7 of the 22 low-level rows. R6's og_enc_words bumps
 * EVERY 4K row to level 6.1 (IPB, IPB Light and 24p alike, because the limit
 * being fixed is MaxFS = 38,400 macroblocks, not the bitrate). Keeping the
 * bitrate filter would leave those variants unable to record 3840x2560. */
void ogate_enclevel_apply(void *priv, int delta) {
  struct patch p[OG_ENC_N];
  char b[200];
  int i, n = 0, rc, rc_res, target;

  (void)priv;
  (void)delta;
  if (og_lvl_applied) {
    NotifyBox(2500, "OG: level already bumped");
    return;
  }
  if (og_encpool_applied) {
    /* The presets always apply encpool first, and EVERY encoder row that matters for
     * 4K/50p lives outside the 37-row window this loop scans (level words sit at
     * OG_ENC_TBL+20+48k; the HEVC 50p rows are k=139..142), so this pass cannot help
     * them. encpool's HFR group already raises those. Keep the old behaviour and the
     * caller guard at ogate_enable_all() - see analysis/CLAUDE_REVIEW_RECFIX.md. */
    NotifyBox(2500, "OG: encpool already patched levels");
    return;
  }
  if (og_lvl < 51 || og_lvl > 62) {
    NotifyBox(3000, "OG lvl: ogate.lvl=%d out of 51..62", og_lvl);
    return;
  }
  target = og_lvl;
  ogate_mode_line();
  memset(p, 0, sizeof(p));
  for (i = 0; i < (int)OG_ENC_N; i++) {
    uint32_t rec = OG_ENC_TBL + (uint32_t)i * OG_ENC_REC;
    uint32_t lv = *(volatile uint32_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
    if (lv != 51u && lv != 52u)
      continue;
    if ((int)lv >= target)
      continue;
    p[n].addr = (uint8_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
    p[n].old_value = lv;
    p[n].new_value = (uint32_t)target;
    p[n].size = 4;
    p[n].keep_rom_memtype = 1;
    p[n].description = "ogate encoder level bump";
    n++;
  }
  snprintf(b, sizeof(b), "enclevel: target=%d candidates=%d\n", target, n);
  ogate_log(b);
  if (n == 0) {
    ogate_log("enclevel: nothing to change\n");
    NotifyBox(3000, "OG lvl: nothing to bump");
    return;
  }
  rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
  if (rc_res != 0) {
    ogate_log("enclevel: mmu_reserve_pages_for_patches failed\n");
    NotifyBox(3500, "OG lvl: MMU reserve failed");
    return;
  }
  rc = apply_patches(p, (unsigned)n);
  snprintf(b, sizeof(b), "enclevel apply n=%d rc_res=%d rc=%d\n", n, rc_res,
           rc);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    for (i = 0; i < n; i++)
      og_enclevel_paddrs[i] = (uint32_t)(uintptr_t)p[i].addr;
    og_enclevel_np = n;
    og_lvl_applied = 1;
    NotifyBox(4000, "OG lvl: %d rec -> level %d", n, target);
  } else if (rc == E_PATCH_TOO_MANY_PATCHES) {
    ogate_log(
        "enclevel: E_PATCH_TOO_MANY_PATCHES - revert other groups first\n");
    NotifyBox(4000, "OG lvl: too many patches");
  } else {
    NotifyBox(3500, "OG lvl failed rc=0x%x", (unsigned)rc);
  }
}

/* Patch #8 (V3.5, R6 S1+S2+S3+S4+S5+S6 ported 1:1): EncDrvWrapper.c encoder
 * size. Module: Current/MovieDriverWrapper/Prima/EncDrvWrapper.c (string
 * @0xE05CEEF0).
 *
 *   e05cf098  push {r4,r5,r6,lr}
 *   e05cf09a  mov.w r3,#4320
 *   e05cf09e  asrs  r4,r3,#1        ; r4 = 2160
 *   e05cf0a0  asrs  r5,r3,#2        ; r5 = 1080
 *   e05cf0a6  tbb   [pc,r0]         ; table @0xE05CF0AA, 10 bytes
 *   e05cf0c4  mov.w r0,#4096  \  idx3 (DCI 4K)
 *   e05cf0c8  b.n   0xE05CF0CE |  falls through
 *   e05cf0ca  mov.w r0,#3840  /  idx5 (UHD 3840)  <== the R8 4K movie mode
 *   e05cf0ce  str   r0,[r1]         ; width out
 *   e05cf0d0  str   r4,[r2]         ; height out = 2160
 *   e05cf0d2  pop   {r4,r5,r6,pc}
 *
 * V3.2 shipped only S4/S5/S6 and was BROKEN: it overwrote 0xE05CF0CA, which is
 * exactly where the TBB sends index 5, so the UHD path jumped straight into the
 * middle of the new body and never stored the width. R6 solved this with its
 * S1/S2 words (it also rewrote the TBB entry). We do the same:
 *   S1 @0xE05CF0AC  TBB: index5 0x10 -> 0x0D  (both idx3 and idx5 ->
 * 0xE05CF0C4) S2 @0xE05CF0C4  mov.w r0,#4096 -> movw r0,#3840 S4 @0xE05CF0C8
 * b.n + mov.w r0,#3840 -> str r0,[r1] ; movw r0,#<th> (lo) S5 @0xE05CF0CC mov.w
 * r0,#3840 (hi) + str r0,[r1] -> movw<hi> ; str r0,[r2] S6 @0xE05CF0D0  str
 * r4,[r2] ; pop -> pop ; pop (dead) 2560 cannot be a Thumb modified immediate
 * (two non-adjacent bits), hence movw. NOTE: a DCI-4096 request now also
 * returns 3840x<th>; R8 offers no 4096 movie mode, and leaving idx3 on stock
 * code would need 6 more bytes we do not have. */

int og_encsz_applied;
int og_orcap_applied;
int og_devpath_applied;
int og_orcactrl_applied;
int og_sblob_applied;
int og_ae_applied;
int og_canvas_applied;
int og_postdev_applied;
int og_timing_applied;
int og_sapall_applied;
int og_mvraw_applied;
int og_sapio_applied;
int og_obi_applied;
int og_shditg_applied;
int og_cshd_applied;
int og_mnav_applied;
uint8_t *og_post_copy;
uint8_t *og_crop_copy;
uint8_t *og_mvraw_copy;
uint8_t *og_sapio_copy;
uint8_t *og_obi_copy;
uint8_t *og_devpath_copy;
volatile int og_sblob_pending;
volatile int og_slot_pending;
volatile int og_apply_pending;
volatile int og_defer_revert;
int og_hivtbl_applied;
int og_armed_valid;
int og_allow_hfr;
int og_hfr_10bit;   /* preset riêng cho 10-bit 4K50: dùng M1 106.25 MiB */
int og_raw_only;    /* 6192x4120 sensor only (stock 2160p LV/YUV) for lighter RAW 50p */
int og_force_sblob;
static int og_armed_crop;
static int og_armed_res;
static int og_armed_fps;
volatile int og_mode_changed;
uint32_t og_mnav_obj;
int og_applied_th;
/* ogate_layout_id() of the preset that is live, 0 = none. Several presets
 * share a height (2560) but not the buffer/timing layout. */
int og_applied_layout;

int ogate_want_sblob(void) {
  return (og_slot_mode == 2 || og_force_sblob);
}

/* Which buffer/timing layout the current preset flags ask for. */
int ogate_layout_id(void) {
  if (og_raw_only)
    return 6;
  if (ogate_want_sblob())
    return 2;
  if (!og_allow_hfr)
    return 1;
  if (og_hfr_10bit == OG_HFR10_3BUF)
    return 5;
  return og_hfr_10bit ? 4 : 3;
}

/* ROM pages and encoder tables must not change under a running recording.
 * Call before touching any preset flag. */
int ogate_refuse_recording(const char *what) {
  char b[64];
  /* The RAW stream must not run while the sensor readout changes. */
  int raw = !RECORDING && raw_video_is_on();
  if (!RECORDING && !raw)
    return 0;
  snprintf(b, sizeof(b), "%s: refused while %s\n", what,
           raw ? "RAW video is on" : "RECORDING");
  ogate_log(b);
  NotifyBox(4000, raw ? "OG: turn RAW video OFF first"
                      : "OG: Stop recording first");
  return 1;
}

/* Same limits as the auto-revert in ogate_repatch_cbr(). Without the 50/60p
 * flag row 6 keeps the stock 3496-row sensor slot while the RAW pipe waits for
 * 4120 rows: ImgScheStateShootNormal.c:1350 on the next LiveView start. */
int ogate_refuse_video_mode(const char *what, int allow_hfr) {
  char b[128];
  if (!is_movie_mode())
    return 0;
  if (video_mode_crop == 0 && video_mode_resolution == 0 &&
      video_mode_fps <= (allow_hfr ? 60 : 30))
    return 0;
  snprintf(b, sizeof(b), "%s: refused - video res=%d fps=%d crop=%d hfr=%d\n",
           what, video_mode_resolution, video_mode_fps, video_mode_crop,
           allow_hfr);
  ogate_log(b);
  if (video_mode_crop != 0 || video_mode_resolution != 0)
    NotifyBox(5000, "OG: set Canon movie size to 4K, no crop");
  else
    NotifyBox(5000, "OG: this preset needs 24-30p\nCamera is at %dp",
              video_mode_fps);
  return 1;
}

void ogate_arm_mode_snapshot(void) {
  og_armed_crop = video_mode_crop;
  og_armed_res = video_mode_resolution;
  og_armed_fps = video_mode_fps;
  og_mode_changed = 0;
  og_armed_valid = 1;
}

void ogate_encsize2_apply(void *priv, int delta) {
  struct patch p[5];
  char b[220];
  int rc, rc_res;
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint32_t movw;
  uint32_t seq; /* "str r0,[r1] ; movw r0,#th(lo)" */

  (void)priv;
  (void)delta;
  if (og_encsz_applied) {
    NotifyBox(2500, "OG: enc size already patched");
    return;
  }
  ogate_mode_line();

  movw = ogate_encode_movw(0, th);
  seq = 0x6008u | (movw << 16); /* S4 */
  memset(p, 0, sizeof(p));

  /* S1: TBB redirect so index 5 (UHD 3840) enters the body at 0xE05CF0C4. */
  p[0].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_TBB;
  p[0].old_value = OG_ENCSZ_TBB_OLD;
  p[0].new_value = OG_ENCSZ_TBB_NEW;
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate enc size S1 (tbb 3840)";

  /* S2: width for the shared body. */
  p[1].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S2;
  p[1].old_value = OG_ENCSZ_S2_OLD;
  p[1].new_value = ogate_encode_movw(0, 3840u);
  p[1].size = 4;
  p[1].keep_rom_memtype = 1;
  p[1].description = "ogate enc size S2 (width 3840)";

  /* S3/S4: store width, then the movw height (low half). */
  p[2].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S4;
  p[2].old_value = OG_ENCSZ_S4_OLD;
  p[2].new_value = seq;
  p[2].size = 4;
  p[2].keep_rom_memtype = 1;
  p[2].description = "ogate enc size S4";

  /* S5: movw height (high half), then store it to [r2]. */
  p[3].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S5;
  p[3].old_value = OG_ENCSZ_S5_OLD;
  p[3].new_value = ((movw >> 16) | 0x60100000u); /* S5 */
  p[3].size = 4;
  p[3].keep_rom_memtype = 1;
  p[3].description = "ogate enc size S5";

  /* S6: pop, plus a dead trailing pop. */
  p[4].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S6;
  p[4].old_value = OG_ENCSZ_S6_OLD;
  p[4].new_value = OG_ENCSZ_S6_NEW;
  p[4].size = 4;
  p[4].keep_rom_memtype = 1;
  p[4].description = "ogate enc size S6";

  rc_res = mmu_reserve_pages_for_patches(p, 5);
  rc = apply_patches(p, 5);
  snprintf(b, sizeof(b),
           "encsize2 apply th=%d rc_res=%d rc=%d s1=0x%08X s2=0x%08X s4=0x%08X "
           "s5=0x%08X\n",
           (int)th, rc_res, rc, OG_ENCSZ_TBB_NEW, (unsigned)p[1].new_value,
           (unsigned)seq, (unsigned)p[3].new_value);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_encsz_applied = 1;
    /* Post-apply readback, one line: proves the TBB redirect really landed.
     * Without it the UHD path (size index 5) jumps into the middle of the new
     * body and the width is never stored - the V3.2 bug. */
    snprintf(b, sizeof(b), "encsize2: tbb=0x%08X s2=0x%08X\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S2);
    ogate_log(b);
    NotifyBox(3500, "OG encsize: 3840x%d", (int)th);
  } else {
    NotifyBox(3500, "OG encsize failed rc=0x%x", (unsigned)rc);
  }
}

/* Patch #9 (V3.3, R6 method): patch the LIVE DRAM copy of the sensor readout
 * window instead of the ROM table. The hardware ogprobe run found the live copy
 * at RAM 0x0033E8xx: needle 0x0D2816C8 (5832x3368, the 16:9 movie window) is
 * present twice, next to 0x0FA016C8 (5832x4000, the full window). Patching the
 * ROM table at 0xE10349D0 did nothing because Canon reads this RAM copy.
 * This is a plain RAM write: it uses ZERO MAX_PATCHES slots and is revertible.
 */

int og_live_applied;
uint32_t og_live_addr[8];
uint32_t og_live_old[8];
uint32_t og_live_new[8]; /* what we wrote, see ogate_restore_ram_u32() */
int og_live_n;

void ogate_live_apply(void *priv, int delta) {
  char b[200];
  uint32_t a;

  (void)priv;
  (void)delta;
  ogate_mode_line();
  if (og_live_applied) {
    NotifyBox(2500, "OG: live window already patched");
    return;
  }
  og_live_n = 0;
  for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u) {
    uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
    uint32_t nv = 0;
    if (v == OG_LIVE_W1_OLD)
      nv = OG_LIVE_W1_NEW;
    else if (v == OG_LIVE_W2_OLD)
      nv = OG_LIVE_W2_NEW;
    if (!nv || og_live_n >= 8)
      continue;
    og_live_addr[og_live_n] = a;
    og_live_old[og_live_n] = v;
    og_live_new[og_live_n] = nv;
    og_live_n++;
    *(volatile uint32_t *)(uintptr_t)a = nv;
    ogate_clean_ram_u32(a);
    snprintf(b, sizeof(b), "live win @0x%08X: 0x%08X -> 0x%08X\n", (unsigned)a,
             (unsigned)v, (unsigned)nv);
    ogate_log(b);
  }
  if (og_live_n == 0) {
    ogate_log("live win: no stock 3368 window found in 0x33E000..0x33F000\n");
    NotifyBox(3000, "OG live: nothing found");
    return;
  }
  og_live_applied = 1;
  og_live_armed = 1;
  snprintf(b, sizeof(b), "live win: %d word(s) patched\n", og_live_n);
  ogate_log(b);
  NotifyBox(3500, "OG live: %d word(s) -> 4000", og_live_n);
}

/* Patch #10 (V3.4, R6 method): patch the LIVE RAM copies of the 4K frame size.
 * The hardware ogprobe run found FIVE consecutive {u32 w; u32 h;} pairs holding
 * 3840 x 2160 in RAM:
 *     0x00023604 0x00023634 0x0002363C 0x00023644 0x0002364C   (h at +4)
 * These sit next to the MovieServoState global (0x00023664) and PostDev ctx
 * (0x000239F8) - i.e. the live movie pipeline state, not the ROM tables.
 * Patching ROM (EncDrvWrapper S4/S5/S6) does nothing if Canon reads these
 * instead, exactly like the sensor readout window (patch #9). Zero MAX_PATCHES
 * slots. */

int og_enclive_applied;
uint32_t og_enclive_addr[16];
uint32_t og_enclive_old[16];
uint32_t og_enclive_new[16];
int og_enclive_n;

void ogate_encsize_live_apply(void *priv, int delta) {
  char b[200];
  uint32_t a, th;

  (void)priv;
  (void)delta;
  ogate_mode_line();
  if (og_enclive_applied) {
    NotifyBox(2500, "OG: live enc size already patched");
    return;
  }
  th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  og_enclive_n = 0;
  for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u) {
    uint32_t w = *(volatile uint32_t *)(uintptr_t)a;
    uint32_t h = *(volatile uint32_t *)(uintptr_t)(a + 4u);
    if (w != OG_ENC_LIVE_W || h != OG_ENC_LIVE_H)
      continue;
    if (og_enclive_n >= 16)
      break;
    og_enclive_addr[og_enclive_n] = a + 4u;
    og_enclive_old[og_enclive_n] = h;
    og_enclive_new[og_enclive_n] = th;
    og_enclive_n++;
    *(volatile uint32_t *)(uintptr_t)(a + 4u) = th;
    ogate_clean_ram_u32(a + 4u);
    snprintf(b, sizeof(b), "live enc @0x%08X: 3840x%d -> 3840x%d\n",
             (unsigned)a, (int)h, (int)th);
    ogate_log(b);
  }
  if (og_enclive_n == 0) {
    ogate_log("live enc: no 3840x2160 pair found in 0x23200..0x24000\n");
    NotifyBox(3000, "OG live enc: nothing found");
    return;
  }
  og_enclive_applied = 1;
  og_live_armed = 1;
  snprintf(b, sizeof(b), "live enc: %d pair(s) patched to %d\n", og_enclive_n,
           (int)th);
  ogate_log(b);
  NotifyBox(3500, "OG live enc: %d pair(s) -> %d", og_enclive_n, (int)th);
}

/* The live RAM values (patch #9/#10) are rebuilt by Canon when a movie mode is
 * (re)configured, so a one-shot write at boot is usually overwritten. Once Open
 * Gate is enabled we therefore re-apply them from a 1 Hz CBR: the writes only
 * happen while the value is still the stock one, so this is idempotent and
 * safe. */
static int ogate_record_ram_write(uint32_t *addrs, uint32_t *olds,
                                  uint32_t *news, int *n, int max_n,
                                  uint32_t addr, uint32_t oldv, uint32_t newv) {
  int j;
  for (j = 0; j < *n && addrs[j] != addr; j++)
    ;
  if (j >= max_n)
    return 0; /* cannot be undone later: leave the word alone */
  addrs[j] = addr;
  olds[j] = oldv;
  news[j] = newv;
  if (j == *n)
    (*n)++;
  return 1;
}

/* Undo one RAM write. Canon rebuilds these words when the movie mode changes:
 * a word that no longer holds our value is Canon's, and stays as it is. */
int ogate_restore_ram_u32(uint32_t addr, uint32_t ours, uint32_t stock) {
  if (*(volatile uint32_t *)(uintptr_t)addr != ours)
    return 0;
  *(volatile uint32_t *)(uintptr_t)addr = stock;
  ogate_clean_ram_u32(addr);
  return 1;
}

void ogate_live_repatch(void) {
  uint32_t a, th;

  if (!og_live_armed)
    return;
  th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);

  /* Patch #10: live RAM 3840x2160 pairs -> 3840xth.
   * Stop 8 bytes early: the body reads both [a] and [a+4]. */
  for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u) {
    if (*(volatile uint32_t *)(uintptr_t)a == OG_ENC_LIVE_W &&
        *(volatile uint32_t *)(uintptr_t)(a + 4u) == OG_ENC_LIVE_H) {
      if (!ogate_record_ram_write(og_enclive_addr, og_enclive_old,
                                  og_enclive_new, &og_enclive_n, 16, a + 4u,
                                  OG_ENC_LIVE_H, th))
        continue;
      og_enclive_applied = 1;
      *(volatile uint32_t *)(uintptr_t)(a + 4u) = th;
      ogate_clean_ram_u32(a + 4u);
    }
  }
  /* Patch #9: live sensor window 3368 -> 4000. */
  for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u) {
    uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
    uint32_t nv = 0;
    if (v == OG_LIVE_W1_OLD)
      nv = OG_LIVE_W1_NEW;
    else if (v == OG_LIVE_W2_OLD)
      nv = OG_LIVE_W2_NEW;
    if (nv) {
      if (!ogate_record_ram_write(og_live_addr, og_live_old, og_live_new,
                                  &og_live_n, 8, a, v, nv))
        continue;
      og_live_applied = 1;
      *(volatile uint32_t *)(uintptr_t)a = nv;
      ogate_clean_ram_u32(a);
    }
  }
}

void ogate_hfrflag_apply(void *priv, int delta) {
  struct patch p[1];
  int rc, rc_res;
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("hfrflag"))
    return;
  if (!ogate_safe_point()) {
    NotifyBox(3000, "OG: enter menu / stop LV first");
    return;
  }
  if (og_hfr_flag_applied) {
    NotifyBox(2500, "OG: hfr flag already patched");
    return;
  }
  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)0xE05AD030u;
  p[0].old_value = 0x2067E003u; /* b.n + movs r0,#0x67 */
  p[0].new_value = 0x2000E003u; /* b.n + movs r0,#0    */
  p[0].size = 4;
  p[0].is_instruction = 1;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate hfr encode flag 0x67 -> 0";
  rc_res = mmu_reserve_pages_for_patches(p, 1);
  if (rc_res != 0) {
    NotifyBox(3500, "OG: hfr flag reserve failed");
    return;
  }
  rc = apply_patches(p, 1);
  {
    char b[128];
    snprintf(b, sizeof(b), "hfrflag apply @0xE05AD030 rc_res=%d rc=%d\n", rc_res, rc);
    ogate_log(b);
  }
  if (rc == E_PATCH_OK) {
    og_hfr_flag_applied = 1;
    NotifyBox(3500, "OG: HFR flag 0x67 -> 0 (test)\nrevert needs reboot");
  } else {
    NotifyBox(3500, "OG: hfr flag patch failed rc=%d", rc);
  }
}
void ogate_orcaparam_apply(void *priv, int delta) {
  struct patch p[1];
  char b[200];
  int rc, rc_res;
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);

  (void)priv;
  (void)delta;
  if (og_orcap_applied) {
    NotifyBox(2500, "OG: ORCA param already patched");
    return;
  }
  ogate_mode_line();
  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)OG_ORCAP_H;
  p[0].old_value = OG_ORCAP_H_OLD;
  p[0].new_value = ogate_encode_movw(1u, th); /* movw r1,#th */
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate ORCA param height";

  rc_res = mmu_reserve_pages_for_patches(p, 1);
  rc = apply_patches(p, 1);
  snprintf(b, sizeof(b), "orcaparam apply th=%d rc_res=%d rc=%d new=0x%08X\n",
           (int)th, rc_res, rc, (unsigned)p[0].new_value);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_orcap_applied = 1;
    /* Post-apply readback (same shape as verify prints). */
    snprintf(b, sizeof(b), "  orcaparam: @0x%08X = 0x%08X  %s\n",
             (unsigned)OG_ORCAP_H,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAP_H,
             *(volatile uint32_t *)(uintptr_t)OG_ORCAP_H != OG_ORCAP_H_OLD
                 ? "PATCHED"
                 : "stock(2160)");
    ogate_log(b);
    NotifyBox(3500, "OG ORCA param: height %d", (int)th);
  } else {
    NotifyBox(3500, "OG ORCA param failed rc=0x%x", (unsigned)rc);
  }
}

/* Patch #12 (V3.7): Upstream ORCA / MovieRecorder / DevelopIO 4K height (9
 * slots). Proven by arm-none-eabi-objdump against gang100.bin (R8 1.5.0): 1)
 * OrcaDS::OrcaCtrlUtil.c @ 0xE09D1BF2 (size switch, identical to
 * EncDrvWrapper):
 *      - 0xE09D1C08: TBB idx5 (UHD 3840) 0x12 -> 0x0F (jumps to 0xE09D1C22)
 *      - 0xE09D1C22..C2F: movw r0,#3840; str r0,[r1]; movw r0,#th; str r0,[r2];
 * pop (5 aligned 32-bit words: 0xE09D1C08, C20, C24, C28, C2C; leaves FHD=1080
 * & 8K=4320 intact) 2) MovieDS::MovieRecorder.c #1 @ 0xE07BCDE0: mov.w r2,#2160
 * -> movw r2,#th (1 word) 3) MovieDS::MovieRecorder.c #2 @ 0xE07BD136
 * (halfword-aligned -> 2 aligned words 0xE07BD134 & 0xE07BD138): mov.w r2,#2160
 * -> movw r2,#th 4) DevCommon/DevelopIO.c @ 0xE0B84F24: mov.w r4,#2160 -> movw
 * r4,#th (1 word) */

int og_orcadisp_applied = 0;

/* Encode `cmp.w r1, #imm` (Thumb-2 T2 modified immediate, rot in 8..31).
 * Note: rot = 0..7 selects unrotated 8-bit/broadcast forms, NOT ROR(0x80|m,
 * rot). Both 2160 (0x6F07F5B1) and 2560 (0x6F20F5B1) use rot=28, i=1
 * (hw1=0xF5B1). */
static uint32_t ogate_encode_cmp_r1_imm(uint32_t v) {
  uint32_t rot, m;
  for (rot = 8u; rot < 32u; rot++) {
    for (m = 0; m < 128u; m++) {
      uint32_t imm8 = 0x80u | m; /* bit7 must be set */
      uint32_t r = (imm8 >> rot) | (imm8 << (32u - rot));
      if (r == v) {
        uint32_t hw1 = 0xF1B1u | (((rot >> 4) & 1u) << 10);
        uint32_t hw2 =
            (((rot >> 1) & 7u) << 12) | 0x0F00u | ((rot & 1u) << 7) | m;
        return hw1 | (hw2 << 16);
      }
    }
  }
  return 0u; /* not encodable */
}

void ogate_orcactrl_apply(void *priv, int delta) {
  struct patch p[9];
  char b[220];
  int rc, rc_res;
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint32_t m3840 = ogate_encode_movw(0u, 3840u);
  uint32_t m0 = ogate_encode_movw(0u, th);
  uint32_t m2 = ogate_encode_movw(2u, th);

  (void)priv;
  (void)delta;
  if (og_orcactrl_applied) {
    NotifyBox(2500, "OG: ORCA ctrl already patched");
    return;
  }
  ogate_mode_line();
  memset(p, 0, sizeof(p));

  p[0].addr = (uint8_t *)(uintptr_t)OG_ORCAC_TBB;
  p[0].old_value = OG_ORCAC_TBB_OLD;
  p[0].new_value = OG_ORCAC_TBB_NEW;
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate OrcaCtrlUtil TBB";

  p[1].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C20;
  p[1].old_value = OG_ORCAC_C20_OLD;
  p[1].new_value = 0xBD70u | ((m3840 & 0xFFFFu) << 16);
  p[1].size = 4;
  p[1].keep_rom_memtype = 1;
  p[1].description = "ogate OrcaCtrlUtil C20";

  p[2].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C24;
  p[2].old_value = OG_ORCAC_C24_OLD;
  p[2].new_value = (m3840 >> 16) | 0x60080000u;
  p[2].size = 4;
  p[2].keep_rom_memtype = 1;
  p[2].description = "ogate OrcaCtrlUtil C24";

  p[3].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C28;
  p[3].old_value = OG_ORCAC_C28_OLD;
  p[3].new_value = m0;
  p[3].size = 4;
  p[3].keep_rom_memtype = 1;
  p[3].description = "ogate OrcaCtrlUtil C28";

  p[4].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C2C;
  p[4].old_value = OG_ORCAC_C2C_OLD;
  p[4].new_value = OG_ORCAC_C2C_NEW;
  p[4].size = 4;
  p[4].keep_rom_memtype = 1;
  p[4].description = "ogate OrcaCtrlUtil C2C";

  p[5].addr = (uint8_t *)(uintptr_t)OG_MOVREC1_H;
  p[5].old_value = OG_MOVREC1_H_OLD;
  p[5].new_value = m2;
  p[5].size = 4;
  p[5].keep_rom_memtype = 1;
  p[5].description = "ogate MovieRecorder #1 H";

  p[6].addr = (uint8_t *)(uintptr_t)OG_MOVREC2_LO;
  p[6].old_value = OG_MOVREC2_LO_OLD;
  p[6].new_value = 0x5A87u | ((m2 & 0xFFFFu) << 16);
  p[6].size = 4;
  p[6].keep_rom_memtype = 1;
  p[6].description = "ogate MovieRecorder #2 H lo";

  p[7].addr = (uint8_t *)(uintptr_t)OG_MOVREC2_HI;
  p[7].old_value = OG_MOVREC2_HI_OLD;
  p[7].new_value = (m2 >> 16) | 0xF44F0000u;
  p[7].size = 4;
  p[7].keep_rom_memtype = 1;
  p[7].description = "ogate MovieRecorder #2 H hi";

  /* OG_DEVIO_H (0xE0B84F24) omitted: debug .YUV dump only, saves 1 full 64 kB
   * MMU page. */
  rc_res = mmu_reserve_pages_for_patches(p, 8);
  rc = apply_patches(p, 8);
  snprintf(b, sizeof(b),
           "orcactrl apply n=8 th=%d rc_res=%d rc=%d tbb=0x%08X mr1=0x%08X\n",
           (int)th, rc_res, rc,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H);
  ogate_log(b);
  if (rc == E_PATCH_OK) {
    og_orcactrl_applied = 1;
    NotifyBox(3500, "OG ORCA/Rec/Dev: 3840x%d", (int)th);
  } else {
    NotifyBox(3500, "OG orcactrl failed rc=0x%x", (unsigned)rc);
  }

  /* Only run when the main ORCA group actually landed (otherwise the
   * C28/height writes it depends on are stock and forcing the DISP gate would
   * be nonsense), and for any height above 2160: the ROM gate compares
   * against 2160, so every larger height falls into MEMNAVI, not only 2560
   * (review #4/#5). */
  if (og_orca_disp && og_orcactrl_applied && th > 2160u &&
      !og_orcadisp_applied) {
    uint32_t neww = ogate_encode_cmp_r1_imm(th);
    /* Gate 2 at 0xE09E8152..154 can stay 32-bit aligned at 0xE09E8154 only if
     * hw1 remains 0xF5B1 (true for 2384, 2560, 2688, 2816, ...). */
    if (neww == 0u || (neww & 0xFFFFu) != 0xF5B1u) {
      snprintf(
          b, sizeof(b),
          "orcadisp: height %d not encodable for aligned gate2 - skipped\n",
          (int)th);
      ogate_log(b);
    } else if (num_patches + 2 > (int)MAX_PATCHES) {
      ogate_log("orcadisp: skipped - MAX_PATCHES budget full\n");
    } else {
      struct patch dp[2];
      int drc_res, drc;
      memset(dp, 0, sizeof(dp));
      dp[0].addr = (uint8_t *)(uintptr_t)OG_ORCADISP_1_ADDR;
      dp[0].old_value = OG_ORCADISP_1_OLD;
      dp[0].new_value = neww;
      dp[0].size = 4;
      dp[0].keep_rom_memtype = 1;
      dp[0].description = "ogate OrcaCtrl_Init cmp height";
      dp[1].addr = (uint8_t *)(uintptr_t)OG_ORCADISP_2_ADDR;
      dp[1].old_value = OG_ORCADISP_2_OLD;
      dp[1].new_value = OG_ORCADISP_2_HI | (neww >> 16);
      dp[1].size = 4;
      dp[1].keep_rom_memtype = 1;
      dp[1].description = "ogate OrcaCtrl_Create cmp height";
      drc_res = mmu_reserve_pages_for_patches(dp, 2);
      drc = apply_patches(dp, 2);
      snprintf(b, sizeof(b),
               "orcadisp apply th=%d n=2 rc_res=%d rc=%d w1=0x%08X w2=0x%08X\n",
               (int)th, drc_res, drc,
               (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCADISP_1_ADDR,
               (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCADISP_2_ADDR);
      ogate_log(b);
      if (drc == E_PATCH_OK)
        og_orcadisp_applied = 1;
    }
  }
}

/* Patch #13 (V4.0, R6 OG_BLOB_PTRS 1:1 port — surgical Slot #7 3496 -> 4120):
 * Proven by objdump of ImageSequence::ImageSequenceParam.c @ 0xE0B73512,
 * real R8 hardware blobs (OG_CMOS_HW.BIN / OG_DIGIC_HW.BIN), and CRASH32.LOG:
 *   *(0x00009384) = LIVE CMOS BLOB POINTER  (real R8: 0x42EE2944)
 *   *(0x00009388) = LIVE DIGIC BLOB POINTER (real R8: 0x42EEC15C)
 *
 * Exact R6 formula (+624 rows = +156 quads of 4 rows):
 *   - 5 DIGIC window regs (0xD2412B04/0C/10, 0xD2412594/A4): 0x0DA7 -> 0x1017
 *   - BOTH DIGIC readout HD-1 copies (0xD2413064 @ +0x3EC4 & +0x4B4C):
 *       0x041B (1051) + 156 = 0x04B7 (1207)  (exact R6 formula: +delta_quads!)
 *   - 1 CMOS ModeInit row-count word (+0x43B0):
 *       0x03690001 (873) -> 0x04050001 (1029, +156 quads = 4120 rows)
 *   - Leaves ALL Movie/DAF/INT-10h registers of Slot #7 100% untouched
 * (avoiding Prima::SensorDriverState.c:2858 INT-10h assert seen when cloning
 * Slot #1). Zero MAX_PATCHES slots (RAM write). Full stock verification + clean
 * revert. */

void ogate_devpath_apply(void *priv, int delta) {
  struct patch p[4];
  char b[200];
  uint32_t i, hits = 0, base_dst;
  uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
  uint32_t th_al = (th + 63u) & ~63u;
  int rc, rc_res;

  (void)priv;
  (void)delta;
  if (og_devpath_applied)
    return;
  if (!og_devpath_copy)
    og_devpath_copy = malloc(OG_DEVPATH_LEN);
  if (!og_devpath_copy) {
    ogate_log("devpath: malloc failed\n");
    return;
  }

  if (*(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT0 != OG_DEVPATH_BASE ||
      *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT1 != OG_DEVPATH_BASE ||
      *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT2 !=
          OG_DEVPATH_PROD_BASE ||
      *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT3 !=
          OG_DEVPATH_PROD_BASE) {
    ogate_log("devpath: ROM literals not stock\n");
    return;
  }

  base_dst = (uint32_t)(uintptr_t)og_devpath_copy;
  memcpy(og_devpath_copy, (const void *)(uintptr_t)OG_DEVPATH_BASE,
         OG_DEVPATH_LEN);
  for (i = 0; i < OG_DEVPATH_CNT; i++) {
    uint32_t *r = (uint32_t *)(void *)(og_devpath_copy + i * OG_DEVPATH_STRIDE);
    if (r[0x68u / 4u] == 3840u && r[0x6Cu / 4u] == 2160u &&
        r[0x74u / 4u] == 3840u && r[0x78u / 4u] == 2160u &&
        r[0x130u / 4u] == 0x0138A980u) {
      r[0x6Cu / 4u] = th;
      r[0x78u / 4u] = th;
      if (th > 2160u) {
        if (r[0x10u / 4u] < th_al)
          r[0x10u / 4u] = th_al;
        if (r[0x98u / 4u] == 2176u)
          r[0x98u / 4u] = th_al;
        r[0x130u / 4u] = 6048u * 4020u;
        if (r[0x170u / 4u] == 0x00CC0000u)
          r[0x170u / 4u] = 6144u * th_al;
      }
      hits++;
    }
  }
  if (hits != 6u) {
    snprintf(b, sizeof(b), "devpath: expected 6 hits, got %d\n", (int)hits);
    ogate_log(b);
    return;
  }
  ogate_clean_ram_range(base_dst, OG_DEVPATH_LEN);

  memset(p, 0, sizeof(p));
  p[0].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT0;
  p[0].old_value = OG_DEVPATH_BASE;
  p[0].new_value = base_dst;
  p[0].size = 4;
  p[0].keep_rom_memtype = 1;
  p[0].description = "ogate DevPathParam lit0";

  p[1].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT1;
  p[1].old_value = OG_DEVPATH_BASE;
  p[1].new_value = base_dst;
  p[1].size = 4;
  p[1].keep_rom_memtype = 1;
  p[1].description = "ogate DevPathParam lit1";

  p[2].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT2;
  p[2].old_value = OG_DEVPATH_PROD_BASE;
  p[2].new_value = base_dst;
  p[2].size = 4;
  p[2].keep_rom_memtype = 1;
  p[2].description = "ogate DevPathProductParam lit2";

  p[3].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT3;
  p[3].old_value = OG_DEVPATH_PROD_BASE;
  p[3].new_value = base_dst;
  p[3].size = 4;
  p[3].keep_rom_memtype = 1;
  p[3].description = "ogate DevPathProductParam lit3";

  rc_res = mmu_reserve_pages_for_patches(p, 4u);
  rc = apply_patches(p, 4u);
  snprintf(b, sizeof(b), "devpath apply n=4 th=%d dst=0x%08X rc_res=%d rc=%d\n",
           (int)th, (unsigned)base_dst, rc_res, rc);
  ogate_log(b);
  if (rc == E_PATCH_OK)
    og_devpath_applied = 1;
}

/* ---- Direction A: R6 OG_LVCAP twin ----
 * 0xE1393C9C is the ONLY row -> sensor_slot map in the whole 64 MB ROM
 * (verified: one u32 copy, zero u8/u16 copies).  Mode2Row(0xE0B26EB8) maps 4K
 * 24/25/30p (imager_mode 0x1B/0x36) to row 13, so 0xE1393CD0 = slot 6 (16:9
 * 6192x3496). Writing 0 there makes the firmware program factory Slot #0
 * instead, whose DIGIC blob already carries HEAD 6192x4120, readout 1030 HDs,
 * HD-1 = 797 and untouched CMOS ModeInit/SR lists - i.e. Canon's own factory
 * 3:2 sequence. Stock-checked and revertible; 1 ROM slot; keep_rom_memtype
 * keeps the flash cache attributes of the 0xE1300000 supersection
 * (aegrid/timing already live there). */



/* Remap 0xE0C22778 (called via 0xE0731454) daf_mode 4 -> 2 for all 8 row 13
 * modes (27, 35, 42, 51, 54, 88, 89, 92). In ImageSequenceParam.c, slot 0
 * maps to row 1 (0xE0B7067E), where col 4 has 0xFFFFFFFF sentinels (assert at
 * line 1757) while col 2 is Canon's factory 3:2 LV table (zero sentinels).
 * All 7 words span 116 bytes on page 0xE0C20000 (gap <= 36B < 0x100) and
 * merge into 1 MAX_PATCHES slot via ogate_apply_cells(..., is_insn=1). */
