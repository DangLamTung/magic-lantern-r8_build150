/** Open Gate prototype for Canon EOS R8 1.5.0 — ONE 4-byte instruction.
 *
 * Prima::ShootVsizeSetting.c has a pure lookup at 0xE0C9C0EA: (mode, subarg) ->
 * vertical-size constant. For mode 2 with subarg 6 it returns 4096, and that is
 * the only place the 4K-width value appears:
 *
 *   e0c9c108  cmp  r1, #6
 *   e0c9c10a  beq.n 0xE0C9C110
 *   e0c9c10c  mov  r4, r2          ; 3111
 *   e0c9c10e  b    0xE0C9C132
 *   e0c9c110  mov.w r4, #4096      ; <-- this instruction, 4 bytes: 4F F4 80 54
 *
 * This module rewrites only those 4 bytes (imm8 of the MOVW), through the
 * multi-page MMU pool, and prints the lookup result before and after so the
 * effect is measurable on the camera. Nothing else is touched.
 *
 * Deliberately tiny blast radius: earlier attempts that patched the whole
 * 6000x3368 JPEG size set (18 words across two ROM pages) hung the camera in
 * ImgScheStateShootNormal.c:1350, because the DIGIC X coupled tables
 * (sensor blob / MemoryNavigator / SAP / develop / encoder) disagreed.
 */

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

/* src/patch_mmu.h is not visible to module builds, declare what we need. */
extern int mmu_reserve_pages_for_patches(const struct patch *patches,
                                         uint32_t count);
extern uint32_t mmu_patch_max_irqoff_us;

#define OG_INSN_ADDR 0xE0C9C110u /* mov.w r4, #4096 */
#define OG_INSN_OLD 0x5480F44Fu  /* little-endian u32 of "4F F4 80 54" */
#define OG_LOOKUP 0xE0C9C0EAu    /* int vsize(int mode, int subarg) */

static CONFIG_INT("ogate.value", og_value, 5440);
/* 3840 wide at the sensor's native 3:2 => 2560 tall. 2736 was an earlier
 * experiment value; 2560 is the actual open gate target (matches R6's
 * 3840x2560). */
static CONFIG_INT("ogate.th", og_th, 2560);
/* Which 3840x2160 record to rewrite: -1 = all seven (the original shotgun, kept
 * as default), or a single index 7..13. Each record carries a different video
 * code (97/96/95/94/193/93/316), so one run per record isolates which code the
 * current 4K mode really uses - without touching the other six. */
static CONFIG_INT("ogate.rec", og_rec, -1);
/* 0 = keep the scaler input window stock (3375 rows, full-frame stretch).
 * 1 = widen it to 4000 rows (only useful once the sensor reads 4000 rows). */
static CONFIG_INT("ogate.inh", og_inh, 0);
/* Video Aspect Ratio preset for 3840-wide movie recording:
 *   0 = 3:2 Open Gate (3840x2560)
 *   1 = 1.90:1 DCI (3840x2024)
 *   2 = 2.00:1 Univisium (3840x1920)
 *   3 = 2.39:1 CinemaScope (3840x1608)
 *   4 = 2.70:1 XPan Video (3840x1424) */
static CONFIG_INT("ogate.video_ar", og_video_ar, 0);
/* NOT a config: the patches only live in the remapped RAM page, so it is gone
 * after a reboot and must never be loaded as "already applied". */
static int og_applied;

static char ogate_msg[64] = "idle";

/* ceil(a/b) helper inside Prima::ShootVsizeSetting.c */
static int ogate_ceil_div(int a, int b) {
  int (*fn)(int, int) = (int (*)(int, int))(0xE0C9BD7C | 1u);
  return fn(a, b);
}

static void ogate_log(const char *s);

/* Keep every log block self-labelled, like ogprobe does: without this the log
 * cannot say which shooting mode a measurement belongs to. */
static void ogate_mode_line(void) {
  char b[160];
  snprintf(b, sizeof(b),
           "mode: movie=%d shooting=%d video res=%d fps=%d crop=%d lv=%d\n",
           is_movie_mode() ? 1 : 0, shooting_mode, video_mode_resolution,
           video_mode_fps, video_mode_crop, lv_dispsize);
  ogate_log(b);
}

static int ogate_vsize(int mode, int subarg) {
  int (*fn)(int, int) = (int (*)(int, int))(OG_LOOKUP | 1u);
  return fn(mode, subarg);
}

extern void dcache_clean(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);

static void ogate_clean_ram_range(uint32_t addr, uint32_t size) {
  /* Uncached DRAM aliases (0x4xxxxxxx) bypass D-cache; clean cached RAM. */
  if ((addr & 0x40000000u) == 0 && size != 0u) {
    dcache_clean(addr, size);
    dcache_clean_multicore(addr, size);
  }
}

static void ogate_clean_ram_u32(uint32_t addr) {
  ogate_clean_ram_range(addr, 4u);
}

/* Encode "movw Rd, #imm" -> little-endian u32. */
static uint32_t ogate_encode_movw(uint32_t rd, uint32_t imm) {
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
static volatile int og_log_dirty;

static void ogate_log_ram(const char *s) {
  if (!s) return;
  uint32_t fl = cli();
  r8_sb_append_str(&ogate_sb, s);
  og_log_dirty = 1;
  sei(fl);
}

static void ogate_log_flush(int allow_rec) {
  FILE *f;
  (void)allow_rec;
  /* Never perform SD card FIO while recording. */
  if (!og_log_dirty || RECORDING)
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

static void ogate_log(const char *s) {
  ogate_log_ram(s);
  if (!RECORDING)
    ogate_log_flush(0);
}

/* ---- Canon Aspect API test (rounds 101-107) ---------------------------
 * R8 firmware ships the setter itself:
 *   int lv_set_multi_aspect(int *aspect)   @ 0xE07231EC
 *     asm: ldr r0,[r0]; cmp r0,#16; bcs return 0;
 *          r0 = *(0xE0723514) = 0x80040054 (PROP_IMAGE_ASPECT_RATIO)
 *          r1 = &value; r2 = 4; bl property_write(0xE085AFDE)
 * Reading the live property back proves whether the Canon path accepted it.
 * Low risk: it goes through PropMgr exactly like the camera's own menu does.
 * The 16:9 slot is 7 (canon-r5-mod uses the same property and slot).
 */
#define OG_FN_LV_SET_MULTI_ASPECT 0xE07231ECu
#define OG_PROP_IMAGE_ASPECT 0x80040054u
#define OG_FN_PROP_GET 0xE085B5FAu /* (prop, &ptr, &len) -> rc */

static CONFIG_INT("ogate.aspect", og_aspect, 7);
/* Live View 3:2 full-screen display window (.data RAM, 0 ROM slots).
 * Expands the 16:9 letterbox display rows (0x00022B84 LCD, 0x00022D64 EVF1,
 * 0x00022F44 EVF2) to full 3:2 (900x600 / 1024x682) when Open Gate is ON. */
static CONFIG_INT("ogate.lvfull", og_lvfull, 1);
/* Default 0 = keep Canon hardware HIVSHD shading active (prevents yellow cast
 * in LV + MP4). Set 1 only if vertical shading knots ever misbehave. */
static CONFIG_INT("ogate.hivshd_byp", og_hivshd_byp, 0);
/* Yellow-cast diagnostics for Open Gate 3:2. The 3:2 shading integration and
 * ColorCshd records are patched to a hard-coded 4020-row window while the rest
 * of the pipeline uses 4120 (see OGATE.LOG). A vertical shading mismatch shows
 * up as a colour cast (yellow/green) over the frame.
 *   ogate.shd_off = 1  -> skip the ShadingItg + ColorCshd patches entirely
 *   ogate.shd_h        -> height written into those records (default 4020)
 * Both are plain cfg values so one card cycle can tell which one is wrong. */
static CONFIG_INT("ogate.shd_off", og_shd_off, 0);
/* 4K60 "taller than 16:9" experiment (row6/HFR readout).
 * The 60p half-word of T2 (rows) and T6 (readout us) can be overridden so one
 * card cycle can try how many rows still fit in a 16.667 ms frame:
 *   T2=1400, T6=14320  -> 10.2 us/row, i.e. the native row6 line rate, +25 %
 * rows T2=1600, T6=16370  -> same rate, +43 % rows (about the 60p ceiling) 0 =
 * keep the stock ogate values (T2 1120 / T6 13000). */
static CONFIG_INT("ogate.hfr60_t2", og_hfr60_t2, 0);
static CONFIG_INT("ogate.hfr60_t6", og_hfr60_t6, 0);
static CONFIG_INT("ogate.shd_h", og_shd_h, 4020);
/* Optional H.264 level bump (patch #6, experimental, default OFF).
 * 3840x2560 is 38400 macroblocks/frame, above MaxFS 36864 of level 5.1/5.2, so
 * the standard requires level >= 6.0 (MaxFS 139264). Set ogate.lvl to the
 * target level idc (e.g. 61) to raise every level-51/52 encoder record to it.
 */
static CONFIG_INT("ogate.lvl", og_lvl, 0);
/* Direction A (R6 OG_LVCAP style): how 4K 24/25/30p (row 13) gets its 3:2
 * readout. 0 = remap 0xE1393CD0 row13 slot 6->0 + daf_mode 4->2 without timing
 * bump 1 = same + timing T0/T4 bump (required default: slot 0 + daf_mode=2 sets
 *       D2413064 = 1235 > stock T_2 = 1174, so T_2/T_5 = 1330/12840 is
 * mandatory) 2 = legacy: edit Slot #6 CMOS/DIGIC RAM blobs (sblob) */
static CONFIG_INT("ogate.slot_mode", og_slot_mode, 1);
/* Optional ORCA Cumulo DISP height gate (analysis/ORCA_HEIGHT_R8.md).
 * Default 0 (OFF) so proven 4K25p behavior stays untouched unless enabled in
 * ogate.cfg. */
static CONFIG_INT("ogate.orca_disp", og_orca_disp, 0);
/* Capture Canon DryosDebugMsg in RAM (default OFF for production). */
static CONFIG_INT("ogate.dmlog", og_dmlog, 0);
/* Optional continuous 1 Hz SD flush while RECORDING (default OFF because
 * FAT32 writes during REC can trigger tearing/INT-10h misses; turn ON only
 * to diagnose a hard freeze that produces no CRASHxx.LOG). */
static CONFIG_INT("ogate.livelog", og_livelog, 0);

static int ogate_prop_get(uint32_t prop, void **ptr, uint32_t *len) {
  typedef int (*t)(uint32_t, void **, uint32_t *);
  return ((t)(OG_FN_PROP_GET | 1u))(prop, ptr, len);
}

/* Returns the live aspect value, or -1 when the property is absent. */
static int ogate_aspect_read(void) {
  void *ptr = 0;
  uint32_t len = 0;
  int rc = ogate_prop_get(OG_PROP_IMAGE_ASPECT, &ptr, &len);
  if (rc != 0 || !ptr || len < 4)
    return -1;
  return (int)(*(volatile uint32_t *)((uint32_t)ptr & ~0x40000000u));
}

static void ogate_aspect_test(void *priv, int delta) {
  char b[200];
  int before = ogate_aspect_read();
  int want = og_aspect;
  int after;
  typedef int (*set_t)(int *);
  int vr;

  (void)priv;
  (void)delta;
  if (want < 0 || want > 15) {
    snprintf(ogate_msg, sizeof(ogate_msg), "aspect %d out of 0..15", want);
    return;
  }
  vr = ((set_t)(OG_FN_LV_SET_MULTI_ASPECT | 1u))(&want);
  after = ogate_aspect_read();
  snprintf(b, sizeof(b), "aspect: before=%d want=%d returned=%d after=%d\n",
           before, want, vr, after);
  ogate_log(b);
  snprintf(ogate_msg, sizeof(ogate_msg), "aspect %d -> %d", before, after);
}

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
#define OG_PB_SIZEIDX_ADDR 0xE0B195DCu
#define OG_PB_SIZEIDX_OLD                                                      \
  0xD1076F07u /* cmp.w low half + bne.n +7 (skip the accept) */
/* The stock branch SKIPS the acceptance: `bne` jumps to 0xE0B195F0 where r4 is
 * still -1 (reject). Round 121 turned it into `b.n` (0xE007...), which jumps
 * there UNCONDITIONALLY and so rejected even a stock 3840x2160 clip. The fix is
 * a NOP: the `cmp.w` stays for reference and `movs r4,#1` always runs, so 3840
 * x ANY height is accepted. Verified with objdump: e0b195da  f5b1 6f07  cmp.w
 * r1,#2160 e0b195de  d107       bne.n 0xe0b195f0   <-- stock: skip accept
 *   e0b195e0  2401       movs  r4,#1        <-- acceptance
 *   e0b195e2  e005       b.n   0xe0b195f0
 * New word keeps the cmp.w low half 0x6F07 and makes 0xDE = 0xBF00 (nop). */
#define OG_PB_SIZEIDX_NEW 0xBF006F07u /* cmp.w low half + nop */
/* MovieDS::MovPlayer.c @ 0xE0B15C98 (same 0xE0B10000 page -> 0 extra MMU
 * pages): After bl mvpCheckCompatiTable, force the OK branch (beq -> b.n
 * 0xe0b15caa) so non-2160 heights (2560/1608/1424) and >120 Mbps bitrates pass
 * compatibility check. */
#define OG_PB_COMPATI_OK_ADDR 0xE0B15C98u
#define OG_PB_COMPATI_OK_OLD 0xD00607C0u /* lsls r0,r0,#31; beq.n +6 */
#define OG_PB_COMPATI_OK_NEW 0xE00607C0u /* lsls r0,r0,#31; b.n   +6 */
/* MovieDS::MovPlayer.c:5203 MVP_GetMovieSizeIndex (same 0xE0B10000 page -> 0
 * extra MMU pages): 0xE0B19EB6: cmp r1,r2 (2160); beq 0xe0b19eca; else
 * ASSERT(5203) -> CRASH73.LOG! Turn beq into unconditional b.n 0xe0b19eca (movs
 * r4,#3) so 3840 x ANY passes. */
#define OG_PB_SZIDX2_ADDR 0xE0B19EB6u
#define OG_PB_SZIDX2_OLD 0xD0074291u /* cmp r1,r2; beq.n +7 */
#define OG_PB_SZIDX2_NEW 0xE0074291u /* cmp r1,r2; b.n   +7 */

static int og_pbidx_applied;

static void ogate_sizeindex_apply(void *priv, int delta) {
  struct patch p[3];
  char b[200];
  int rc, rc_res;
  uint32_t h = *(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
  uint32_t ck = *(volatile uint32_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR;
  uint32_t s2 = *(volatile uint32_t *)(uintptr_t)OG_PB_SZIDX2_ADDR;

  (void)priv;
  (void)delta;
  if (og_pbidx_applied) {
    NotifyBox(2500, "OG: size index already patched");
    return;
  }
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
    NotifyBox(4000, "OG pbidx: 3840 x any -> UHD");
  } else {
    NotifyBox(3500, "OG pbidx failed rc=0x%x", (unsigned)rc);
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
#define OG_ENC_CLASS_ADDR 0xE05ADABCu
#define OG_ENC_CLASS_OLD 0xD10E428Eu /* cmp r6,r1 ; bne (reject) */
#define OG_ENC_CLASS_NEW                                                       \
  0xBF00428Eu /* cmp r6,r1 ; nop  (accept any height)                          \
               */

static int og_enccls_applied;

static void ogate_encsize_apply(void *priv, int delta) {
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
#define OG_IMGH_COL6_ADDR 0xE1F64788u
#define OG_IMGH_COL13_ADDR 0xE1F647F8u
#define OG_IMGH_STOCK 3496u
#define OG_IMGH_FULL 4120u

static int og_imgh_applied;

static void ogate_imgsize_apply(void *priv, int delta) {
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
#define OG_SENWIN_W1_ADDR 0xE10349D0u
#define OG_SENWIN_W2_ADDR 0xE10349D4u
#define OG_SENWIN_W1_OLD 0x0D2816C8u /* {5832,3368} */
#define OG_SENWIN_W1_NEW 0x0FA016C8u /* {5832,4000} */
#define OG_SENWIN_W2_OLD 0x0D281518u /* {5400,3368} */
#define OG_SENWIN_W2_NEW 0x0FA01518u /* {5400,4000} */

static int og_senwin_applied;
/* Set once the live RAM values are managed (patch #9/#10); drives the 1 Hz
 * re-apply. */
static int og_live_armed;

static void ogate_senwin_apply(void *priv, int delta) {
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

static void ogate_apply(void *priv, int delta) {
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
#define OG_SCALER_R0 0xE22CAB9Cu
#define OG_SCALER_R1 0xE22CAC0Cu
#define OG_SCALER_R2 0xE22DA668u
#define OG_SCALER_R3 0xE22DA738u

struct og_ae_cell {
  uint32_t addr, stock, val;
};
static int ogate_apply_cells(const struct og_ae_cell *cells, int count,
                             const char *desc, uint32_t *out_addrs, int *out_n,
                             int *rc_res_out, int is_insn);
static void ogate_unpatch_addrs(const uint32_t *addrs, int n);

/* A patch that can't be removed stays in the ROM copy: count it, so that the
 * revert doesn't claim to be complete. */
static int og_unpatch_failed;

static void ogate_unpatch(uintptr_t addr) {
  char b[80];
  int rc = unpatch_memory(addr);

  if (rc == E_UNPATCH_OK)
    return;
  og_unpatch_failed++;
  snprintf(b, sizeof(b), "unpatch @0x%08X FAILED rc=0x%x\n", (unsigned)addr,
           (unsigned)rc);
  ogate_log(b);
}

#define OG_TBL_BASE 0xE1F80BACu
#define OG_TBL_STRIDE 20u
#define OG_TBL_FIRST 7 /* first 3840x2160 record */
#define OG_TBL_COUNT 7 /* 7 of them */

static uint32_t og_tbl_paddrs[OG_TBL_COUNT];
static int og_tbl_np;
static int og_tbl_applied;

static void ogate_table_apply(void *priv, int delta) {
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

static void ogate_table_report(void *priv, int delta) {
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

static void ogate_report(void *priv, int delta) {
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

static void ogate_report(void *priv, int delta);
static void ogate_revert(void *priv, int delta);
static void ogate_revert_impl(int force_ram);
static void ogate_table_apply(void *priv, int delta);
static void ogate_table_report(void *priv, int delta);
static void ogate_verify(void *priv, int delta);
static void ogate_enclevel_apply(void *priv, int delta);
static void ogate_encsize2_apply(void *priv, int delta);
static void ogate_orcaparam_apply(void *priv, int delta);
static void ogate_devpath_apply(void *priv, int delta);
static void ogate_orcactrl_apply(void *priv, int delta);
static void ogate_sensor_blob_apply(void *priv, int delta);
static int ogate_rawpipe_apply(int with_timing);
static void ogate_slot0_apply(void *priv, int delta);
static void ogate_slot_remap_apply(void *priv, int delta);
static void ogate_ae_grid_apply(void *priv, int delta);
static void ogate_canvas_apply(void *priv, int delta);
static void ogate_postdev_apply(void *priv, int delta);
static void ogate_encpool_apply(void *priv, int delta);
static void ogate_timing_apply(void *priv, int delta);
static void ogate_sap_all_apply(void *priv, int delta);
static void ogate_mvraw_apply(void *priv, int delta);
static void ogate_sapinout_apply(void *priv, int delta);
static void ogate_obinteg_apply(void *priv, int delta);
static void ogate_shditg_apply(void *priv, int delta);
static void ogate_cshd_apply(void *priv, int delta);
static void ogate_mnav_apply(void *priv, int delta);
static int ogate_safe_point(void);
extern int GetFreeMemForAllocateMemory(void); /* src/mem.c */
static void ogate_finish_deferred_revert(void);
static void ogate_live_apply(void *priv, int delta);
static void ogate_encsize_live_apply(void *priv, int delta);
static void ogate_enable_all(void *priv, int delta);
static void ogate_sblob_rollback(int did_imgh, int did_ae, int did_timing,
                                 int did_sapall, int did_mvraw, int did_sapio,
                                 int did_obi, int did_shditg, int did_cshd);

/* ML patch bookkeeping (src/patch.c / patch.h): MAX_PATCHES is 96 on this
 * non-LOW_MEM build (CRASH logs show pch=67/96), and apply_patches() refuses the
 * WHOLE batch with E_PATCH_TOO_MANY_PATCHES once the table is full. Report it in the verify log so the budget is visible on
 * camera. */
extern int num_patches;

#define OG_ENC_TBL 0xE2229208u
#define OG_ENC_REC 48u
#define OG_ENC_N 37u
#define OG_ENC_LEVEL_OFS 20u
#define OG_ENC_MAXKBPS_OFS 28u
/* ML allows MAX_PATCHES = 32 total. The five mandatory groups already use 13
 * slots (1 + 1 + 7 + 2 + 2), so this optional group may add at most 19.
 * Only the 4K-style records (MAX_KBPS == 120000) are touched: 15 of them, so
 * 13 + 15 = 28 fits. Patching all 22 level-51/52 records returned
 * E_PATCH_TOO_MANY_PATCHES (4) when combined with the other groups. */
#define OG_ENC_KBPS_4K 120000u

static int og_lvl_applied;
static uint32_t og_enclevel_paddrs[OG_ENC_N];
static int og_enclevel_np;
static int og_shditg_skipped;
static int og_cshd_skipped;
static int og_scaler_applied;
/* Set when ogate_scaler_apply() really patched the inH-1 word, so revert() does
 * not depend on the CURRENT value of ogate.inh. */
static int og_scaler_inh_patched;
static int og_encpool_applied;
static uint8_t *og_dev_copy;
static uint8_t *og_md_copy;

/* Patch #7 (Dot 2 — R6 OG_DEV_* full 2-pipe band/pyramid/DMA/scaler RAM copy):
 * Engine::PprchMvDevelop.c (0xE22C3E80, 32 x 0x57C, rec[19]=0xE22CA6B4) and
 * Engine::PprchMvDevelopMultDirect.c (0xE22D9D50, copy from -0x20 header at
 * 0xE22D9D30, md[0]=0xE22D9D60). Only 2 ROM literal patches (0xE021370C and
 * 0xE02138A8), saving 6 MAX_PATCHES slots vs patching 8 ROM words individually.
 */
#define OG_DEV_BASE 0xE22C3E80u
#define OG_DEV_STRIDE 0x57Cu
#define OG_DEV_COUNT 32u
#define OG_DEV_SIZE (OG_DEV_COUNT * OG_DEV_STRIDE)
#define OG_DEV_REC_IDX 19u
#define OG_DEV_LIT 0xE021370Cu

#define OG_MD_COPY_BASE 0xE22D9D30u
#define OG_MD_LIT_STOCK 0xE22D9D50u
#define OG_MD_LIT_OFF 0x20u
#define OG_MD_REC0_OFF 0x30u
#define OG_MD_SIZE 0x1428u
#define OG_MD_LIT 0xE02138A8u

static uint32_t ogate_gcd(uint32_t a, uint32_t b) {
  while (b != 0u) {
    uint32_t t = a % b;
    a = b;
    b = t;
  }
  return a ? a : 1u;
}

static void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH);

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

static void ogate_scaler_apply(void *priv, int delta) {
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
static void ogate_scaler_upgrade_inh(void) {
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
static void ogate_enclevel_apply(void *priv, int delta) {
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
#define OG_ENCSZ_TBB 0xE05CF0ACu
#define OG_ENCSZ_TBB_OLD 0x10230D23u /* idx2=23 idx3=0D idx4=23 idx5=10 */
#define OG_ENCSZ_TBB_NEW                                                       \
  0x0D230D23u /* idx5 10 -> 0D : UHD joins the 0C4 body */
#define OG_ENCSZ_S2 0xE05CF0C4u
#define OG_ENCSZ_S2_OLD 0x5080F44Fu /* mov.w r0,#4096 */
#define OG_ENCSZ_S4 0xE05CF0C8u
#define OG_ENCSZ_S4_OLD 0xF44FE001u
#define OG_ENCSZ_S5 0xE05CF0CCu
#define OG_ENCSZ_S5_OLD 0x60086070u
#define OG_ENCSZ_S6 0xE05CF0D0u
#define OG_ENCSZ_S6_OLD 0xBD706014u
#define OG_ENCSZ_S6_NEW 0xBD70BD70u

static int og_encsz_applied;
static int og_orcap_applied;
static int og_devpath_applied;
static int og_orcactrl_applied;
static int og_sblob_applied;
static int og_ae_applied;
static int og_canvas_applied;
static int og_postdev_applied;
static int og_timing_applied;
static int og_sapall_applied;
static int og_mvraw_applied;
static int og_sapio_applied;
static int og_obi_applied;
static int og_shditg_applied;
static int og_cshd_applied;
static int og_mnav_applied;
static uint8_t *og_post_copy;
static uint8_t *og_crop_copy;
static uint8_t *og_mvraw_copy;
static uint8_t *og_sapio_copy;
static uint8_t *og_obi_copy;
static uint8_t *og_devpath_copy;
static volatile int og_sblob_pending;
static volatile int og_slot_pending;
static volatile int og_apply_pending;
static volatile int og_defer_revert;
static int og_hivtbl_applied;
static int og_armed_valid;
static int og_allow_hfr;
static int og_hfr_10bit;   /* preset riêng cho 10-bit 4K50: dùng M1 106.25 MiB */
static int og_force_sblob;
static int og_armed_crop;
static int og_armed_res;
static int og_armed_fps;
static volatile int og_mode_changed;
static uint32_t og_mnav_obj;
static int og_applied_th;
/* ogate_layout_id() of the preset that is live, 0 = none. Several presets
 * share a height (2560) but not the buffer/timing layout. */
static int og_applied_layout;

static int ogate_want_sblob(void) {
  return (og_slot_mode == 2 || og_force_sblob);
}

/* Which buffer/timing layout the current preset flags ask for. */
static int ogate_layout_id(void) {
  if (ogate_want_sblob())
    return 2;
  if (!og_allow_hfr)
    return 1;
  return og_hfr_10bit ? 4 : 3;
}

/* ROM pages and encoder tables must not change under a running recording.
 * Call before touching any preset flag. */
static int ogate_refuse_recording(const char *what) {
  char b[64];
  if (!RECORDING)
    return 0;
  snprintf(b, sizeof(b), "%s: refused while RECORDING\n", what);
  ogate_log(b);
  NotifyBox(3000, "OG: Stop recording first");
  return 1;
}

static void ogate_arm_mode_snapshot(void) {
  og_armed_crop = video_mode_crop;
  og_armed_res = video_mode_resolution;
  og_armed_fps = video_mode_fps;
  og_mode_changed = 0;
  og_armed_valid = 1;
}

static void ogate_encsize2_apply(void *priv, int delta) {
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
#define OG_LIVE_LO 0x0033E000u
#define OG_LIVE_HI 0x0033F000u
#define OG_LIVE_W1_OLD 0x0D2816C8u /* 5832 x 3368 */
#define OG_LIVE_W1_NEW 0x0FA016C8u /* 5832 x 4000 */
#define OG_LIVE_W2_OLD 0x0D281518u /* 5400 x 3368 */
#define OG_LIVE_W2_NEW 0x0FA01518u /* 5400 x 4000 */

static int og_live_applied;
static uint32_t og_live_addr[8];
static uint32_t og_live_old[8];
static int og_live_n;

static void ogate_live_apply(void *priv, int delta) {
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
#define OG_ENC_LIVE_LO 0x00023200u
#define OG_ENC_LIVE_HI 0x00024000u
#define OG_ENC_LIVE_W 3840u
#define OG_ENC_LIVE_H 2160u

static int og_enclive_applied;
static uint32_t og_enclive_addr[16];
static uint32_t og_enclive_old[16];
static int og_enclive_n;

static void ogate_encsize_live_apply(void *priv, int delta) {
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
static void ogate_record_ram_write(uint32_t *addrs, uint32_t *olds, int *n,
                                   int max_n, uint32_t addr, uint32_t oldv) {
  int j;
  for (j = 0; j < *n; j++)
    if (addrs[j] == addr)
      return;
  if (*n < max_n) {
    addrs[*n] = addr;
    olds[*n] = oldv;
    (*n)++;
  }
}

static void ogate_live_repatch(void) {
  uint32_t a, th;

  if (!og_live_armed)
    return;
  th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);

  /* Patch #10: live RAM 3840x2160 pairs -> 3840xth.
   * Stop 8 bytes early: the body reads both [a] and [a+4]. */
  for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u) {
    if (*(volatile uint32_t *)(uintptr_t)a == OG_ENC_LIVE_W &&
        *(volatile uint32_t *)(uintptr_t)(a + 4u) == OG_ENC_LIVE_H) {
      ogate_record_ram_write(og_enclive_addr, og_enclive_old, &og_enclive_n, 16,
                             a + 4u, OG_ENC_LIVE_H);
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
      ogate_record_ram_write(og_live_addr, og_live_old, &og_live_n, 8, a, v);
      og_live_applied = 1;
      *(volatile uint32_t *)(uintptr_t)a = nv;
      ogate_clean_ram_u32(a);
    }
  }
}

static void ogate_mnav_recheck(void);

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

#define OG_BGMT_MENU 0x0Cu
static int og_auto_return_lv;
static int og_safe_ticks;
static volatile int og_rec_log_pending;
static int og_was_rec;
static int og_rec_secs;
static int og_post_rec_dump;
static int og_post_rec_ticks;

static void ogate_log_rec_tick(int sec);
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
#define OG_MRR_CTX_PTR  0x00015D64u
#define OG_H5_MAGIC     0x63764931u /* literal 0xE076FB40 */
#define OG_H11_MAGIC    0x72654932u /* literal 0xE076FFEC (0x72654931) + 1 */
static int ogate_ram_ptr_ok(uint32_t p);
static volatile int og_rec_idx;   /* REC number since boot, bumped on the RECORDING rising edge */
static volatile int og_rec_live;  /* og_rec_idx already counted for the current REC          */
static char og_rs0_str[300];      /* HEAP RS0 line, survives a crash in every dump header     */
static char og_rs0_hud[112];      /* short RS0 summary for the LCD HUD                         */
static char og_cv_sum[112];       /* "CvFull r=.. img=x/ring prm=y/cme" (CVFULL detector)       */

static uint32_t ogate_rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }

/* Count a new REC exactly once, whichever of the 1 Hz CBR and the 40 ms watchdog sees the
 * RECORDING edge first. */
static void ogate_rec_track(void) {
  uint32_t fl = cli();
  if (RECORDING && !og_rec_live) {
    og_rec_live = 1;
    og_rec_idx++;
  } else if (!RECORDING && og_rec_live) {
    og_rec_live = 0;
  }
  sei(fl);
}

static const char *ogate_heap_read(uint32_t suite, uint32_t refc, uint32_t h,
                                   uint32_t magic_ok, uint32_t *m,
                                   uint32_t *u, uint32_t *s, uint32_t *b) {
  *m = ogate_ram_ptr_ok(h) ? ogate_rd32(h) : 0u; /* raw word, also after free */
  *u = *s = *b = 0u;
  if (suite == 0u || refc == 0u)
    return "FREED";
  if (!ogate_ram_ptr_ok(h))
    return "BADP";
  *u = ogate_rd32(h + 4u);
  *s = ogate_rd32(h + 8u);
  *b = ogate_rd32(h + 0x10u);
  return *m == magic_ok ? "OK" : "MAG?";
}

static void ogate_blk_line(const char *lbl, const char *tag, uint32_t obj, int nblk) {
  char b[200];
  int i, n;
  /* The partition object is a ROM template (0xE0F3F7C8 for the 0x6B Suite A, 0xE0F3FB28 for
   * the 0x80 one), not RAM, so the RAM guard rejected it and BLK always printed "none". Read-only
   * access is fine for the ROM template; block count is at +4 (cap the loop at nblk). */
  int readable = ogate_ram_ptr_ok(obj) ||
                 (obj >= 0xE0000000u && obj < 0xE4000000u);
  if (obj == 0u || !readable) {
    snprintf(b, sizeof(b), "%s %s r=%d obj=%x none\n", lbl, tag, (int)og_rec_idx,
             (unsigned)obj);
    ogate_log_ram(b);
    return;
  }
  {
    int cnt = (int)ogate_rd32(obj + 4u);
    snprintf(b, sizeof(b), "%s %s r=%d obj=%x n=%d", lbl, tag, (int)og_rec_idx,
             (unsigned)obj, cnt);
    if (cnt > 0 && cnt < nblk)
      nblk = cnt;
  }
  n = (int)strlen(b);
  for (i = 0; i < nblk && n < 150; i++) {
    uint32_t e = obj + (uint32_t)i * 24u;
    snprintf(b + n, sizeof(b) - (size_t)n, " %d:p=%x b=%x s=%x", i,
             (unsigned)ogate_rd32(e + 8u), (unsigned)ogate_rd32(e + 0x10u),
             (unsigned)ogate_rd32(e + 0x18u));
    n = (int)strlen(b);
  }
  if (n < (int)sizeof(b) - 2) {
    b[n++] = '\n';
    b[n] = '\0';
  } else {
    b[sizeof(b) - 2] = '\n';
    b[sizeof(b) - 1] = '\0';
  }
  ogate_log_ram(b);
}

/* Formats the HEAP line into line[] (and a short HUD form into shrt[] if given), logs it to
 * RAM, and with blk!=0 also the BLK (Suite A, blocks 0..3) and BLKB (Suite B, blocks 0..2)
 * partition tables. */
static void ogate_heap_snap_ex(const char *tag, int blk, char *line, int cap,
                               char *shrt, int scap) {
  uint32_t ctx = ogate_rd32(OG_MRR_CTX_PTR);

  if (!ogate_ram_ptr_ok(ctx)) {
    snprintf(line, (size_t)cap, "HEAP %s r=%d t=%d ctx=%x INVALID\n", tag,
             (int)og_rec_idx, (int)get_ms_clock(), (unsigned)ctx);
    ogate_log_ram(line);
    if (shrt)
      snprintf(shrt, (size_t)scap, "%s r=%d ctx INVALID", tag, (int)og_rec_idx);
    return;
  }
  {
    uint32_t refA = ogate_rd32(ctx + 0x0Cu);
    uint32_t refB = ogate_rd32(ctx + 0x18u);
    uint32_t sA = ogate_rd32(ctx + 0x38u);
    uint32_t sB = ogate_rd32(ctx + 0x3Cu);
    uint32_t b5sz = ogate_rd32(ctx + 0x74u);
    uint32_t b11sz = ogate_rd32(ctx + 0xA4u);
    uint32_t m5, u5, s5, ba5, m11, u11, s11, ba11;
    const char *st5 = ogate_heap_read(sA, 1u, ogate_rd32(ctx + 0x13Cu), OG_H5_MAGIC,
                                      &m5, &u5, &s5, &ba5);
    const char *st11 = ogate_heap_read(sB, refB, ogate_rd32(ctx + 0x154u), OG_H11_MAGIC,
                                       &m11, &u11, &s11, &ba11);
    snprintf(line, (size_t)cap,
             "HEAP %s r=%d t=%d ctx=%x refA=%d refB=%d sA=%x sB=%x m5=%x m11=%x "
             "b5sz=%x b11sz=%x h5=%s h5u=%x h5s=%x h5b=%x h11=%s h11u=%x h11s=%x h11b=%x\n",
             tag, (int)og_rec_idx, (int)get_ms_clock(), (unsigned)ctx, (int)refA,
             (int)refB, (unsigned)sA, (unsigned)sB, (unsigned)m5, (unsigned)m11,
             (unsigned)b5sz, (unsigned)b11sz, st5, (unsigned)u5, (unsigned)s5,
             (unsigned)ba5, st11, (unsigned)u11, (unsigned)s11, (unsigned)ba11);
    ogate_log_ram(line);
    if (shrt)
      snprintf(shrt, (size_t)scap, "%s r=%d h5=%s u=%x s=%x b5sz=%x h11=%s u=%x s=%x",
               tag, (int)og_rec_idx, st5, (unsigned)u5, (unsigned)s5,
               (unsigned)b5sz, st11, (unsigned)u11, (unsigned)s11);
    if (blk) {
      ogate_blk_line("BLK", tag, sA, 4);
      ogate_blk_line("BLKB", tag, sB, 3);
    }
  }
}

static void ogate_heap_snap(const char *tag)
{
  char b[300];
  /* the partition tables only on the snapshots the plan reads them from, so the rolling
   * 16 KB ogate_buf does not lose the HEAP lines of earlier clips as fast */
  int blk = !strcmp(tag, "RS1") || !strcmp(tag, "ST1") || !strcmp(tag, "IDLE") ||
            !strcmp(tag, "CVF");
  ogate_heap_snap_ex(tag, blk, b, (int)sizeof(b), NULL, 0);
}

static void ogate_heap_snap_menu(void *priv, int delta) {
  char b[300], h[112];
  (void)priv;
  (void)delta;
  ogate_heap_snap_ex("IDLE", 1, b, (int)sizeof(b), h, (int)sizeof(h));
  if (!RECORDING)
    ogate_log_flush(0);
  NotifyBox(5000, "%s", h);
}

static void ogate_dm_rec_mark(const char *tag, int sec);
static void ogate_dm_auto_dump(void);
static void ogate_dm_config_classes(int diag);
static void ogate_heap_snap(const char *tag);
static void ogate_hfrflag_apply(void *priv, int delta);
/* Canon's REC path logs from MovieRecorder ("mvr..."/[MR]) and CameraController. The
 * keypress CBR is proven not to see the REC event in movie LiveView, and a REC that fails
 * before RECORDING rises leaves no other signal, so scan the newest ring slots for those
 * message bodies instead. Called from the 200 ms watchdog while armed. */
#define OG_DM_OBJ_PTR 0x00004D80u

static int ogate_ram_ptr_ok(uint32_t p);
static int ogate_dm_find_rec_attempt(uint32_t task_ring, int newest,
                                     uint32_t min_seq)
{
    uint32_t sub_idx;

    if (!ogate_ram_ptr_ok(task_ring) ||
        *(volatile uint32_t *)(uintptr_t)task_ring != 0x4157554Bu)
        return 0;
    for (sub_idx = 0u; sub_idx < 2u; sub_idx++) {
        uint32_t sub = task_ring + 8u + sub_idx * 60u;
        uint32_t buf_ofs = *(volatile uint32_t *)(uintptr_t)(sub + 0u);
        uint32_t rcap = *(volatile uint32_t *)(uintptr_t)(sub + 8u);
        uint32_t start = *(volatile uint32_t *)(uintptr_t)(sub + 12u);
        uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(sub + 16u);
        uint32_t base, n, newest_idx, i;

        if (rcap == 0u || rcap > 32768u || cnt == 0u || buf_ofs >= 0x10000000u)
            continue;
        base = task_ring + buf_ofs;
        if (!ogate_ram_ptr_ok(base) || base + rcap * 80u >= 0x40000000u)
            continue;
        n = cnt < rcap ? cnt : rcap;
        if (newest > 0 && n > (uint32_t)newest)
            n = (uint32_t)newest;
        newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
        for (i = 0; i < n; i++) {
            uint32_t slot = base + ((newest_idx + rcap - i) % rcap) * 80u;
            uint32_t seq = *(volatile uint32_t *)(uintptr_t)(slot + 0u);
            const char *m = (const char *)(uintptr_t)(slot + 11u);
            int k;
            if (min_seq != 0u && (int32_t)(seq - min_seq) <= 0)
                break;
            /* match "mvr", "MovieRec", "RecStart", "MVR_", "MP4W_", or "CODEC"
             * (avoid "RecS" which false-matches "[APROC] AprocCtrl_RecStreamInfoCBR") */
            for (k = 0; k < 56; k++) {
                char c = m[k];
                if (c == 0)
                    break;
                if ((c == 'm' && m[k+1] == 'v' && m[k+2] == 'r') ||
                    (c == 'M' && m[k+1] == 'o' && m[k+2] == 'v' && m[k+3] == 'i' &&
                     m[k+4] == 'e' && m[k+5] == 'R' && m[k+6] == 'e' && m[k+7] == 'c') ||
                    (c == 'R' && m[k+1] == 'e' && m[k+2] == 'c' && m[k+3] == 'S' &&
                     m[k+4] == 't' && m[k+5] == 'a' && m[k+6] == 'r' && m[k+7] == 't') ||
                    (c == 'M' && m[k+1] == 'V' && m[k+2] == 'R' && m[k+3] == '_') ||
                    (c == 'M' && m[k+1] == 'P' && m[k+2] == '4' && m[k+3] == 'W' &&
                     m[k+4] == '_') ||
                    (c == 'C' && m[k+1] == 'O' && m[k+2] == 'D' && m[k+3] == 'E' &&
                     m[k+4] == 'C'))
                    return 1;
            }
        }
    }
    return 0;
}

static uint32_t ogate_ring_newest_seq(uint32_t task_ring)
{
    uint32_t sub_idx, best = 0u;

    if (!ogate_ram_ptr_ok(task_ring) ||
        *(volatile uint32_t *)(uintptr_t)task_ring != 0x4157554Bu)
        return 0u;
    for (sub_idx = 0u; sub_idx < 2u; sub_idx++) {
        uint32_t sub = task_ring + 8u + sub_idx * 60u;
        uint32_t buf_ofs = *(volatile uint32_t *)(uintptr_t)(sub + 0u);
        uint32_t rcap = *(volatile uint32_t *)(uintptr_t)(sub + 8u);
        uint32_t start = *(volatile uint32_t *)(uintptr_t)(sub + 12u);
        uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(sub + 16u);
        uint32_t base, newest_idx, slot, seq;

        if (rcap == 0u || rcap > 32768u || cnt == 0u || buf_ofs >= 0x10000000u)
            continue;
        base = task_ring + buf_ofs;
        if (!ogate_ram_ptr_ok(base) || base + rcap * 80u >= 0x40000000u)
            continue;
        newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
        slot = base + newest_idx * 80u;
        seq = *(volatile uint32_t *)(uintptr_t)(slot + 0u);
        if (best == 0u || (int32_t)(seq - best) > 0)
            best = seq;
    }
    return best;
}

static uint32_t ogate_dm_newest_seq(void)
{
    uint32_t dm_obj = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;

    if (!ogate_ram_ptr_ok(dm_obj))
        return 0u;
    return ogate_ring_newest_seq(*(volatile uint32_t *)(uintptr_t)(dm_obj + 16u));
}

static void ogate_livedm_flush(const char *reason, int max_task, int max_isr);
static int og_slot_applied;   /* forward declaration; real definition further down */
/* One-shot window for a REC press that never reaches RECORDING ("record failed"):
 * the normal auto-dump only fires on a RECORDING -> idle transition, so a failed
 * attempt left no dump at all. The menu arms this, the CBR counts it down, and if the
 * body is still not recording when it expires the ring is flushed on purpose. */
static int og_dm_arm_window;
static int og_dm_diag;          /* thresholds currently all-level-1 */
static int og_dm_dump_pending;  /* ring frozen, waiting for a safe point to dump */
/* REC-failure capture: the freeze must be anchored to the REC KEYPRESS, not to when
 * the menu item was pressed, otherwise the ring is frozen before REC is even pressed.
 * The keypress CBR sees the Canon REC/BGMT event (0x2D), the watchdog (200 ms) does the
 * freeze itself and writes a dedicated DMFAIL_<n>.LOG, because ogate_safe_point() is
 * false for the whole movie LiveView and a pending dump would never run. */
static int og_dm_recwatch;         /* armed, waiting for the REC key            */
/* 4K50/60p only ROM-proven difference on the record path: encdrwrapSetH26XEncodeParam
 * (0xE05ACEE4) writes [CVramParam+0x78] = 0x67 when the width is 3840/4096 AND fps is
 * 50000/60000 (0xE05ACFE8..E05AD032); at 24/25/30p the same field is 0. Stock only ever
 * pairs that flag with 2160 lines. Forcing it to 0 makes 50p take the same encode-param
 * path as the working 25p, which is the decisive experiment from
 * analysis/CLAUDE_4K50_REC_ROUND3.md section 5.2. */
static int og_hfr_flag_applied;
static void ogate_hfrflag_apply(void *priv, int delta) {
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
static uint32_t og_dm_press_ms;    /* get_ms_clock() at arm time                */
static uint32_t og_dm_arm_seq;     /* newest TASK seq at arm time               */
static uint32_t og_dm_attempt_ms;  /* get_ms_clock() when REC attempt seen      */
static int og_dm_rec_seen;         /* RECORDING became 1 after the key          */
static const char *og_dm_out_path; /* NULL = LIVE_DM.LOG                        */
static uint32_t og_dm_key_log_until;   /* key-event probe deadline (ms)         */
static volatile int og_wd_running;
static volatile int og_wd_stop;
static volatile int og_hud_active;
static uint32_t og_hud_arm_seq;
static uint32_t og_hud_start_ms;
static void ogate_wd_task(void *unused);
static void ogate_wd_ensure(void);

static void ogate_dm_arm(void);

static void ogate_auto_cycle_lv(void) {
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
static void ogate_run_boot_hooks(void);
static int ogate_boot_hooks_pending;
static int ogate_boot_hook_ticks;

/* Open Gate is all or nothing: 2560-row output on stock encoder buffers, or
 * 4120-row RAW pipe settings on the stock 3496-row slot, must never be left
 * behind. Undo everything now, or at the next safe point if LiveView or REC
 * started meanwhile (ogate_repatch_cbr handles og_defer_revert). */
static void ogate_enable_abort(const char *step) {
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
static int ogate_sensor_check(void) {
  if (og_slot_applied || og_sblob_applied || og_slot_pending ||
      og_sblob_pending)
    return 1;
  ogate_enable_abort("sensor");
  return 0;
}

static unsigned int ogate_repatch_cbr(unsigned int ctx) {
  (void)ctx;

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
  if (og_armed_valid && is_movie_mode() &&
      (video_mode_crop != 0 || video_mode_resolution != 0 ||
       video_mode_fps > (og_allow_hfr ? 60 : 30))) {
    og_mode_changed = 1;
  }
  if (og_mode_changed && ogate_safe_point()) {
    og_mode_changed = 0;
    og_armed_valid = 0;
    ogate_log("auto-revert: video mode changed\n");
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
    og_defer_revert = 0;
    og_auto_return_lv = 0;
    og_safe_ticks = 0;
    ogate_revert_impl(1);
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
  if (og_rec_log_pending && !RECORDING) {
    og_rec_log_pending = 0;
    ogate_log_rec_tick(0);
  }
  ogate_live_repatch();
  return 0;
}

/* RAW keypress hook: re-apply the live RAM values on the REC press itself, so
 * the encoder cannot read a value Canon rebuilt a moment earlier. Always
 * returns 1 (pass) - this module must never swallow a button. */
#define OG_BGMT_REC 0x2Du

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

  if (ev && ev->param == OG_BGMT_REC) {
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
#define OG_ORCAP_H 0xE017E888u
#define OG_ORCAP_H_OLD 0x6107F44Fu /* mov.w r1,#2160 */

static void ogate_orcaparam_apply(void *priv, int delta) {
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
#define OG_ORCAC_TBB 0xE09D1C08u
#define OG_ORCAC_TBB_OLD 0x17241224u
#define OG_ORCAC_TBB_NEW 0x17240F24u
#define OG_ORCAC_C20 0xE09D1C20u
#define OG_ORCAC_C20_OLD 0xF44FBD70u
#define OG_ORCAC_C24 0xE09D1C24u
#define OG_ORCAC_C24_OLD 0xE0015080u
#define OG_ORCAC_C28 0xE09D1C28u
#define OG_ORCAC_C28_OLD 0x6070F44Fu
#define OG_ORCAC_C2C 0xE09D1C2Cu
#define OG_ORCAC_C2C_OLD 0x60136008u
#define OG_ORCAC_C2C_NEW 0xBD706010u
#define OG_MOVREC1_H 0xE07BCDE0u
#define OG_MOVREC1_H_OLD 0x6207F44Fu
#define OG_MOVREC2_LO 0xE07BD134u
#define OG_MOVREC2_LO_OLD 0xF44F5A87u
#define OG_MOVREC2_HI 0xE07BD138u
#define OG_MOVREC2_HI_OLD 0xF44F6207u
#define OG_DEVIO_H 0xE0B84F24u
#define OG_DEVIO_H_OLD 0x6407F44Fu

#define OG_ORCADISP_1_ADDR                                                     \
  0xE09E7A88u /* word aligned cmp.w r1, #2160                 */
#define OG_ORCADISP_2_ADDR                                                     \
  0xE09E8154u /* aligned word spanning hi16(cmp) + bne.n ..160 */
#define OG_ORCADISP_1_OLD                                                      \
  0x6F07F5B1u /* cmp.w r1, #2160                              */
#define OG_ORCADISP_2_OLD                                                      \
  0xD1036F07u /* u32 @0xE09E8154 = [..154]=6F07 [..156]=D103  */
#define OG_ORCADISP_2_HI                                                       \
  0xD1030000u /* preserve bne.n 0xE09E8160 at 0xE09E8156      */
static int og_orcadisp_applied = 0;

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

static void ogate_orcactrl_apply(void *priv, int delta) {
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
#define OG_R8_CMOS_PTR 0x00009384u
#define OG_R8_DIGIC_PTR 0x00009388u

struct og_digic_cell {
  uint32_t off, reg, stock, val;
};
static const struct og_digic_cell og_r8_digic_cells[7] = {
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
#define OG_R8_CMOS_ROWS_OFF 0x43B0u
#define OG_R8_CMOS_ROWS_OLD 0x03690001u
#define OG_R8_CMOS_ROWS_NEW 0x04050001u

struct og_cmos_cell {
  uint32_t off, stock, val;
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

static int ogate_ram_ptr_ok(uint32_t v) {
  uint32_t p = v & ~0x40000000u;
  return p >= 0x00010000u && p < 0x20000000u;
}

/* Safe point: never hot-patch while H.264 recording is active.
 * Outside REC, allow immediate 1-click apply/revert from the ML menu. */
static int ogate_safe_point(void) {
  /* Never apply 62 ROM/RAM patches + SGI CPU1 stops while Movie LiveView is
   * actively streaming (starves Prima::SensorDriverState INT-10h, miss=52).
   * Safe in Photo mode, PLAY mode, or Canon MENU (lv==0). */
  return !RECORDING && !(is_movie_mode() && lv);
}

static void ogate_restore_blobs_ram(void) {
  int i;
  if (ogate_ram_ptr_ok(og_sblob_digic)) {
    for (i = 0; i < 7; i++) {
      uint32_t da = og_sblob_digic + og_r8_digic_cells[i].off + 4u;
      *(volatile uint32_t *)(uintptr_t)da = og_sblob_digic_orig[i]
                                                ? og_sblob_digic_orig[i]
                                                : og_r8_digic_cells[i].stock;
      ogate_clean_ram_u32(da);
    }
  }
  if (ogate_ram_ptr_ok(og_sblob_cmos)) {
    for (i = 0; i < 9; i++) {
      uint32_t ca = og_sblob_cmos + og_r8_cmos_cells[i].off;
      *(volatile uint32_t *)(uintptr_t)ca = og_r8_cmos_cells[i].stock;
      ogate_clean_ram_u32(ca);
    }
  }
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

static void ogate_sensor_blob_apply(void *priv, int delta) {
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
#define OG_CELL_MERGE_GAP 0x100u

static int ogate_apply_cells(const struct og_ae_cell *cells, int count,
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

static void ogate_unpatch_addrs(const uint32_t *addrs, int n) {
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
static uint32_t og_ae_paddrs[14];
static int og_ae_np;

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
static uint32_t og_canvas_paddrs[3];
static int og_canvas_np;

static void ogate_canvas_apply(void *priv, int delta) {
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
#define OG_POST_SLOTS_N 5
static const uint32_t og_post_slots[OG_POST_SLOTS_N] = {
    0x0003D1C4u, 0x0003D1C8u, 0x0003D1CCu, 0x0003D1D4u, 0x0003D1D8u};
static const uint32_t og_post_stock[OG_POST_SLOTS_N] = {
    0xE22636C4u, 0xE22637D4u, 0xE22638E4u, 0xE22656A4u, 0xE22657B4u};
static const uint32_t og_crop_stock[2] = {0xE2262FE4u, 0xE2263444u};
#define OG_POST_REC_LEN 0x110u
#define OG_CROP_LEN 0xA0u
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
struct og_lv_win_row {
  uint32_t addr;
  uint16_t win_w, area_h, y_pad;
  uint32_t stk_h, stk_y;
};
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

static void ogate_lv_win_revert(void) {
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

static void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH) {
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

static void ogate_postdev_apply(void *priv, int delta) {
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
  ogate_lv_win_apply(th);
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
static uint32_t og_encpool_paddrs[24];
static int og_encpool_np;

static void ogate_encpool_apply(void *priv, int delta) {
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
static uint32_t og_timing_paddrs[16];
static int og_timing_np;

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
static uint32_t og_sapall_paddrs[26];
static int og_sapall_np;
static uint32_t og_hivtbl_paddrs[4];
static int og_hivtbl_np;

/* Prima::HivshdPath.c @ 0xE0D75E66 ("imcg_sap_hivshd_bypass"):
 *   RAM 0x00021F3C (0x00021F34 + 8) = 1 bypasses HIVSHD vertical shading (0 ROM
 * slots). */
#define OG_HIVSHD_BYPASS_RAM 0x00021F3Cu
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

static void ogate_hivshd_bypass_revert(void) {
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
#define OG_ORBIT_RAM_REG0 0x0002269Cu /* 0xD24148C8 */
#define OG_ORBIT_RAM_VAL0 0x000226A0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_RAM_REG1 0x000226ACu /* 0xD24148D0 */
#define OG_ORBIT_RAM_VAL1 0x000226B0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_STOCK_SZ 0x0DA7182Fu /* 3495 x 6191 */
#define OG_ORBIT_FULL_SZ 0x1017182Fu  /* 4119 x 6191 */
static int og_orbit_ram_patched;

static void ogate_orbit_ram_revert(void) {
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
#define OG_MVRAW_LO 0xE22434E0u
#define OG_MVRAW_HI 0xE2246300u
#define OG_MVRAW_LEN (OG_MVRAW_HI - OG_MVRAW_LO)
#define OG_MVRAW_LIT 0xE0C0BA50u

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
#define OG_SAPIO_TBL 0xE1F6C6C8u
#define OG_SAPIO1_TBL 0xE1F6CAC4u
#define OG_SAPIO_CNT 50u
#define OG_SAPIO_LEN (OG_SAPIO_CNT * 12u)
#define OG_SAPIO_LIT 0xE0BE26D0u
#define OG_SAPIO1_LIT 0xE0BE26D4u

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
#define OG_OBI_TBL 0xE222C83Cu
#define OG_OBI_CNT 86u
#define OG_OBI_LEN (OG_OBI_CNT * 8u)
#define OG_OBI_LIT 0xE0CB40C4u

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
#define OG_SHDITG_BASE 0xE22AB9B0u
#define OG_SHDITG_LEN 1432u
#define OG_SHDITG_LIT 0xE0CC3138u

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
static uint32_t og_cshd_paddrs[2];
static int og_cshd_np;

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
#define OG_MNAV_PTR 0x000088BCu
#define OG_MNAV_M7_OFS 0x1388u
#define OG_MNAV_E00_OFS (OG_MNAV_M7_OFS + 0x00u * 16u)
#define OG_MNAV_E01_OFS (OG_MNAV_M7_OFS + 0x01u * 16u)
#define OG_MNAV_E12_OFS (OG_MNAV_M7_OFS + 0x12u * 16u)
#define OG_MNAV_E00_SZ_OLD 0x02A70000u
#define OG_MNAV_E00_SZ_NEW 0x02800000u /* 40.00M x 2 = 80.00M in reg 3 */
#define OG_MNAV_E00_CNT_OLD 3u
#define OG_MNAV_E00_CNT_NEW 2u
#define OG_MNAV_E01_SZ_OLD 0x00CC0000u
#define OG_MNAV_E01_SZ_NEW 0x00F00000u
#define OG_MNAV_E01_CNT_OLD 3u
#define OG_MNAV_E01_CNT_NEW 2u
#define OG_MNAV_E01_R3_OFS 0x05000000u /* 15.00M x 3 = 45.00M in reg 3 (end 0x07D00000 <= 0x07F50000) */
#define OG_MNAV_E12_OFS_OLD 0x02640000u
#define OG_MNAV_E12_OFS_NEW 0x01E00000u
#define OG_MNAV_E12_R4_OFS 0x00000000u /* 23.625M x 3 = 70.875M in reg 4 (end 0x046E0000 <= 0x04D55300) */
#define OG_MNAV_E12_R4_CNT 3u
#define OG_MNAV_E12_SZ_OLD 0x0138A980u
#define OG_MNAV_E12_SZ_NEW 0x017A0000u

static const struct {
  const char *name;
  uint32_t ofs;
} og_mnav_subs[10] = {
    {"m5", 0x02A8u},  {"m10", 0x0578u}, {"m4", 0x0848u}, {"m1", 0x0B18u},
    {"mM3", 0x0DE8u}, {"m2", 0x10B8u},  {"m7", 0x1388u}, {"m8", 0x1658u},
    {"m6", 0x1928u},  {"m9", 0x1BF8u},
};
static uint8_t og_mnav_kind[10]; /* 0=none, 1=CaseA(e01 sz/cnt + e12 ofs/sz),
                                    2=CaseB(e12 cnt 3->2 + sz),
                                    4=Case4(e00 40Mx2 + e01 r3:15Mx3 + e12 r4:23.6Mx3) */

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

  if (r00 == 3u && o00 == 0u && s00 == OG_MNAV_E00_SZ_OLD &&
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

static void ogate_mnav_recheck(void) {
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
#define OG_DEVPATH_BASE 0xE1042D58u
#define OG_DEVPATH_PROD_BASE 0xE104B228u
#define OG_DEVPATH_CNT 85u
#define OG_DEVPATH_STRIDE 0x190u
#define OG_DEVPATH_LEN (OG_DEVPATH_CNT * OG_DEVPATH_STRIDE)
#define OG_DEVPATH_LIT0 0xE074D6D8u
#define OG_DEVPATH_LIT1 0xE074DAD4u
#define OG_DEVPATH_LIT2 0xE0173154u
#define OG_DEVPATH_LIT3 0xE01733A8u

static void ogate_devpath_apply(void *priv, int delta) {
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
#define OG_SLOT_ROW6_ADDR 0xE1393CB4u
#define OG_SLOT_ROW6_OLD 6u
#define OG_SLOT_ROW6_NEW 0u
#define OG_SLOT_ROW13_ADDR 0xE1393CD0u
#define OG_SLOT_ROW13_OLD 6u
#define OG_SLOT_ROW13_NEW 0u

#define OG_DAFMODE_W0_ADDR 0xE0C2277Cu
#define OG_DAFMODE_W0_OLD 0xD03B2833u
#define OG_DAFMODE_W0_NEW 0xD0392833u
#define OG_DAFMODE_W1_ADDR 0xE0C227A4u
#define OG_DAFMODE_W1_OLD 0x3F35373Fu
#define OG_DAFMODE_W1_NEW 0x3F35353Fu

#define OG_DAFCAP_MAIN_BASE 0xE1397E48u
#define OG_DAFCAP_MAIN_CNT 85u
#define OG_DAFCAP_FACT_BASE 0xE1398244u
#define OG_DAFCAP_FACT_CNT 93u
#define OG_DAFCAP_MAIN_LIT 0xE0731A14u
#define OG_DAFCAP_FACT_LIT 0xE07318B0u

/* Remap 0xE0C22778 (called via 0xE0731454) daf_mode 4 -> 2 for all 8 row 13
 * modes (27, 35, 42, 51, 54, 88, 89, 92). In ImageSequenceParam.c, slot 0
 * maps to row 1 (0xE0B7067E), where col 4 has 0xFFFFFFFF sentinels (assert at
 * line 1757) while col 2 is Canon's factory 3:2 LV table (zero sentinels).
 * All 7 words span 116 bytes on page 0xE0C20000 (gap <= 36B < 0x100) and
 * merge into 1 MAX_PATCHES slot via ogate_apply_cells(..., is_insn=1). */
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
static uint32_t og_dafcap_paddrs[2];
static int og_dafcap_np;
static uint32_t og_slot_paddrs[2];
static int og_slot_np;
static uint32_t og_dafmode_paddrs[1];
static int og_dafmode_np;
static int og_slot_applied;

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
}

/* Direction A entry point: RAW pipe first
 * (OutImageSize/AE/SAP/MvRaw/SapIO/OBI/ MNav/scaler), then move row 13 onto
 * factory Slot #0.  Nothing in the CMOS or DIGIC RAM blobs is written, so
 * Canon's SYNGEN1 (INT-10h) phase stays stock.
 */
static void ogate_slot0_apply(void *priv, int delta) {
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
static int og_dm_armed;


static int ogate_dm_ready(void) {
  uint32_t p = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
  return ogate_ram_ptr_ok(p);
}

static void ogate_dm_config_classes(int diag) {
  uint32_t dm_obj = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
  int i;
  uint32_t o;

  if (!ogate_ram_ptr_ok(dm_obj))
    return;
  /* DryosDebugMsg (0xE086A8D8) drops a message when table[class*3] > (level & 15)
   * and stores it when table[class*3] <= (level & 15).
   * diag mode (REC capture): raise global threshold to 6 so LV/AE/ISP/opeMemLib level 1-5
   * spam cannot wrap the 1636-entry ring, while keeping every ERROR/ASSERT/IBusMem (>=6)
   * and opening full level-0 traces for MR(33), MR_MOV(34), LVENCO(190), ICODEC(223) plus
   * level-3+ milestones for LVGMT(146), ISCHEPATH(199), IMGSCHE(203).
   * Write the RAM table directly without calling dmstore(255, ...) afterward, which
   * would overwrite the per-class settings. */
  if (diag) {
    for (i = 0; i < 256; i++)
      *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + (uint32_t)i * 3u) = 6u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 0u * 3u) = 15u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 33u * 3u) = 0u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 34u * 3u) = 0u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 190u * 3u) = 0u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 223u * 3u) = 0u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 146u * 3u) = 3u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 156u * 3u) = 3u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 199u * 3u) = 3u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 203u * 3u) = 3u;
  } else {
    for (i = 0; i < 256; i++)
      *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + (uint32_t)i * 3u) = 3u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 149u * 3u) = 16u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 250u * 3u) = 16u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 0u * 3u) = 15u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 33u * 3u) = 1u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 34u * 3u) = 1u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 190u * 3u) = 1u;
    *(volatile uint8_t *)(uintptr_t)(dm_obj + 56u + 223u * 3u) = 1u;
  }
  for (o = 56u; o < 56u + 256u * 3u; o += 4u)
    ogate_clean_ram_u32(dm_obj + o);
  og_dm_diag = diag;
}

static void ogate_dm_arm(void) {
  if (!og_dmlog || !ogate_dm_ready())
    return;
  if (!og_dm_armed) {
    ogate_dm_config_classes(0);
    call("dmstart");
    og_dm_armed = 1;
    ogate_log("dmlog: armed (all=3 WARN/ERR + PM=16 muted + 16 movie/ISP "
              "classes=1 + dmstart)\n");
  }
  if (!og_wd_running) {
    og_wd_stop = 0;
    og_wd_running = 1;
    task_create("ogate_wd", 0x1c, 0x1000, ogate_wd_task, 0);
    ogate_log("dmlog: live watchdog started (ML/LOGS/LIVE_DM.LOG @600ms + "
              "400ms freeze)\n");
  }
  DryosDebugMsg(0, 15, "[OGATE] armed th=%d slot0=%d sblob=%d orcadisp=%d fps=%d",
                (int)og_applied_th, og_slot_applied, og_sblob_applied,
                og_orcadisp_applied, (int)video_mode_fps);
}

static void ogate_dm_rec_mark(const char *tag, int sec) {
  if (!og_dmlog || !ogate_dm_ready())
    return;
  DryosDebugMsg(0, 15, "[OGATE] REC %s t=%ds fps=%d slot0=%d sblob=%d disp=%d",
                tag, sec, (int)video_mode_fps, og_slot_applied,
                og_sblob_applied, og_orcadisp_applied);
}

static void ogate_dm_auto_dump(void) {
  if (!og_dmlog || !ogate_dm_ready())
    return;
  if (!(og_slot_applied || og_sblob_applied || og_encpool_applied))
    return;
  DryosDebugMsg(0, 15, "[OGATE] auto dumpf fps=%d", (int)video_mode_fps);
  call("dmstop");
  call("dumpf");
  call("dmstart");
  ogate_log("dmlog: auto dumpf saved after REC stop\n");
}

/* Menu entry: capture EVERY DM class for the next REC attempt. A failed REC reports
 * from classes we cannot address by name (MovieRecorder/Codec/Sitter are not in the
 * movie/ISP id list), so the only reliable way to see it is to raise all classes to
 * level 1 for a very short window and freeze the ring immediately after. */
/* Cheap verification build (Claude review #3, step 1): before trusting any capture path,
 * prove three things in one short run on the body:
 *   1. does the keypress CBR actually see the Canon REC event in movie LiveView?
 *   2. what does dmstore() change in the per-class table (its semantics are unknown)?
 *   3. does dmstop() really freeze the ring (cnt stable)?
 * Everything is written to OGATE.LOG in RAM, no SD I/O beyond the normal flush. */
/* Capture for a REC that fails at 4K50: dmstore(255,1) keeps EVERY class (measured:
 * byte0 of the per-class record is the store level, Canon default is already 1), and the
 * watchdog writes a rolling LIVE_REC file while armed so a hard power-off still leaves the
 * last second of Canon DebugMsg on the card. */
static void ogate_dm_arm_next_rec(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (!ogate_dm_ready()) {
    NotifyBox(2500, "OG: DM log not ready");
    return;
  }
  if (RECORDING) {
    NotifyBox(2500, "OG: already recording");
    return;
  }
  ogate_dm_config_classes(1);
  call("dmstart");
  og_dm_armed = 1;
  og_dm_arm_seq = ogate_dm_newest_seq();
  og_dm_attempt_ms = 0u;
  og_dm_rec_seen = 0;
  og_dm_press_ms = get_ms_clock();
  og_dm_recwatch = 1;
  if (!og_wd_running) {
    og_wd_stop = 0;
    og_wd_running = 1;
    task_create("ogate_wd", 0x1c, 0x1000, ogate_wd_task, 0);
  }
  ogate_log_ram("dmlog: REC capture armed (quiet MR/MP4W/LVENCO@0, IMGSCHE@3, all@6, 50ms poll)\n");
  ogate_log_flush(0);
  NotifyBox(4000, "OG: quiet REC trap armed (25s)\nexit menu & press REC -> LIVE_REC_*.LOG");
}

static void ogate_dm_dump_now(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (RECORDING) {
    NotifyBox(2500, "OG: Stop REC before DM dump");
    return;
  }
  if (!ogate_dm_ready()) {
    ogate_log("dmlog: DM object not ready\n");
    NotifyBox(2500, "OG: DM log not ready");
    return;
  }
  if (!og_dm_armed) {
    ogate_dm_config_classes(0);
    call("dmstart");
    og_dm_armed = 1;
  }
  DryosDebugMsg(0, 15, "[OGATE] manual dumpf fps=%d slot0=%d sblob=%d disp=%d",
                (int)video_mode_fps, og_slot_applied, og_sblob_applied,
                og_orcadisp_applied);
  call("dmstop");
  call("dumpf");
  /* back to the normal (quiet) thresholds after a diagnostic capture */
  if (og_dm_diag || og_dm_dump_pending) {
    ogate_dm_config_classes(0);
    og_dm_dump_pending = 0;
    ogate_log_ram("dmlog: diag capture released, thresholds back to normal\n");
  }
  call("dmstart");
  ogate_log("dmlog: manual dumpf saved (check SD root *.log)\n");
  ogate_log_flush(0);
  NotifyBox(2500, "OG: Canon DM log dumped");
}

static void ogate_log_rec_tick(int sec) {
  char rb[200];
  uint32_t mnav_act;
  if (!(og_encpool_applied || og_slot_applied || og_sblob_applied))
    return;
  mnav_act = *(volatile uint32_t *)(uintptr_t)(OG_MNAV_PTR + 8u);
  snprintf(rb, sizeof(rb),
           "REC t=%ds fps=%d lv=%d slot0=%d sblob=%d disp=%d mact=%d M1=0x%08X "
           "B1=0x%08X R2=0x%08X t2_30=0x%08X\n",
           sec, (int)video_mode_fps, (int)lv, og_slot_applied, og_sblob_applied,
           og_orcadisp_applied, (int)mnav_act,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE09030D4u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC300u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE053BBB4u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D608u);
  ogate_log_ram(rb);
  if (og_dmlog && ogate_dm_ready()) {
    DryosDebugMsg(0, 15,
                  "[OGATE] t=%ds comp=%x wait=%x vd=%d sd=%d dp=%d mact=%d",
                  sec, (unsigned)*(volatile uint32_t *)0x00017960u,
                  (unsigned)*(volatile uint32_t *)0x00017968u,
                  (int)*(volatile uint32_t *)0x0001798Cu,
                  (int)*(volatile uint32_t *)0x00016038u,
                  (int)*(volatile uint32_t *)0x0013BB98u, (int)mnav_act);
  }
  if (og_livelog)
    ogate_log_flush(1);
}

static char og_livedm_buf[24576];

/* Decode one 80-byte Canon DryOS DebugMsg ring slot (returns arg count). */
static int ogate_dm_decode_slot(uint32_t slot, uint32_t *seq_out,
                                uint32_t *ts_out, uint8_t *cls_out,
                                uint8_t *lvl_out, char *msg, int msg_cap,
                                uint32_t *args, int max_args) {
  int k, ai, nargs = 0;

  *seq_out = *(volatile uint32_t *)(uintptr_t)(slot + 0u);
  *ts_out = *(volatile uint32_t *)(uintptr_t)(slot + 4u);
  *cls_out = *(volatile uint8_t *)(uintptr_t)(slot + 9u);
  *lvl_out = *(volatile uint8_t *)(uintptr_t)(slot + 10u);
  for (k = 0; k < 69 && k + 1 < msg_cap; k++) {
    uint8_t c = *(volatile uint8_t *)(uintptr_t)(slot + 11u + (uint32_t)k);
    if (c == 0u)
      break;
    msg[k] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
  }
  msg[k] = '\0';
  /* Canon's formatter (0xE011FF86) stores 32-bit numeric args backward from slot+80. */
  for (ai = 0; ai < k && nargs < max_args; ai++) {
    if (msg[ai] != '%')
      continue;
    ai++;
    if (msg[ai] == '%')
      continue;
    while (msg[ai] == '-' || msg[ai] == '0' || msg[ai] == '+' || msg[ai] == ' ' ||
           msg[ai] == '#' || (msg[ai] >= '0' && msg[ai] <= '9') ||
           msg[ai] == '.' || msg[ai] == 'l' || msg[ai] == 'h')
      ai++;
    if (msg[ai] == '\0')
      break;
    args[nargs] =
        *(volatile uint32_t *)(uintptr_t)(slot + 80u - 4u * (uint32_t)(nargs + 1));
    nargs++;
  }
  return nargs;
}

static int ogate_livedm_append_ring(char *dst, int cap, int pos,
                                    const char *label, uint32_t ring,
                                    int max_lines) {
  uint32_t sub_idx;

  if (!ogate_ram_ptr_ok(ring))
    return pos;
  if (*(volatile uint32_t *)(uintptr_t)ring != 0x4157554Bu) {
    if (pos + 64 < cap) {
      int wr = snprintf(dst + pos, (size_t)(cap - pos),
                        "=== %s bad magic=0x%08X ===\n", label,
                        (unsigned)*(volatile uint32_t *)(uintptr_t)ring);
      if (wr > 0 && pos + wr < cap)
        pos += wr;
    }
    return pos;
  }
  for (sub_idx = 0u; sub_idx < 2u; sub_idx++) {
    uint32_t sub = ring + 8u + sub_idx * 60u;
    uint32_t buf_ofs = *(volatile uint32_t *)(uintptr_t)(sub + 0u);
    uint32_t rcap = *(volatile uint32_t *)(uintptr_t)(sub + 8u);
    uint32_t start = *(volatile uint32_t *)(uintptr_t)(sub + 12u);
    uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(sub + 16u);
    uint32_t base, n, newest_idx, i;

    if (pos + 96 >= cap)
      break;
    {
      int wr = snprintf(dst + pos, (size_t)(cap - pos),
                        "=== %s sub%d cap=%d start=%d cnt=%d ===\n", label,
                        (int)sub_idx, (int)rcap, (int)start, (int)cnt);
      if (wr > 0 && pos + wr < cap)
        pos += wr;
    }
    if (rcap == 0u || rcap > 32768u || cnt == 0u || buf_ofs >= 0x10000000u)
      continue;
    base = ring + buf_ofs;
    if (!ogate_ram_ptr_ok(base) || base + rcap * 80u >= 0x40000000u)
      continue;
    n = cnt;
    if (n > rcap)
      n = rcap;
    if (max_lines > 0 && n > (uint32_t)max_lines)
      n = (uint32_t)max_lines;
    /* DryOS keeps start=0 and increments cnt monotonically. Walk backwards
     * from the true newest slot (start + cnt - 1) % rcap. */
    newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
    for (i = 0; i < n; i++) {
      uint32_t slot = base + ((newest_idx + rcap - i) % rcap) * 80u;
      uint32_t seq, ts_us, args[6];
      uint8_t cls, lvl;
      char msg[72], tail[96];
      int nargs, ai, tl = 0, wr;

      if (pos + 128 >= cap)
        break;
      nargs = ogate_dm_decode_slot(slot, &seq, &ts_us, &cls, &lvl, msg,
                                   (int)sizeof(msg), args, 6);
      for (ai = 0; ai < nargs; ai++) {
        tl += snprintf(tail + tl, sizeof(tail) - (size_t)tl, " a%d=%d(0x%X)",
                       ai, (int)args[ai], (unsigned)args[ai]);
      }
      wr = snprintf(dst + pos, (size_t)(cap - pos), "%d: %d.%03d c=%d l=%d %s%s\n",
                    (int)seq, (int)(ts_us / 1000u), (int)(ts_us % 1000u),
                    (int)cls, (int)lvl, msg, nargs ? tail : "");
      if (wr <= 0 || pos + wr >= cap)
        break;
      pos += wr;
    }
  }
  return pos;
}

/* Zero-FIO LCD Debug HUD buffers (kept static off ogate_wd_task's 4 KB stack). */
/* 14, not 16: the RS0 + CvFull rows added at the bottom must end where the old 23-row
 * HUD ended (y ~366), clear of Canon's bottom-row icons. */
#define OG_HUD_NROWS 14
#define OG_HUD_COLS 86
static char og_hud_line[112];
static char og_hud_err[112];
static char og_hud_rows[OG_HUD_NROWS][112];
static uint32_t og_hud_row_seq[OG_HUD_NROWS];
static uint8_t og_hud_row_lvl[OG_HUD_NROWS];
static char og_hud_isr[2][112];

static void ogate_hud_pad_line(char *dst, int cap, int width) {
  int len = (int)strlen(dst);
  if (width >= cap)
    width = cap - 1;
  while (len < width)
    dst[len++] = ' ';
  dst[width] = '\0';
}

static void ogate_hud_append_args(char *dst, int cap, const uint32_t *args,
                                  int nargs) {
  int pos = (int)strlen(dst);
  int i, limit = nargs < 4 ? nargs : 4;
  if (limit <= 0 || pos + 6 >= cap)
    return;
  {
    int wr = snprintf(dst + pos, (size_t)(cap - pos), " [");
    if (wr <= 0 || pos + wr >= cap)
      return;
    pos += wr;
  }
  for (i = 0; i < limit; i++) {
    int wr = snprintf(dst + pos, (size_t)(cap - pos), "%s%X", i ? "," : "",
                      (unsigned)args[i]);
    if (wr <= 0 || pos + wr >= cap)
      break;
    pos += wr;
  }
  if (pos + 2 < cap) {
    dst[pos++] = ']';
    dst[pos] = '\0';
  }
}

static int ogate_hud_is_relevant_cls(uint8_t cls, uint8_t lvl) {
  return lvl >= 6u || cls == 33u || cls == 34u || cls == 146u || cls == 156u ||
         cls == 190u || cls == 199u || cls == 203u || cls == 223u;
}

/* Draw live REC milestone summary + newest DM lines directly on LCD with ZERO FIO. */
static void ogate_hud_draw(void) {
  uint32_t dm_obj = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
  uint32_t vd = *(volatile uint32_t *)(uintptr_t)0x0001798Cu;
  uint32_t sd = *(volatile uint32_t *)(uintptr_t)0x00016038u;
  uint32_t comp = *(volatile uint32_t *)(uintptr_t)0x00017960u;
  uint32_t wait = *(volatile uint32_t *)(uintptr_t)0x00017968u;
  uint32_t miss = wait & ~comp;
  uint32_t mact = *(volatile uint32_t *)(uintptr_t)(OG_MNAV_PTR + 8u);
  uint32_t now = get_ms_clock();
  uint32_t newest_seq = og_hud_arm_seq;
  uint32_t cv_m[4] = {0u, 0u, 0u, 0u};
  int have_cv = 0;
  int c_pre = 0, c_alloc = 0, c_setup = 0, c_edw = 0, c_mp4 = 0, c_file = 0;
  int c_snd = 0, c_cme = 0, c_stenc = 0, c_vce = 0, c_bld = 0, c_done = 0;
  int c_err = 0, row_cnt = 0, isr_cnt = 0, row = 0, i;
  uint32_t err_seq = 0u;

  og_hud_err[0] = '\0';
  memset(og_hud_row_seq, 0, sizeof(og_hud_row_seq));
  memset(og_hud_row_lvl, 0, sizeof(og_hud_row_lvl));
  for (i = 0; i < OG_HUD_NROWS; i++)
    og_hud_rows[i][0] = '\0';
  og_hud_isr[0][0] = '\0';
  og_hud_isr[1][0] = '\0';

  if (ogate_ram_ptr_ok(dm_obj)) {
    uint32_t task_ring = *(volatile uint32_t *)(uintptr_t)(dm_obj + 16u);
    uint32_t isr_ring = *(volatile uint32_t *)(uintptr_t)(dm_obj + 20u);

    if (ogate_ram_ptr_ok(task_ring) &&
        *(volatile uint32_t *)(uintptr_t)task_ring == 0x4157554Bu) {
      uint32_t sub_idx;
      for (sub_idx = 0u; sub_idx < 2u; sub_idx++) {
        uint32_t sub = task_ring + 8u + sub_idx * 60u;
        uint32_t buf_ofs = *(volatile uint32_t *)(uintptr_t)(sub + 0u);
        uint32_t rcap = *(volatile uint32_t *)(uintptr_t)(sub + 8u);
        uint32_t start = *(volatile uint32_t *)(uintptr_t)(sub + 12u);
        uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(sub + 16u);
        uint32_t base, n, newest_idx, k;

        if (rcap == 0u || rcap > 32768u || cnt == 0u || buf_ofs >= 0x10000000u)
          continue;
        base = task_ring + buf_ofs;
        if (!ogate_ram_ptr_ok(base) || base + rcap * 80u >= 0x40000000u)
          continue;
        n = cnt < rcap ? cnt : rcap;
        if (n > 600u)
          n = 600u;
        newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
        for (k = 0u; k < n; k++) {
          uint32_t slot = base + ((newest_idx + rcap - k) % rcap) * 80u;
          uint32_t seq, ts_us, args[6];
          uint8_t cls, lvl;
          char msg[72];
          int nargs, is_err;

          nargs = ogate_dm_decode_slot(slot, &seq, &ts_us, &cls, &lvl, msg,
                                       (int)sizeof(msg), args, 6);
          if (og_hud_arm_seq != 0u && (int32_t)(seq - og_hud_arm_seq) <= 0)
            break;
          if ((int32_t)(seq - newest_seq) > 0)
            newest_seq = seq;

          if (strstr(msg, "PreStartMovie") || strstr(msg, "ExecuteRecStartReq"))
            c_pre++;
          if (strstr(msg, "CODECMGR_Alloc"))
            c_alloc++;
          if (strncmp(msg, "Cv ", 3) == 0 && !have_cv && nargs >= 4) {
            have_cv = 1;
            cv_m[0] = args[0];
            cv_m[1] = args[1];
            cv_m[2] = args[2];
            cv_m[3] = args[3];
          }
          if (strstr(msg, "SetupParam"))
            c_setup++;
          if (strstr(msg, "EDW Create") || strstr(msg, "mvrRecStart ED"))
            c_edw++;
          if (strstr(msg, "MP4W_Create"))
            c_mp4++;
          if (strstr(msg, "MP4W_CreateMovieFileStart"))
            c_file++;
          if (strstr(msg, "SoundDevCBR"))
            c_snd++;
          if (strstr(msg, "CME Start"))
            c_cme++;
          if (strstr(msg, "H26XStartEncode"))
            c_stenc++;
          if (strstr(msg, "VCERequ:Frame"))
            c_vce++;
          if (strstr(msg, "H26XBuildStream"))
            c_bld++;
          if (strstr(msg, "mvrEncodeDoneCBR"))
            c_done++;

          is_err = (lvl >= 6u || strstr(msg, "Error") || strstr(msg, "NG") ||
                    strstr(msg, "ASSERT") || strstr(msg, "IBusMem") ||
                    strstr(msg, "Time Out") || strstr(msg, "EmptyEncode") ||
                    strstr(msg, "EmptyStream") || strstr(msg, "Skip Alloc"));
          if (is_err) {
            c_err++;
            if (err_seq == 0u || (int32_t)(seq - err_seq) > 0) {
              err_seq = seq;
              snprintf(og_hud_err, sizeof(og_hud_err), "%d.%03d c%d l%d %s",
                       (int)(ts_us / 1000u), (int)(ts_us % 1000u), (int)cls,
                       (int)lvl, msg);
              ogate_hud_append_args(og_hud_err, (int)sizeof(og_hud_err), args,
                                    nargs);
            }
          }

          if (ogate_hud_is_relevant_cls(cls, lvl)) {
            int pos = row_cnt < OG_HUD_NROWS ? row_cnt : OG_HUD_NROWS - 1;
            if (row_cnt < OG_HUD_NROWS ||
                (int32_t)(seq - og_hud_row_seq[OG_HUD_NROWS - 1]) > 0) {
              while (pos > 0 &&
                     (int32_t)(seq - og_hud_row_seq[pos - 1]) > 0) {
                if (pos < OG_HUD_NROWS) {
                  memcpy(og_hud_rows[pos], og_hud_rows[pos - 1],
                         sizeof(og_hud_rows[pos]));
                  og_hud_row_seq[pos] = og_hud_row_seq[pos - 1];
                  og_hud_row_lvl[pos] = og_hud_row_lvl[pos - 1];
                }
                pos--;
              }
              og_hud_row_seq[pos] = seq;
              og_hud_row_lvl[pos] = lvl;
              snprintf(og_hud_rows[pos], sizeof(og_hud_rows[pos]),
                       "%d.%03d c%d l%d %s", (int)(ts_us / 1000u),
                       (int)(ts_us % 1000u), (int)cls, (int)lvl, msg);
              ogate_hud_append_args(og_hud_rows[pos],
                                    (int)sizeof(og_hud_rows[pos]), args, nargs);
              if (row_cnt < OG_HUD_NROWS)
                row_cnt++;
            }
          }
        }
      }
    }

    if (ogate_ram_ptr_ok(isr_ring) &&
        *(volatile uint32_t *)(uintptr_t)isr_ring == 0x4157554Bu) {
      uint32_t sub = isr_ring + 8u;
      uint32_t buf_ofs = *(volatile uint32_t *)(uintptr_t)(sub + 0u);
      uint32_t rcap = *(volatile uint32_t *)(uintptr_t)(sub + 8u);
      uint32_t start = *(volatile uint32_t *)(uintptr_t)(sub + 12u);
      uint32_t cnt = *(volatile uint32_t *)(uintptr_t)(sub + 16u);
      if (rcap > 0u && rcap <= 32768u && cnt > 0u && buf_ofs < 0x10000000u) {
        uint32_t base = isr_ring + buf_ofs;
        if (ogate_ram_ptr_ok(base) && base + rcap * 80u < 0x40000000u) {
          uint32_t n = cnt < rcap ? cnt : rcap;
          uint32_t newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
          uint32_t k;
          if (n > 2u)
            n = 2u;
          for (k = 0u; k < n; k++) {
            uint32_t slot = base + ((newest_idx + rcap - k) % rcap) * 80u;
            uint32_t seq, ts_us, args[6];
            uint8_t cls, lvl;
            char msg[72];
            ogate_dm_decode_slot(slot, &seq, &ts_us, &cls, &lvl, msg,
                                 (int)sizeof(msg), args, 6);
            snprintf(og_hud_isr[isr_cnt], sizeof(og_hud_isr[isr_cnt]),
                     "ISR %d.%03d c%d l%d %s", (int)(ts_us / 1000u),
                     (int)(ts_us % 1000u), (int)cls, (int)lvl, msg);
            isr_cnt++;
          }
        }
      }
    }
  }

  snprintf(og_hud_line, sizeof(og_hud_line),
           "[OG HUD 0-SD] t=%ds fps=%d th=%d rec=%d lv=%d vd=%d m=%X sd=%d ma=%d q=%d",
           (int)((now - og_hud_start_ms) / 1000u), (int)video_mode_fps,
           (int)og_th, (int)RECORDING, (int)lv, (int)vd, (unsigned)miss,
           (int)sd, (int)mact, (int)newest_seq);
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, COLOR_YELLOW, COLOR_BLACK), 8, 24 + row * 15,
             "%s", og_hud_line);
  row++;

  snprintf(og_hud_line, sizeof(og_hud_line),
           "Pre:%d Alloc:%d Setup:%d EDW:%d MP4:%d File:%d Snd:%d", c_pre,
           c_alloc, c_setup, c_edw, c_mp4, c_file, c_snd);
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, c_alloc ? COLOR_GREEN1 : COLOR_WHITE, COLOR_BLACK),
             8, 24 + row * 15, "%s", og_hud_line);
  row++;

  snprintf(og_hud_line, sizeof(og_hud_line),
           "CME:%d StEnc:%d VCE:%d Bld:%d Done:%d ERR:%d", c_cme, c_stenc,
           c_vce, c_bld, c_done, c_err);
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(
      FONT(FONT_MONO_12,
           (c_cme | c_stenc | c_vce | c_bld | c_done) ? COLOR_YELLOW : COLOR_WHITE,
           COLOR_BLACK),
      8, 24 + row * 15, "%s", og_hud_line);
  row++;

  if (have_cv) {
    snprintf(og_hud_line, sizeof(og_hud_line),
             "Cv: M1=%08X M2=%08X M3=%08X M4=%08X", (unsigned)cv_m[0],
             (unsigned)cv_m[1], (unsigned)cv_m[2], (unsigned)cv_m[3]);
  } else {
    snprintf(og_hud_line, sizeof(og_hud_line), "Cv: waiting...");
  }
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, COLOR_WHITE, COLOR_BLACK), 8, 24 + row * 15,
             "%s", og_hud_line);
  row++;

  snprintf(og_hud_line, sizeof(og_hud_line), "ERR: %s",
           c_err ? og_hud_err : "none");
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, c_err ? COLOR_RED : COLOR_GREEN1, COLOR_BLACK),
             8, 24 + row * 15, "%s", og_hud_line);
  row++;

  for (i = 0; i < OG_HUD_NROWS; i++) {
    uint32_t fg = (i < row_cnt && og_hud_row_lvl[i] >= 6u) ? COLOR_RED
                                                           : COLOR_WHITE;
    snprintf(og_hud_line, sizeof(og_hud_line), "%s",
             i < row_cnt ? og_hud_rows[i] : "");
    ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
    bmp_printf(FONT(FONT_MONO_12, fg, COLOR_BLACK), 8, 24 + row * 15, "%s",
               og_hud_line);
    row++;
  }

  for (i = 0; i < 2; i++) {
    snprintf(og_hud_line, sizeof(og_hud_line), "%s",
             i < isr_cnt ? og_hud_isr[i] : "ISR: none");
    ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
    bmp_printf(FONT(FONT_MONO_12, COLOR_WHITE, COLOR_BLACK), 8, 24 + row * 15,
               "%s", og_hud_line);
    row++;
  }

  /* RS0 heap snapshot + CVFULL summary: readable from an LCD photo after a hang */
  snprintf(og_hud_line, sizeof(og_hud_line), "%s",
           og_rs0_hud[0] ? og_rs0_hud : "RS0: none");
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, COLOR_CYAN, COLOR_BLACK), 8, 24 + row * 15, "%s",
             og_hud_line);
  row++;
  snprintf(og_hud_line, sizeof(og_hud_line), "%s",
           og_cv_sum[0] ? og_cv_sum : "CvFull: none");
  ogate_hud_pad_line(og_hud_line, (int)sizeof(og_hud_line), OG_HUD_COLS);
  bmp_printf(FONT(FONT_MONO_12, og_cv_sum[0] ? COLOR_RED : COLOR_GREEN1, COLOR_BLACK),
             8, 24 + row * 15, "%s", og_hud_line);
  row++;
}

static void ogate_hud_arm(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (og_hud_active) {
    og_hud_active = 0;
    ogate_dm_config_classes(0);
    NotifyBox(2000, "OG: LCD REC HUD OFF");
    return;
  }
  if (!ogate_dm_ready()) {
    NotifyBox(2500, "OG: DM log not ready");
    return;
  }
  ogate_dm_config_classes(1);
  call("dmstart");
  og_dm_armed = 1;
  og_dm_recwatch = 0;
  og_hud_arm_seq = ogate_dm_newest_seq();
  og_hud_start_ms = get_ms_clock();
  og_hud_active = 1;
  if (!og_wd_running) {
    og_wd_stop = 0;
    og_wd_running = 1;
    task_create("ogate_wd", 0x1c, 0x1000, ogate_wd_task, 0);
  }
  NotifyBox(3000, "OG: LCD REC HUD ON (0-SD)\nExit menu & press REC");
}

static MENU_UPDATE_FUNC(ogate_hud_upd) {
  MENU_SET_VALUE(og_hud_active ? "ON" : "OFF");
}

/* CVFULL state per REC: 0 idle/scanning, 1 hit seen (let the table lines land), 2 dump built
 * and held in og_livedm_buf until REC is down, 3 written for this REC. */
static int og_cvf_state;
static int og_cvf_len;
static void ogate_livedm_write(const char *path, int len)
{
    FILE *f = FIO_CreateFile(path);
    if (f)
    {
        FIO_WriteFile(f, og_livedm_buf, len);
        FIO_CloseFile(f);
    }
}

static int ogate_livedm_build(const char *reason, int max_task, int max_isr,
                              int isr_first)
{
    int cap = (int)sizeof(og_livedm_buf);
    int pos = 0, wr;
    uint32_t isp_comp = *(volatile uint32_t *)(uintptr_t)0x00017960u;
    uint32_t isp_wait = *(volatile uint32_t *)(uintptr_t)0x00017968u;
    uint32_t isp_miss = isp_wait & ~isp_comp;
    uint32_t isp_vd   = *(volatile uint32_t *)(uintptr_t)0x0001798Cu;
    uint32_t corr_msk = *(volatile uint32_t *)(uintptr_t)0x00015E8Cu;
    uint32_t sd_acc   = *(volatile uint32_t *)(uintptr_t)0x00016038u;
    uint32_t dp_flg   = *(volatile uint32_t *)(uintptr_t)0x0013BB98u;
    uint32_t mnav_act = *(volatile uint32_t *)(uintptr_t)(OG_MNAV_PTR + 8u);
    uint32_t t2_30    = *(volatile uint32_t *)(uintptr_t)0xE138D608u;
    uint32_t t6_30    = *(volatile uint32_t *)(uintptr_t)0xE138DF18u;
    uint32_t hiv0     = *(volatile uint32_t *)(uintptr_t)0xE0615010u;
    uint32_t hiv1     = *(volatile uint32_t *)(uintptr_t)0xE061513Cu;
    uint32_t dm_obj   = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
    uint32_t m        = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
    int e01_r = -1, e01_c = -1, e12_r = -1, e12_c = -1;

    if (ogate_ram_ptr_ok(m))
    {
        e01_r = (int)*(volatile uint32_t *)(uintptr_t)(m + OG_MNAV_E01_OFS + 0u);
        e01_c = (int)*(volatile uint32_t *)(uintptr_t)(m + OG_MNAV_E01_OFS + 12u);
        e12_r = (int)*(volatile uint32_t *)(uintptr_t)(m + OG_MNAV_E12_OFS + 0u);
        e12_c = (int)*(volatile uint32_t *)(uintptr_t)(m + OG_MNAV_E12_OFS + 12u);
    }
    wr = snprintf(og_livedm_buf, (size_t)cap,
                  "[LIVEDM] reason=%s t=%dms lv=%d rec=%d fps=%d slot=%d\n"
                  "isp: comp=%x wait=%x miss=%x corr=%x vd=%d sd=%d dp=%d mact=%d\n"
                  "chk: t2_30=0x%08X t6_30=0x%08X hiv=(0x%08X,0x%08X) mnav=r%dx%d/r%dx%d\n",
                  reason, (int)get_ms_clock(), (int)lv, (int)RECORDING,
                  (int)video_mode_fps, og_slot_applied,
                  (unsigned)isp_comp, (unsigned)isp_wait, (unsigned)isp_miss,
                  (unsigned)corr_msk, (int)isp_vd, (int)sd_acc, (int)dp_flg,
                  (int)mnav_act, (unsigned)t2_30, (unsigned)t6_30,
                  (unsigned)hiv0, (unsigned)hiv1, e01_r, e01_c, e12_r, e12_c);
    (void)wr;
    pos = (int)strlen(og_livedm_buf);
    /* RS0 (taken 40 ms after RECORDING rose) and the CvFull summary ride in every dump
     * header, so a REC that dies before the 1 s RS1 still leaves the numbers on the card. */
    snprintf(og_livedm_buf + pos, (size_t)(cap - pos), "rs0: %s%scv: %s\n",
             og_rs0_str[0] ? og_rs0_str : "none",
             og_rs0_str[0] ? "" : "\n", og_cv_sum[0] ? og_cv_sum : "none");
    pos = (int)strlen(og_livedm_buf);
    if (ogate_ram_ptr_ok(dm_obj))
    {
        uint32_t task_ring = *(volatile uint32_t *)(uintptr_t)(dm_obj + 16u);
        uint32_t isr_ring = *(volatile uint32_t *)(uintptr_t)(dm_obj + 20u);
        if (isr_first)
            pos = ogate_livedm_append_ring(og_livedm_buf, cap, pos, "ISR", isr_ring,
                                           max_isr);
        pos = ogate_livedm_append_ring(og_livedm_buf, cap, pos, "TASK", task_ring,
                                       max_task);
        if (!isr_first)
            pos = ogate_livedm_append_ring(og_livedm_buf, cap, pos, "ISR", isr_ring,
                                           max_isr);
    }
    return pos;
}

/* Write the parked CVFULL dump (state 2 -> 3). */
static void ogate_cvf_write(void)
{
    char name[40];
    snprintf(name, sizeof(name), "ML/LOGS/CVFULL_%d.LOG", (int)og_rec_idx % 100);
    ogate_livedm_write(name, og_cvf_len);
    og_cvf_state = 3;
    ogate_log_ram("CVFULL: dump written\n");
}

static void ogate_livedm_flush(const char *reason, int max_task, int max_isr)
{
    /* A CVFULL dump is parked in og_livedm_buf until REC is down. Another dump path (the
     * quiet trap / freeze / DMFAIL, all already doing SD I/O) would overwrite it: write
     * the parked CVFULL first so neither is lost. */
    if (og_cvf_state == 2)
        ogate_cvf_write();
    ogate_livedm_write(og_dm_out_path ? og_dm_out_path : "ML/LOGS/LIVE_DM.LOG",
                       ogate_livedm_build(reason, max_task, max_isr, 0));
}

/* CVFULL detector (review 7.5). Canon prints "encdrwrapH26XQueryCVram Full(%d)!!" followed
 * by one "CvramImgTable[%d] S:%d F:%lld)!!" line per ring slot and one "CvramPrmTable[..]"
 * line per CME slot, all class 33 level 6 into the ISR ring (dm_obj+20). Only slots newer
 * than what was already scanned are decoded, so the 40 ms poll costs a few slots per tick.
 * Slot i is in use when S (args[1]) != 0; i = args[0]; F is ignored (%lld = 2 words). */
static uint32_t og_cvf_floor;      /* newest ISR seq at REC start: older lines are stale */
static uint32_t og_cvf_scan_seq;   /* newest ISR seq already scanned                     */
static uint32_t og_cvf_img_seen, og_cvf_img_full, og_cvf_prm_seen, og_cvf_prm_full;
static int og_cvf_hit_full;        /* the "QueryCVram Full" line itself was seen         */
static uint32_t og_cvf_hit_ms;
static int og_cvf_rec = -1;        /* og_rec_idx the state above belongs to              */

static int ogate_popcount32(uint32_t v) {
  int n = 0;
  while (v) {
    v &= v - 1u;
    n++;
  }
  return n;
}

static void ogate_cvf_reset(void) {
  uint32_t dm_obj = ogate_rd32(OG_DM_OBJ_PTR);
  og_cvf_state = 0;
  og_cvf_rec = og_rec_idx;
  og_cvf_floor = ogate_ram_ptr_ok(dm_obj) ? ogate_ring_newest_seq(ogate_rd32(dm_obj + 20u))
                                          : 0u;
  og_cvf_scan_seq = og_cvf_floor;
  og_cvf_img_seen = og_cvf_img_full = og_cvf_prm_seen = og_cvf_prm_full = 0u;
  og_cvf_hit_full = 0;
  og_cvf_hit_ms = 0u;
  og_cv_sum[0] = '\0';   /* a clean clip must not inherit the previous clip's CvFull */
}

/* "CvFull r=.. img=x/ring prm=y/cme full=.." from the masks gathered so far. */
static void ogate_cvf_fmt(void) {
  snprintf(og_cv_sum, sizeof(og_cv_sum), "CvFull r=%d img=%d/%d prm=%d/%d full=%d",
           (int)og_rec_idx, ogate_popcount32(og_cvf_img_full),
           ogate_popcount32(og_cvf_img_seen), ogate_popcount32(og_cvf_prm_full),
           ogate_popcount32(og_cvf_prm_seen), og_cvf_hit_full);
}

/* returns 1 when a Full / Cvram table line newer than the floor was seen */
static int ogate_cvf_scan(void) {
  uint32_t dm_obj = ogate_rd32(OG_DM_OBJ_PTR);
  uint32_t ring, sub_idx, newest = og_cvf_scan_seq;
  int hit = 0;

  if (!ogate_ram_ptr_ok(dm_obj))
    return 0;
  ring = ogate_rd32(dm_obj + 20u);
  if (!ogate_ram_ptr_ok(ring) || ogate_rd32(ring) != 0x4157554Bu)
    return 0;
  for (sub_idx = 0u; sub_idx < 2u; sub_idx++) {
    uint32_t sub = ring + 8u + sub_idx * 60u;
    uint32_t buf_ofs = ogate_rd32(sub + 0u);
    uint32_t rcap = ogate_rd32(sub + 8u);
    uint32_t start = ogate_rd32(sub + 12u);
    uint32_t cnt = ogate_rd32(sub + 16u);
    uint32_t base, n, newest_idx, i;

    if (rcap == 0u || rcap > 32768u || cnt == 0u || buf_ofs >= 0x10000000u)
      continue;
    base = ring + buf_ofs;
    if (!ogate_ram_ptr_ok(base) || base + rcap * 80u >= 0x40000000u)
      continue;
    n = cnt < rcap ? cnt : rcap;
    if (n > 64u)
      n = 64u;
    newest_idx = ((start % rcap) + (cnt % rcap) + rcap - 1u) % rcap;
    for (i = 0u; i < n; i++) {
      uint32_t slot = base + ((newest_idx + rcap - i) % rcap) * 80u;
      uint32_t seq, ts_us, args[4];
      uint8_t cls, lvl;
      char msg[72];
      int nargs;

      seq = ogate_rd32(slot);
      if (og_cvf_scan_seq != 0u && (int32_t)(seq - og_cvf_scan_seq) <= 0)
        break;
      if ((int32_t)(seq - newest) > 0)
        newest = seq;
      nargs = ogate_dm_decode_slot(slot, &seq, &ts_us, &cls, &lvl, msg,
                                   (int)sizeof(msg), args, 4);
      if (strstr(msg, "QueryCVram Full")) {
        og_cvf_hit_full = 1;
        hit = 1;
      } else if (nargs >= 2 && args[0] < 32u &&
                 (strstr(msg, "CvramImgTable") || strstr(msg, "CvramPrmTable"))) {
        uint32_t bit = 1u << args[0];
        if (strstr(msg, "CvramImg")) {
          og_cvf_img_seen |= bit;
          if (args[1] != 0u)
            og_cvf_img_full |= bit;
        } else {
          og_cvf_prm_seen |= bit;
          if (args[1] != 0u)
            og_cvf_prm_full |= bit;
        }
        hit = 1;
      }
    }
  }
  og_cvf_scan_seq = newest;
  return hit;
}

/* Watchdog part of review 7.5 + 7.6, called every 40 ms in movie LiveView, BEFORE the HUD
 * block so it runs with the HUD, with the quiet trap, or with neither. RAM-only during REC;
 * the one CVFULL file is written once RECORDING is down (or 2 s after the hit, when the
 * clip is lost anyway and the body may never clear RECORDING before it dies). */
static int og_rs0_rec;   /* og_rec_idx that RS0 was taken for */
static void ogate_rec_watch_poll(void) {
  uint32_t now = get_ms_clock();
  static int wd_saw_rec;

  ogate_rec_track();
  /* Baseline capture depends on the HEAP lines actually reaching the card. The 1 Hz CBR only
   * flushes ~4 s after REC stop, and in the first stock-4K60 attempt the body was powered off
   * sooner, so ML/LOGS/OGATE.LOG still held only the 3 boot lines. The watchdog sees the stop
   * within 40 ms, so take ST1 and flush here - RECORDING is already down, so card I/O is safe. */
  if (RECORDING) {
    wd_saw_rec = 1;
  } else if (wd_saw_rec) {
    wd_saw_rec = 0;
    ogate_heap_snap("ST1");
    ogate_log_flush(0);
  }
  if (RECORDING && og_rs0_rec != og_rec_idx) {
    char line[300];
    og_rs0_rec = og_rec_idx;
    ogate_heap_snap_ex("RS0", 0, line, (int)sizeof(line), og_rs0_hud,
                       (int)sizeof(og_rs0_hud));
    memcpy(og_rs0_str, line, sizeof(og_rs0_str));
    og_rs0_str[sizeof(og_rs0_str) - 1] = '\0';
    ogate_cvf_reset();
    /* The HEVC 4K50 Open Gate attempt died the instant REC was pressed, before the normal
     * post-stop flush, so nothing reached the card. Flush right here (40 ms after the
     * RECORDING edge, one small write) so RS0 and the RSTART marker survive an instant hang. */
    {
      char rl[128];
      snprintf(rl, sizeof(rl), "RSTART beat r=%d t=%d fps=%d\n", (int)og_rec_idx,
               (int)get_ms_clock(), (int)video_mode_fps);
      ogate_log_ram(rl);
      /* Never flush SD card on RECORDING rising edge. */
    }
  }
  if (og_cvf_rec != og_rec_idx)
    return;              /* no REC seen by the watchdog yet */
  if (og_cvf_state == 0) {
    if (ogate_cvf_scan()) {
      og_cvf_state = 1;
      og_cvf_hit_ms = now;
      /* Canon prints Full + every Img/Prm table line in one go and asserts right after
       * (CodecMgr.c:0x28D, 0xE09032BA..0xE0903332): the body may be gone before the 80 ms
       * below, so the summary (HUD + dump header) is set on the first hit. RAM only. */
      ogate_cvf_fmt();
    }
  } else if (og_cvf_state == 1) {
    ogate_cvf_scan();    /* collect the table lines printed right after "Full" */
    ogate_cvf_fmt();
    if (now - og_cvf_hit_ms >= 80u) {
      char line[300];
      ogate_heap_snap_ex("CVF", 1, line, (int)sizeof(line), NULL, 0);
      snprintf(line, sizeof(line), "CVFULL: %s (img=%x/%x prm=%x/%x)\n", og_cv_sum,
               (unsigned)og_cvf_img_full, (unsigned)og_cvf_img_seen,
               (unsigned)og_cvf_prm_full, (unsigned)og_cvf_prm_seen);
      ogate_log_ram(line);
      og_cvf_hit_ms = now;
      /* ISR first, 64 newest ISR slots per sub, TASK cut to 30: built now (RAM only) */
      og_cvf_len = ogate_livedm_build("CVFULL", 30, 64, 1);
      og_cvf_state = 2;
    }
  } else if (og_cvf_state == 2) {
    if (!RECORDING)
      ogate_cvf_write();
  }
}

static void ogate_wd_ensure(void) {
#ifdef OGATE_DIAG
  uint32_t fl = cli();
  if (og_wd_running || og_wd_stop) {
    sei(fl);
    return;
  }
  og_wd_running = 1;
  sei(fl);
  if (!task_create("ogate_wd", 0x1c, 0x2000, ogate_wd_task, 0))
    og_wd_running = 0;
#endif
}

#ifdef OGATE_DIAG
static void ogate_wd_task(void *unused) {
  uint32_t last_vd = 0u, last_rec_seq = 0u;
  int stale_ticks = 0, miss_ticks = 0, hb_ticks = 0, freeze_dumped = 0;
  int armed_freeze_dumped = 0, slow_div = 0;

  (void)unused;
  while (!og_wd_stop) {
    uint32_t vd, miss;
    int fast = og_hud_active || og_dm_recwatch;
    int fast_mv = !fast && is_movie_mode() && lv;
    msleep((fast || fast_mv) ? 40 : 200);
    if (og_wd_stop)
      break;
    /* RS0 at the RECORDING edge + CVFULL detector: before the HUD/trap branches */
    ogate_rec_watch_poll();
    /* While in movie LiveView and not recording, flush every ~2 s if the RAM log grew, so the
     * state just before a REC press is already on the card even if the body hangs at once. */
    {
      static uint32_t last_lv_flush;
      uint32_t nw = get_ms_clock();
      if (!RECORDING && is_movie_mode() && lv && (nw - last_lv_flush) >= 2000u) {
        last_lv_flush = nw;
        if (og_log_dirty) ogate_log_flush(0);
      }
    }
    /* everything below keeps its old cadence (200 ms unless HUD/trap): the freeze
     * counters count ticks */
    if (fast_mv && (++slow_div % 5) != 0)
      continue;
    /* The RAM tables Canon copies at movie-start must be re-patched within the same frame
     * the record path is built. The keypress CBR is proven not to receive the REC event in
     * movie LiveView (probe 01:30), so the only repatch left was the 1 Hz CBR - up to a
     * second too late. Do it here at 5 Hz instead. */
    if (og_live_armed && !RECORDING)
      ogate_live_repatch();
    if (og_hud_active) {
      if (!gui_menu_shown())
        ogate_hud_draw();
      continue;
    }
    /* Capture while "armed": the keypress CBR is proven NOT to receive the REC event in
     * movie LiveView (probe 2026-12-14 01:30: KEY PROBE timeout - REC key NOT seen), so the
     * only usable anchor is the RECORDING flag itself. While armed the watchdog polls every
     * 50 ms with quiet class filters (MR/MP4W/LVENCO/ICODEC@0, IMGSCHE@3, all@6) and writes
     * LIVE_REC_<n>.LOG immediately whenever new messages arrive (or every 500 ms heartbeat),
     * so even an instant hang during MVR_StartRecord leaves the full StartRec trace on SD. */
    if (!og_dm_recwatch) {
      last_rec_seq = 0u;
      armed_freeze_dumped = 0;
    } else {
      uint32_t now = get_ms_clock();
      uint32_t dm_obj = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
      uint32_t task_ring = ogate_ram_ptr_ok(dm_obj)
                               ? *(volatile uint32_t *)(uintptr_t)(dm_obj + 16u)
                               : 0u;
      uint32_t cur_seq = ogate_dm_newest_seq();
      if (RECORDING) {
        og_dm_rec_seen = 1;
        og_dm_attempt_ms = 0u;
      } else if (og_dm_rec_seen ||
                 (og_dm_attempt_ms != 0u && (now - og_dm_attempt_ms >= 1200u))) {
        static char name[32];
        static int nfail;
        nfail++;
        snprintf(name, sizeof(name), "ML/LOGS/DMFAIL_%d.LOG", nfail);
        og_dm_out_path = name;
        ogate_livedm_flush(
            og_dm_rec_seen ? "REC_FAIL_AFTER_START" : "REC_FAIL_NO_START",
            260, 60);
        og_dm_out_path = NULL;
        og_dm_recwatch = 0;
        og_dm_rec_seen = 0;
        og_dm_attempt_ms = 0u;
        last_rec_seq = 0u;
        ogate_dm_config_classes(0);
        NotifyBox(4000, "OG: REC log saved\nML/LOGS/%s", name + 8);
        ogate_log_ram("dmlog: REC capture stopped (DMFAIL written)\n");
        ogate_log_flush(0);
        continue;
      } else if (og_dm_attempt_ms == 0u &&
                 ogate_dm_find_rec_attempt(task_ring, 120, og_dm_arm_seq)) {
        og_dm_attempt_ms = now;
        ogate_log_ram("dmlog: REC attempt detected in Canon ring\n");
      } else if (og_dm_attempt_ms == 0u && (now - og_dm_press_ms >= 25000u)) {
        og_dm_recwatch = 0;
        og_dm_attempt_ms = 0u;
        last_rec_seq = 0u;
        ogate_dm_config_classes(0);
        ogate_log_ram("dmlog: capture timeout - no REC within 25s\n");
        ogate_log_flush(0);
        NotifyBox(4000, "OG: no REC seen in 25s");
        continue;
      }
      /* Writing a 24 KB file on EVERY new DebugMsg seq (the previous behaviour) floods the
       * ExFAT driver: the card logs show Canon's own FIO errors ("efat_openfent:-2",
       * "AcqSize(ecode=0x100b)") every second while armed, i.e. our capture was competing
       * with the very file creation the record start needs. Throttle to 400 ms and keep the
       * file small; once a REC attempt is detected snap more often (100 ms) so the last file
       * is close to the moment the body dies. */
      /* Freeze trap: the 4K50 REC failure freezes LiveView with no ASSERT and no CRASH file.
       * The only chance to see the last messages is to notice the stall and write ONCE,
       * immediately: sd bit (0x16038) dropping, the VD counter (0x1798C) standing still, or
       * ISP miss bits appearing. This runs before the periodic snapshot below. */
      {
        static uint32_t last_vd_armed, last_vd_change_ms;
        static int sd_prev_armed = -1;
        uint32_t vd_now = *(volatile uint32_t *)(uintptr_t)0x0001798Cu;
        uint32_t sd_now = *(volatile uint32_t *)(uintptr_t)0x00016038u;
        if (vd_now != last_vd_armed) {
          last_vd_armed = vd_now;
          last_vd_change_ms = now;
        }
        /* Ignore mid-frame miss bits (miss=0x52 occurs normally in active LV) and emit once. */
        if (!armed_freeze_dumped &&
            ((sd_prev_armed == 1 && sd_now == 0u) ||
             (now - last_vd_change_ms) >= 250u)) {
          static char fz[40];
          armed_freeze_dumped = 1;
          snprintf(fz, sizeof(fz), "ML/LOGS/FREEZE_%d.LOG",
                   (int)((now / 1000u) % 10u));
          og_dm_out_path = fz;
          ogate_livedm_flush("FREEZE_ARMED", 200, 60);
          og_dm_out_path = NULL;
          ogate_log_ram("dmlog: freeze trap fired (snapshot written)\n");
          ogate_log_flush(0);
        }
        sd_prev_armed = (int)sd_now;
      }
      {
        static uint32_t last_flush_ms;
        static char name[32];
        static int ridx;
        uint32_t period = (og_dm_attempt_ms != 0u) ? 100u : 400u;
        if (cur_seq != last_rec_seq && (now - last_flush_ms) >= period) {
          last_rec_seq = cur_seq;
          last_flush_ms = now;
          hb_ticks = 0;
          ridx = (ridx + 1) & 3;
          snprintf(name, sizeof(name), "ML/LOGS/LIVE_REC_%d.LOG", ridx);
          og_dm_out_path = name;
          ogate_livedm_flush(og_dm_attempt_ms ? "REC_ATTEMPT" : "REC_ARMED", 110, 40);
          og_dm_out_path = NULL;
        }
      }
      continue;
    }
    if (!(og_slot_applied || og_sblob_applied) || !og_dmlog ||
        !ogate_dm_ready()) {
      stale_ticks = 0;
      miss_ticks = 0;
      hb_ticks = 0;
      freeze_dumped = 0;
      continue;
    }
    vd = *(volatile uint32_t *)(uintptr_t)0x0001798Cu;
    miss = (*(volatile uint32_t *)(uintptr_t)0x00017968u) &
           ~(*(volatile uint32_t *)(uintptr_t)0x00017960u);
    if (lv) {
      if (vd == last_vd)
        stale_ticks++;
      else {
        stale_ticks = 0;
        last_vd = vd;
      }
      if (miss != 0u)
        miss_ticks++;
      else
        miss_ticks = 0;
      if (!freeze_dumped && !RECORDING && (stale_ticks >= 2 || miss_ticks >= 2)) {
        freeze_dumped = 1;
        ogate_livedm_flush(stale_ticks >= 2 ? "FREEZE_VD" : "ISP_MISS", 200,
                           80);
        continue;
      }
      if (stale_ticks == 0 && miss_ticks == 0)
        freeze_dumped = 0;
      hb_ticks++;
      if (hb_ticks >= 3 && !RECORDING && og_dmlog) {
        hb_ticks = 0;
        ogate_livedm_flush("LV_LIVE", 100, 40);
      }
    } else {
      stale_ticks = 0;
      miss_ticks = 0;
      hb_ticks = 0;
      freeze_dumped = 0;
      last_vd = vd;
    }
  }
  og_wd_running = 0;
}
#endif

static void ogate_verify(void *priv, int delta) {
  char b[256];
  int i, patched = 0;
  uint32_t v;

  (void)priv;
  (void)delta;
  ogate_mode_line();
  ogate_log("==== OGATE VERIFY (5 patch groups) ====\n");
  snprintf(b, sizeof(b), "  patch budget: %d used of MAX_PATCHES=%d\n",
           (int)num_patches, (int)MAX_PATCHES);
  ogate_log(b);

  /* 1) playback size index */
  v = *(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
  snprintf(b, sizeof(b), "  pbidx  @0x%08X = 0x%08X %s\n",
           (unsigned)OG_PB_SIZEIDX_ADDR, (unsigned)v,
           v == OG_PB_SIZEIDX_NEW   ? "PATCHED"
           : v == OG_PB_SIZEIDX_OLD ? "stock"
                                    : "UNKNOWN");
  ogate_log(b);
  if (v == OG_PB_SIZEIDX_NEW)
    patched++;

  /* 2) encoder size class */
  v = *(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR;
  snprintf(b, sizeof(b), "  enccls @0x%08X = 0x%08X %s\n",
           (unsigned)OG_ENC_CLASS_ADDR, (unsigned)v,
           v == OG_ENC_CLASS_NEW   ? "PATCHED"
           : v == OG_ENC_CLASS_OLD ? "stock"
                                   : "UNKNOWN");
  ogate_log(b);
  if (v == OG_ENC_CLASS_NEW)
    patched++;

  /* 3) the seven 4K records */
  {
    int n = 0;
    for (i = 0; i < (int)OG_TBL_COUNT; i++) {
      uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
      uint32_t w = *(volatile uint32_t *)(rec + 0);
      uint32_t h = *(volatile uint32_t *)(rec + 4);
      if (h != 2160u)
        n++;
      if (i < 2 || h != 2160u) {
        snprintf(b, sizeof(b), "  table  rec[%d] %d x %d %s\n",
                 OG_TBL_FIRST + i, (int)w, (int)h,
                 h == 2160u ? "stock" : "PATCHED");
        ogate_log(b);
      }
    }
    snprintf(b, sizeof(b), "  table  %d/%d records changed (target h=%d)\n", n,
             (int)OG_TBL_COUNT, og_th);
    ogate_log(b);
    if (n)
      patched++;
  }

  /* 4) OutImageSize full-height words */
  {
    uint32_t c6 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
    uint32_t c13 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
    snprintf(b, sizeof(b), "  imgsz  col6=%d col13=%d %s\n", (int)c6, (int)c13,
             (c6 == OG_IMGH_FULL && c13 == OG_IMGH_FULL)     ? "PATCHED"
             : (c6 == OG_IMGH_STOCK && c13 == OG_IMGH_STOCK) ? "stock"
                                                             : "MIXED");
    ogate_log(b);
    if (c6 == OG_IMGH_FULL)
      patched++;
  }

  /* 5) sensor readout window (experimental) */
  {
    uint32_t w1 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
    uint32_t w2 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
    snprintf(b, sizeof(b), "  senwin w1=0x%08X w2=0x%08X %s\n", (unsigned)w1,
             (unsigned)w2,
             (w1 == OG_SENWIN_W1_NEW)   ? "PATCHED"
             : (w1 == OG_SENWIN_W1_OLD) ? "stock"
                                        : "UNKNOWN");
    ogate_log(b);
    if (w1 == OG_SENWIN_W1_NEW)
      patched++;
  }

  /* Optional patch #6: encoder level state (does not count in the 5/5). */
  {
    int i, bumped = 0, low = 0;
    for (i = 0; i < (int)OG_ENC_N; i++) {
      uint32_t rec = OG_ENC_TBL + (uint32_t)i * OG_ENC_REC;
      uint32_t lv = *(volatile uint32_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
      if (lv >= 60u)
        bumped++;
      else if (lv == 51u || lv == 52u)
        low++;
    }
    snprintf(b, sizeof(b),
             "  enclevel: %d record(s) >=60, %d at 51/52  (ogate.lvl=%d)\n",
             bumped, low, og_lvl);
    ogate_log(b);
  }

  /* Read-only report of PprchMvDevelop rec[19] & MultDirect md[0] (2 literal
   * slots). */
  {
    uint32_t dev_ptr = *(volatile uint32_t *)(uintptr_t)OG_DEV_LIT;
    uint32_t md_ptr = *(volatile uint32_t *)(uintptr_t)OG_MD_LIT;
    const uint8_t *rec19 =
        (const uint8_t *)(uintptr_t)(dev_ptr + OG_DEV_REC_IDX * OG_DEV_STRIDE);
    const uint8_t *md0 =
        (const uint8_t *)(uintptr_t)(md_ptr - OG_MD_LIT_OFF + OG_MD_REC0_OFF);
    uint32_t b0 = *(const volatile uint32_t *)(const void *)(rec19 + 0x04Cu);
    uint32_t b1 = *(const volatile uint32_t *)(const void *)(rec19 + 0x050u);
    uint32_t outH = *(const volatile uint32_t *)(const void *)(rec19 + 0x4F0u);
    uint32_t inH = *(const volatile uint32_t *)(const void *)(md0 + 0x03Cu);
    snprintf(b, sizeof(b), "  scaler: %s rec19=(%d,%d)->%d md0=%d  %s\n",
             dev_ptr == OG_DEV_BASE ? "ROM" : "RAM", (int)b0, (int)b1,
             (int)outH, (int)inH,
             (dev_ptr != OG_DEV_BASE && md_ptr != OG_MD_LIT_STOCK) ? "PATCHED"
                                                                   : "stock");
    ogate_log(b);
  }

  /* Patch #11 readback: the ImgDevOrcaParam.c default height. */
  snprintf(b, sizeof(b), "  orcaparam: @0x%08X = 0x%08X  %s\n",
           (unsigned)OG_ORCAP_H,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAP_H,
           *(volatile uint32_t *)(uintptr_t)OG_ORCAP_H != OG_ORCAP_H_OLD
               ? "PATCHED"
               : "stock(2160)");
  ogate_log(b);
  {
    uint32_t p1 = *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT1;
    uint32_t p2 = *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT2;
    const uint8_t *r0 = (const uint8_t *)(uintptr_t)p1;
    uint32_t h1 = *(const volatile uint32_t *)(const void *)(r0 + 0x6Cu);
    uint32_t h2 = *(const volatile uint32_t *)(const void *)(r0 + 0x78u);
    uint32_t al = *(const volatile uint32_t *)(const void *)(r0 + 0x98u);
    uint32_t yv = *(const volatile uint32_t *)(const void *)(r0 + 0x170u);
    snprintf(b, sizeof(b), "  devpath: %s h=%d/%d al=%d yuv=0x%08X  %s\n",
             (p1 == OG_DEVPATH_BASE && p2 == OG_DEVPATH_PROD_BASE) ? "ROM"
                                                                   : "RAM",
             (int)h1, (int)h2, (int)al, (unsigned)yv,
             (p1 != OG_DEVPATH_BASE && p2 != OG_DEVPATH_PROD_BASE) ? "PATCHED"
                                                                   : "stock");
    ogate_log(b);
  }

  /* Patch #12 readback: OrcaCtrlUtil + MovieRecorder #1/#2 + Orca DISP gate.
   */
  snprintf(b, sizeof(b), "  orcactrl: tbb=0x%08X mr1=0x%08X  %s\n",
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H,
           (*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB == OG_ORCAC_TBB_NEW &&
            *(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H != OG_MOVREC1_H_OLD)
               ? "PATCHED"
               : "stock");
  ogate_log(b);
  snprintf(b, sizeof(b),
           "  orcadisp: cfg=%d applied=%d w1=0x%08X w2=0x%08X  %s\n",
           og_orca_disp, og_orcadisp_applied,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCADISP_1_ADDR,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCADISP_2_ADDR,
           og_orcadisp_applied ? "PATCHED(DISP)" : "stock(MEMNAVI)");
  ogate_log(b);

  /* Patch #13 readback: live CMOS + DIGIC sensor blobs (R8_BLOB_PTRS 0x9378).
   */
  {
    uint32_t cmos = *(volatile uint32_t *)(uintptr_t)OG_R8_CMOS_PTR;
    uint32_t dig = *(volatile uint32_t *)(uintptr_t)OG_R8_DIGIC_PTR;
    if (ogate_ram_ptr_ok(cmos) && ogate_ram_ptr_ok(dig)) {
      uint32_t cv =
          *(volatile uint32_t *)(uintptr_t)(cmos + OG_R8_CMOS_ROWS_OFF);
      uint32_t dv = *(
          volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[0].off + 4u);
      uint32_t dv3 = *(
          volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[3].off + 4u);
      snprintf(b, sizeof(b),
               "  sblob: cmos=0x%08X dig=0x%08X dig3=0x%04X  %s\n",
               (unsigned)cv, (unsigned)dv, (unsigned)dv3,
               (cv == OG_R8_CMOS_ROWS_NEW && dv == og_r8_digic_cells[0].val)
                   ? "PATCHED(4120)"
                   : "stock(3496)");
      ogate_log(b);
    }
  }
  /* Direction A readback: row 6 (50/60p) & row 13 (24/25/30p) sensor slot &
   * daf_mode. */
  {
    uint32_t sv6 = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW6_ADDR;
    uint32_t sv = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR;
    uint32_t w0 = *(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR;
    uint32_t w1 = *(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W1_ADDR;
    snprintf(b, sizeof(b), "  slot6/13: r6=%d r13=%d  %s\n", (int)sv6, (int)sv,
             (sv6 == OG_SLOT_ROW6_NEW && sv == OG_SLOT_ROW13_NEW)
                 ? "PATCHED(r6+r13->slot0)"
             : sv == OG_SLOT_ROW13_NEW ? "PATCHED(slot0)"
                                       : "stock(slot6)");
    ogate_log(b);
    if (og_allow_hfr || sv6 == OG_SLOT_ROW6_NEW) {
      snprintf(b, sizeof(b),
               "  row6_t: T0=0x%08X T2=0x%08X T3=0x%08X T4=0x%08X T6=0x%08X\n",
               (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D090u,
               (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D518u,
               (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D75Cu,
               (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D9A0u,
               (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DE28u);
      ogate_log(b);
    }
    uint32_t dm_main = *(volatile uint32_t *)(uintptr_t)OG_DAFCAP_MAIN_LIT;
    uint32_t dm_fact = *(volatile uint32_t *)(uintptr_t)OG_DAFCAP_FACT_LIT;
    snprintf(
        b, sizeof(b), "  dafmode: w0=0x%08X w1=0x%08X  %s\n", (unsigned)w0,
        (unsigned)w1,
        (w0 == OG_DAFMODE_W0_NEW && w1 == OG_DAFMODE_W1_NEW)   ? "PATCHED(col2)"
        : (w0 == OG_DAFMODE_W0_OLD && w1 == OG_DAFMODE_W1_OLD) ? "stock(col4)"
                                                               : "MIXED");
    ogate_log(b);
    snprintf(
        b, sizeof(b), "  dafcap: main=0x%08X fact=0x%08X  %s\n",
        (unsigned)dm_main, (unsigned)dm_fact,
        (dm_main != OG_DAFCAP_MAIN_BASE && dm_fact != OG_DAFCAP_FACT_BASE)
            ? "PATCHED(mode6)"
        : (dm_main == OG_DAFCAP_MAIN_BASE && dm_fact == OG_DAFCAP_FACT_BASE)
            ? "stock"
            : "MIXED");
    ogate_log(b);
  }
  {
    uint32_t p0 = *(volatile uint32_t *)(uintptr_t)og_post_slots[0];
    uint32_t th_live = *(volatile uint32_t *)(uintptr_t)(p0 + 0x58u);
    uint32_t rat_num = *(volatile uint32_t *)(uintptr_t)(p0 + 0xC8u);
    uint32_t rat_den = *(volatile uint32_t *)(uintptr_t)(p0 + 0xD0u);
    snprintf(b, sizeof(b), "  postdev: %s outH=%d ratio=%d:%d  %s\n",
             p0 == og_post_stock[0] ? "ROM" : "RAM", (int)th_live, (int)rat_num,
             (int)rat_den,
             (og_postdev_applied && p0 != og_post_stock[0]) ? "PATCHED"
                                                            : "stock");
    ogate_log(b);
  }

  {
    int r_ok;
    if (og_hfr_10bit) {
      /* 10-bit 50p layout: Ring 7 / CME 10, M1 105.50, M2..M4 in Heap 5 (heap-id cell stock
       * 0x9814348C), Pool11 -8, Suite A 0x80 (checked by sA in the HEAP line, not here). */
      r_ok = *(volatile uint32_t *)(uintptr_t)0xE053BBB4u == 0xF8C42107u &&
             *(volatile uint32_t *)(uintptr_t)0xE053BBB0u == 0x220AFAA6u &&
             *(volatile uint32_t *)(uintptr_t)0xE09030D4u == 0x06980000u &&
             *(volatile uint32_t *)(uintptr_t)0xE05AC4A0u == 0x1ADBC8C0u &&
             *(volatile uint32_t *)(uintptr_t)0xE0902F38u == 0x9814348Cu;
    } else r_ok = og_allow_hfr
                   ? (*(volatile uint32_t *)(uintptr_t)0xE053BBB4u == 0xF8C42107u &&
                      (*(volatile uint32_t *)(uintptr_t)0xE053BBB0u == 0x220AFAA6u ||
                       *(volatile uint32_t *)(uintptr_t)0xE053BBB0u == 0x2207FAA6u) &&
                      (*(volatile uint32_t *)(uintptr_t)0xE09030D4u == 0x06980000u ||
                       *(volatile uint32_t *)(uintptr_t)0xE09030D4u == 0x06A40000u) &&
                      *(volatile uint32_t *)(uintptr_t)0xE05AC4A0u == 0x189BC8C0u &&
                      (*(volatile uint32_t *)(uintptr_t)0xE0902F38u == 0x200B348Cu ||
                       *(volatile uint32_t *)(uintptr_t)0xE0902F38u == 0x2001348Cu))
                   : (*(volatile uint32_t *)(uintptr_t)0xE053BBB4u == 0xF8C42105u &&
                      *(volatile uint32_t *)(uintptr_t)0xE09030D4u == 0x05500000u &&
                      *(volatile uint32_t *)(uintptr_t)0xE05AC4A0u == 0x1ADBC8C0u);
    snprintf(b, sizeof(b),
             "  encpool: R2=0x%08X C2=0x%08X M1=0x%08X hid=0x%08X B1=0x%08X "
             "sl=0x%08X cvrm=0x%08X hevc=%d  %s\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE053BBB4u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE053BBB0u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE09030D4u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902F38u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC300u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC4A0u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05E77F8u,
             (int)*(volatile uint32_t *)(uintptr_t)0xE222ACECu,
             (r_ok &&
              *(volatile uint32_t *)(uintptr_t)0xE05AC300u == 0x900370C8u &&
              *(volatile uint32_t *)(uintptr_t)0xE05E77F8u == 0x6F34F5B6u &&
              *(volatile uint32_t *)(uintptr_t)0xE222ACECu == 61u)
                 ? "PATCHED"
                 : "stock");
    ogate_log(b);
  }

  snprintf(b, sizeof(b), "  hivtbl: voff=0x%08X vir=0x%08X  %s\n",
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0615010u,
           (unsigned)*(volatile uint32_t *)(uintptr_t)0xE061513Cu,
           (*(volatile uint32_t *)(uintptr_t)0xE0615010u == 0x090E1414u &&
            *(volatile uint32_t *)(uintptr_t)0xE061513Cu == 0x080D1313u)
               ? "PATCHED(3:2-264)"
               : "stock(16:9-224)");
  ogate_log(b);

  snprintf(b, sizeof(b), "  aegrid: winH=%d,%d rod25=%d  %s\n",
           (int)*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu,
           (int)*(volatile uint32_t *)(uintptr_t)0xE13ABD0Cu,
           (int)(*(volatile uint32_t *)(uintptr_t)0xE138D60Cu & 0xFFFFu),
           (*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu == 4000u &&
            *(volatile uint32_t *)(uintptr_t)0xE13ABD0Cu == 3996u)
               ? "PATCHED(4000/3996)"
               : "stock(3376/3372)");
  ogate_log(b);
  {
    uint32_t t2_30 = *(volatile uint32_t *)(uintptr_t)0xE138D608u;
    uint32_t t2 = *(volatile uint32_t *)(uintptr_t)0xE138D60Cu;
    uint32_t t4 = *(volatile uint32_t *)(uintptr_t)0xE138DA94u;
    uint32_t t6_30 = *(volatile uint32_t *)(uintptr_t)0xE138DF18u;
    uint32_t t6 = *(volatile uint32_t *)(uintptr_t)0xE138DF1Cu;
    snprintf(b, sizeof(b),
             "  timing: t2_30=0x%08X t2=0x%08X t4=0x%08X t6_30=0x%08X "
             "t6=0x%08X  %s\n",
             (unsigned)t2_30, (unsigned)t2, (unsigned)t4, (unsigned)t6_30,
             (unsigned)t6,
             (t2_30 == 0x04DC0000u && t2 == 0x08140814u && t4 == 0x031E031Eu &&
              t6_30 == 0x2FA00000u && t6 == 0x47694769u)
                 ? "PATCHED(slot0:30p=1244/12192,24/25p=2068)"
             : (t2 == 0x08140814u && t4 == 0x031E031Eu && t6 == 0x47694769u)
                 ? "PATCHED(slot0:2068/798)"
             : (t2 == 0x05320532u && t6 == 0x34583458u)
                 ? "PATCHED(sblob:1330/13400)"
             : t2 == 0x05320532u ? "PATCHED(1330)"
             : (t2 == 0x04960496u && t4 == 0x031F031Fu && t6 == 0x2DA62DA6u)
                 ? "stock(1174/799)"
                 : "MIXED");
    ogate_log(b);
  }
  snprintf(b, sizeof(b),
           "  rawpipe: sap=%d mvraw=%d sapio=%d obi=%d shd=%d cshd=%d\n",
           og_sapall_applied, og_mvraw_applied, og_sapio_applied,
           og_obi_applied, og_shditg_applied, og_cshd_applied);
  ogate_log(b);
  snprintf(b, sizeof(b), "  shditg: @0x%08X = 0x%08X  %s\n",
           (unsigned)OG_SHDITG_LIT,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SHDITG_LIT,
           *(volatile uint32_t *)(uintptr_t)OG_SHDITG_LIT == OG_SHDITG_BASE
               ? "stock(3388)"
               : "PATCHED(4020)");
  ogate_log(b);
  snprintf(b, sizeof(b), "  cshd: h=%d yOff=%d  %s\n",
           (int)*(volatile uint32_t *)(uintptr_t)0xE1F7251Cu,
           (int)*(volatile uint32_t *)(uintptr_t)0xE1F7252Cu,
           *(volatile uint32_t *)(uintptr_t)0xE1F7251Cu == 4020u
               ? "PATCHED(4020)"
               : "stock(3388)");
  ogate_log(b);
  {
    uint32_t v0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0;
    uint32_t v1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1;
    snprintf(b, sizeof(b), "  orbitram: v0=0x%08X v1=0x%08X  %s\n",
             (unsigned)v0, (unsigned)v1,
             (v0 == OG_ORBIT_FULL_SZ && v1 == OG_ORBIT_FULL_SZ)
                 ? "PATCHED(4120)"
                 : "stock");
    ogate_log(b);
  }
  {
    uint32_t m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
      if (ogate_ram_ptr_ok(m)) {
        int s, n_subs = 0;
        uint32_t e01 = m + OG_MNAV_E01_OFS;
        uint32_t e12 = m + OG_MNAV_E12_OFS;
        uint32_t reg01 = *(volatile uint32_t *)(uintptr_t)(e01 + 0u);
        uint32_t ofs01 = *(volatile uint32_t *)(uintptr_t)(e01 + 4u);
        uint32_t sz01 = *(volatile uint32_t *)(uintptr_t)(e01 + 8u);
        uint32_t cnt01 = *(volatile uint32_t *)(uintptr_t)(e01 + 12u);
        uint32_t reg12 = *(volatile uint32_t *)(uintptr_t)(e12 + 0u);
        uint32_t ofs12 = *(volatile uint32_t *)(uintptr_t)(e12 + 4u);
        uint32_t sz12 = *(volatile uint32_t *)(uintptr_t)(e12 + 8u);
        uint32_t cnt12 = *(volatile uint32_t *)(uintptr_t)(e12 + 12u);
        for (s = 0; s < 10; s++)
          if (og_mnav_kind[s])
            n_subs++;
        snprintf(b, sizeof(b),
                 "  mnav m7: e01=r%d:0x%X/0x%08X x%d e12=r%d:0x%X/0x%08X x%d "
                 "subs=%d  %s\n",
                 (int)reg01, (unsigned)ofs01, (unsigned)sz01, (int)cnt01,
                 (int)reg12, (unsigned)ofs12, (unsigned)sz12, (int)cnt12,
                 n_subs,
                 (reg01 == 3u && sz01 == OG_MNAV_E01_SZ_NEW && cnt01 == 3u &&
                  reg12 == 4u && sz12 == OG_MNAV_E12_SZ_NEW && cnt12 == 3u)
                     ? "PATCHED(r3:15Mx3+r4:23.6Mx3)"
                 : (sz01 == OG_MNAV_E01_SZ_NEW && sz12 == OG_MNAV_E12_SZ_NEW)
                     ? "PATCHED(15Mx2+23.6Mx2)"
                     : "stock");
        ogate_log(b);
      }
    }

  /* Patch #10 readback: live RAM 4K frame-size pairs. */
  {
    int n = 0, stock = 0;
    uint32_t a;
    for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u) {
      if (*(volatile uint32_t *)(uintptr_t)a != OG_ENC_LIVE_W)
        continue;
      {
        uint32_t h = *(volatile uint32_t *)(uintptr_t)(a + 4u);
        if (h == (uint32_t)og_th)
          n++;
        else if (h == OG_ENC_LIVE_H)
          stock++;
      }
    }
    snprintf(b, sizeof(b), "  live enc: %d pair(s) at %d, %d still 2160\n", n,
             (int)og_th, stock);
    ogate_log(b);
  }

  /* Patch #9 readback: live DRAM sensor window words. */
  {
    int n = 0;
    uint32_t a;
    for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u) {
      uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
      if (v == OG_LIVE_W1_NEW || v == OG_LIVE_W2_NEW)
        n++;
    }
    snprintf(b, sizeof(b), "  live window: %d full-height word(s) %s\n", n,
             n ? "PATCHED" : "(stock 3368)");
    ogate_log(b);
  }

  /* Patch #8 readback: TBB entry + the two EncDrvWrapper body words.
   * The TBB word must show idx5 = 0x0D, otherwise the UHD path still jumps
   * into the middle of the body and the width is never stored. */
  snprintf(b, sizeof(b),
           "  encsize2: tbb=0x%08X s2=0x%08X s4=0x%08X s5=0x%08X s6=0x%08X  "
           "%s\n",
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S2,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S4,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S5,
           (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S6,
           (*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB == OG_ENCSZ_TBB_NEW &&
            *(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S6 == OG_ENCSZ_S6_NEW)
               ? "PATCHED"
               : "stock");
  ogate_log(b);

  /* Downstream live values: what Canon will actually use. */
  {
    const uint32_t WIN = 0xE1F64724u;
    snprintf(b, sizeof(b),
             "  OutImageSize col6=%dx%d col12=%dx%d col13=%dx%d\n",
             (int)*(volatile uint32_t *)(WIN + 6u * 16u),
             (int)*(volatile uint32_t *)(WIN + 6u * 16u + 4u),
             (int)*(volatile uint32_t *)(WIN + 12u * 16u),
             (int)*(volatile uint32_t *)(WIN + 12u * 16u + 4u),
             (int)*(volatile uint32_t *)(WIN + 13u * 16u),
             (int)*(volatile uint32_t *)(WIN + 13u * 16u + 4u));
    ogate_log(b);
  }

  snprintf(b, sizeof(b), "==== VERIFY: %d/5 groups PATCHED ====\n", patched);
  ogate_log(b);
  NotifyBox(4000, "OG verify: %d/5 patched", patched);
}

static void ogate_restore_mnav_ram(void) {
  int s;
  if (ogate_ram_ptr_ok(og_mnav_obj)) {
    for (s = 0; s < 10; s++) {
      uint32_t e00 = og_mnav_obj + og_mnav_subs[s].ofs + 0x00u * 16u;
      uint32_t e01 = og_mnav_obj + og_mnav_subs[s].ofs + 0x01u * 16u;
      uint32_t e12 = og_mnav_obj + og_mnav_subs[s].ofs + 0x12u * 16u;
      if (og_mnav_kind[s] == 4u) {
        *(volatile uint32_t *)(uintptr_t)(e00 + 8u) = OG_MNAV_E00_SZ_OLD;
        ogate_clean_ram_u32(e00 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e00 + 12u) = OG_MNAV_E00_CNT_OLD;
        ogate_clean_ram_u32(e00 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 0u) = 4u;
        ogate_clean_ram_u32(e01 + 0u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 4u) = 0u;
        ogate_clean_ram_u32(e01 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_OLD;
        ogate_clean_ram_u32(e01 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_OLD;
        ogate_clean_ram_u32(e01 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 0u) = 4u;
        ogate_clean_ram_u32(e12 + 0u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_OLD;
        ogate_clean_ram_u32(e12 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
        ogate_clean_ram_u32(e12 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = 2u;
        ogate_clean_ram_u32(e12 + 12u);
      } else if (og_mnav_kind[s] == 1u) {
        *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_OLD;
        ogate_clean_ram_u32(e01 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_OLD;
        ogate_clean_ram_u32(e01 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_OLD;
        ogate_clean_ram_u32(e12 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
        ogate_clean_ram_u32(e12 + 8u);
      } else if (og_mnav_kind[s] == 2u) {
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
        ogate_clean_ram_u32(e12 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = 3u;
        ogate_clean_ram_u32(e12 + 12u);
      }
      og_mnav_kind[s] = 0u;
    }
  } else {
    memset(og_mnav_kind, 0, sizeof(og_mnav_kind));
  }
}

static void ogate_finish_deferred_revert(void) {
  if (og_mnav_applied) {
    ogate_restore_mnav_ram();
    og_mnav_applied = 0;
    ogate_log("revert mnav done\n");
  }
  if (og_sblob_applied) {
    ogate_restore_blobs_ram();
    og_sblob_applied = 0;
    ogate_log("revert sblob done\n");
  }
  og_defer_revert = 0;
}

/* Revert everything this module applied, without a reboot.
 * unpatch_memory() is the patch API's counterpart to apply_patches(). */
static void ogate_revert_impl(int force_ram) {
  char b[256];
  int i, ok = 0;

  if (!og_applied && !og_tbl_applied && !og_pbidx_applied &&
      !og_enccls_applied && !og_imgh_applied && !og_senwin_applied &&
      !og_lvl_applied && !og_scaler_applied && !og_encsz_applied &&
      !og_live_applied && !og_enclive_applied && !og_orcap_applied &&
      !og_devpath_applied && !og_orcactrl_applied && !og_sblob_applied &&
      !og_ae_applied && !og_postdev_applied && !og_encpool_applied &&
      !og_canvas_applied && !og_timing_applied && !og_sapall_applied &&
      !og_hivtbl_applied && !og_mvraw_applied && !og_sapio_applied &&
      !og_obi_applied && !og_shditg_applied && !og_cshd_applied &&
      !og_mnav_applied && !og_slot_applied && !og_slot_pending &&
      !og_live_armed && !og_sblob_pending && !og_apply_pending &&
      !og_defer_revert && !og_orcadisp_applied) {
    NotifyBox(2500, "OG: nothing applied");
    return;
  }

  og_unpatch_failed = 0;

  /* Disarm pending apply & 1 Hz / REC re-patch FIRST so CBRs cannot
   * re-dirty RAM mid-revert. */
  og_sblob_pending = 0;
  og_slot_pending = 0;
  og_apply_pending = 0;
  og_live_armed = 0;
  og_armed_valid = 0;
  og_mode_changed = 0;
  og_allow_hfr = 0;
  og_hfr_10bit = 0;
  og_force_sblob = 0;

  if (!force_ram && (og_sblob_applied || og_mnav_applied) &&
      !ogate_safe_point()) {
    og_defer_revert = 1;
    og_auto_return_lv = 1;
    ogate_log("revert: auto-cycling Canon MENU to enter safe point\n");
    ogate_auto_cycle_lv();
    NotifyBox(5000, "OG revert: press Canon MENU or PLAY once");
    return;
  }

  if (og_pbidx_applied) {
    ogate_unpatch((uintptr_t)OG_PB_SIZEIDX_ADDR);
    ogate_unpatch((uintptr_t)OG_PB_COMPATI_OK_ADDR);
    ogate_unpatch((uintptr_t)OG_PB_SZIDX2_ADDR);
    og_pbidx_applied = 0;
    snprintf(b, sizeof(b), "revert pbidx now=0x%08X\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR);
    ogate_log(b);
    ok++;
  }

  if (og_enccls_applied) {
    ogate_unpatch((uintptr_t)OG_ENC_CLASS_ADDR);
    og_enccls_applied = 0;
    snprintf(b, sizeof(b), "revert enccls now=0x%08X\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR);
    ogate_log(b);
    ok++;
  }
  if (og_imgh_applied) {
    ogate_unpatch((uintptr_t)OG_IMGH_COL6_ADDR);
    ogate_unpatch((uintptr_t)OG_IMGH_COL13_ADDR);
    og_imgh_applied = 0;
    snprintf(b, sizeof(b), "revert imgsize now: 0x%08X 0x%08X\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR);
    ogate_log(b);
    ok++;
  }

  if (og_slot_applied) {
    ogate_unpatch_addrs(og_slot_paddrs, og_slot_np);
    og_slot_np = 0;
    if (og_dafmode_np > 0) {
      ogate_unpatch_addrs(og_dafmode_paddrs, og_dafmode_np);
      og_dafmode_np = 0;
    }
    if (og_dafcap_np > 0) {
      ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
      og_dafcap_np = 0;
    }
    og_slot_applied = 0;
    snprintf(b, sizeof(b),
             "revert slot13 now=%d dafmode=0x%08X dafcap=0x%08X\n",
             (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFCAP_MAIN_LIT);
    ogate_log(b);
    ok++;
  }
  if (og_lvl_applied) {
    ogate_unpatch_addrs(og_enclevel_paddrs, og_enclevel_np);
    og_enclevel_np = 0;
    og_lvl_applied = 0;
    ogate_log("revert enclevel done\n");
    ok++;
  }
  if (og_senwin_applied) {
    ogate_unpatch((uintptr_t)OG_SENWIN_W1_ADDR);
    ogate_unpatch((uintptr_t)OG_SENWIN_W2_ADDR);
    og_senwin_applied = 0;
    snprintf(b, sizeof(b), "revert senwin now: 0x%08X 0x%08X\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR);
    ogate_log(b);
    ok++;
  }
  if (og_applied) {
    ogate_unpatch((uintptr_t)OG_INSN_ADDR);
    og_applied = 0;
    ok++;
    snprintf(b, sizeof(b),
             "revert vsize insn @0x%08X -> reads 0x%08X, vsize(2,6)=%d\n",
             (unsigned)OG_INSN_ADDR,
             (unsigned)*(volatile uint32_t *)OG_INSN_ADDR, ogate_vsize(2, 6));
    ogate_log(b);
  }

  if (og_hfr_flag_applied) {
    ogate_unpatch((uintptr_t)0xE05AD030u);
    og_hfr_flag_applied = 0;
    ogate_log("revert hfrflag done\n");
    ok++;
  }
  og_shditg_skipped = 0;
  og_cshd_skipped = 0;
  if (og_cshd_applied) {
    ogate_unpatch_addrs(og_cshd_paddrs, og_cshd_np);
    og_cshd_np = 0;
    og_cshd_applied = 0;
    ogate_log("revert cshd done\n");
    ok++;
  }

  if (og_shditg_applied) {
    ogate_unpatch((uintptr_t)OG_SHDITG_LIT);
    og_shditg_applied = 0;
    ogate_log("revert shditg done\n");
    ok++;
  }

  if (og_obi_applied) {
    ogate_unpatch((uintptr_t)OG_OBI_LIT);
    og_obi_applied = 0;
    ogate_log("revert obi done\n");
    ok++;
  }

  if (og_sapio_applied) {
    ogate_unpatch((uintptr_t)OG_SAPIO1_LIT);
    ogate_unpatch((uintptr_t)OG_SAPIO_LIT);
    og_sapio_applied = 0;
    ogate_log("revert sapio done\n");
    ok++;
  }

  if (og_mvraw_applied) {
    ogate_unpatch((uintptr_t)OG_MVRAW_LIT);
    og_mvraw_applied = 0;
    ogate_log("revert mvraw done\n");
    ok++;
  }

  if (og_hivtbl_applied) {
    ogate_unpatch_addrs(og_hivtbl_paddrs, og_hivtbl_np);
    og_hivtbl_np = 0;
    og_hivtbl_applied = 0;
    ogate_log("revert hivtbl done\n");
    ok++;
  }

  if (og_sapall_applied) {
    ogate_hivshd_bypass_revert();
    ogate_hivshd_bypass_revert();
    ogate_orbit_ram_revert();
    ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
    og_sapall_np = 0;
    og_sapall_applied = 0;
    ogate_log("revert sapall done\n");
    ok++;
  }

  if (og_timing_applied) {
    ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
    og_timing_np = 0;
    og_timing_applied = 0;
    ogate_log("revert timing done\n");
    ok++;
  }

  if (og_encpool_applied) {
    ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
    og_encpool_np = 0;
    og_encpool_applied = 0;
    ogate_log("revert encpool done\n");
    ok++;
  }

  if (og_postdev_applied) {
    for (i = 0; i < OG_POST_SLOTS_N; i++) {
      *(volatile uint32_t *)(uintptr_t)og_post_slots[i] = og_post_stock[i];
      ogate_clean_ram_u32(og_post_slots[i]);
    }
    ogate_lv_win_revert();
    og_postdev_applied = 0;
    ogate_log("revert postdev done\n");
    ok++;
  }

  if (og_canvas_applied) {
    ogate_unpatch_addrs(og_canvas_paddrs, og_canvas_np);
    og_canvas_np = 0;
    og_canvas_applied = 0;
    ogate_log("revert canvas done\n");
    ok++;
  }

  if (og_ae_applied) {
    ogate_unpatch_addrs(og_ae_paddrs, og_ae_np);
    og_ae_np = 0;
    og_ae_applied = 0;
    ogate_log("revert aegrid done\n");
    ok++;
  }

  if (og_mnav_applied || og_sblob_applied) {
    if (force_ram || ogate_safe_point()) {
      if (og_mnav_applied)
        ok++;
      if (og_sblob_applied)
        ok++;
      ogate_finish_deferred_revert();
    } else {
      og_defer_revert = 1;
      ogate_log("revert mnav/sblob deferred until safe point\n");
    }
  }

  if (og_orcadisp_applied) {
    ogate_unpatch((uintptr_t)OG_ORCADISP_1_ADDR);
    ogate_unpatch((uintptr_t)OG_ORCADISP_2_ADDR);
    og_orcadisp_applied = 0;
    ogate_log("revert orcadisp done\n");
    ok++;
  }

  if (og_orcactrl_applied) {
    ogate_unpatch((uintptr_t)OG_ORCAC_TBB);
    ogate_unpatch((uintptr_t)OG_ORCAC_C20);
    ogate_unpatch((uintptr_t)OG_ORCAC_C24);
    ogate_unpatch((uintptr_t)OG_ORCAC_C28);
    ogate_unpatch((uintptr_t)OG_ORCAC_C2C);
    ogate_unpatch((uintptr_t)OG_MOVREC1_H);
    ogate_unpatch((uintptr_t)OG_MOVREC2_LO);
    ogate_unpatch((uintptr_t)OG_MOVREC2_HI);
    og_orcactrl_applied = 0;
    ogate_log("revert orcactrl done\n");
    ok++;
  }

  if (og_orcap_applied) {
    ogate_unpatch((uintptr_t)OG_ORCAP_H);
    og_orcap_applied = 0;
    ogate_log("revert orcaparam done\n");
    ok++;
  }

  if (og_devpath_applied) {
    ogate_unpatch((uintptr_t)OG_DEVPATH_LIT0);
    ogate_unpatch((uintptr_t)OG_DEVPATH_LIT1);
    ogate_unpatch((uintptr_t)OG_DEVPATH_LIT2);
    ogate_unpatch((uintptr_t)OG_DEVPATH_LIT3);
    og_devpath_applied = 0;
    ogate_log("revert devpath done\n");
    ok++;
  }

  if (og_scaler_applied) {
    ogate_unpatch((uintptr_t)OG_DEV_LIT);
    ogate_unpatch((uintptr_t)OG_MD_LIT);
    og_scaler_applied = 0;
    og_scaler_inh_patched = 0;
    ogate_log("revert scaler done\n");
    ok++;
  }

  if (og_enclive_applied) {
    int j;
    for (j = 0; j < og_enclive_n; j++) {
      *(volatile uint32_t *)(uintptr_t)og_enclive_addr[j] = og_enclive_old[j];
      ogate_clean_ram_u32(og_enclive_addr[j]);
    }
    og_enclive_n = 0;
    og_enclive_applied = 0;
    ogate_log("revert live enc done\n");
    ok++;
  }

  if (og_live_applied) {
    int j;
    for (j = 0; j < og_live_n; j++) {
      *(volatile uint32_t *)(uintptr_t)og_live_addr[j] = og_live_old[j];
      ogate_clean_ram_u32(og_live_addr[j]);
    }
    og_live_n = 0;
    og_live_applied = 0;
    ogate_log("revert live window done\n");
    ok++;
  }

  if (og_encsz_applied) {
    ogate_unpatch((uintptr_t)OG_ENCSZ_TBB);
    ogate_unpatch((uintptr_t)OG_ENCSZ_S2);
    ogate_unpatch((uintptr_t)OG_ENCSZ_S4);
    ogate_unpatch((uintptr_t)OG_ENCSZ_S5);
    ogate_unpatch((uintptr_t)OG_ENCSZ_S6);
    og_encsz_applied = 0;
    ogate_log("revert encsize2 done\n");
    ok++;
  }

  if (og_tbl_applied) {
    ogate_unpatch_addrs(og_tbl_paddrs, og_tbl_np);
    og_tbl_np = 0;
    og_tbl_applied = 0;
    ok++;
    for (i = 0; i < OG_TBL_COUNT; i++) {
      uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
      snprintf(b, sizeof(b), "revert rec[%d] height now %d\n", OG_TBL_FIRST + i,
               (int)*(volatile uint32_t *)(rec + 4));
      ogate_log(b);
    }
  }

  og_applied_th = 0;
  og_applied_layout = 0;
  snprintf(ogate_msg, sizeof(ogate_msg),
           og_unpatch_failed ? "revert incomplete" : "reverted");
  if (og_unpatch_failed) {
    snprintf(b, sizeof(b), "revert INCOMPLETE: %d patch(es) still in place\n",
             og_unpatch_failed);
    ogate_log(b);
    NotifyBox(6000, "OG revert incomplete (%d): reboot", og_unpatch_failed);
  } else if (og_defer_revert)
    NotifyBox(4000, "OG reverted (%d grp, RAM deferred)", ok);
  else
    NotifyBox(4000, "OG reverted (%d group(s))", ok);
}

static void ogate_revert(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("revert"))
    return;
  ogate_revert_impl(0);
}

static MENU_UPDATE_FUNC(ogate_status_upd) {
  int n = (og_pbidx_applied ? 1 : 0) + (og_enccls_applied ? 1 : 0) +
          (og_imgh_applied ? 1 : 0) + (og_tbl_applied ? 1 : 0) +
          (og_scaler_applied ? 1 : 0) + (og_encsz_applied ? 1 : 0);
  if (og_apply_pending)
    MENU_SET_VALUE("PENDING -> press MENU");
  else if (og_defer_revert)
    MENU_SET_VALUE("REVERT -> press MENU");
  else if (og_encsz_applied && (og_scaler_applied || og_postdev_applied))
    MENU_SET_VALUE("ON (%dx%d%s)", 3840, og_th, og_lvl_applied ? " L6.1" : "");
  else if (n > 0)
    MENU_SET_VALUE("PARTIAL (%d/6)", n);
  else
    MENU_SET_VALUE("OFF");
}

static const int og_video_ar_heights[5] = {2560, 2024, 1920, 1608, 1424};
static const char *const og_video_ar_names[5] = {
    "3:2 OpenGate (2560)", "1.90:1 DCI (2024)",  "2.00:1 Univis (1920)",
    "2.39:1 Scope (1608)", "2.70:1 XPan (1424)",
};

static void ogate_enable_all(void *priv, int delta);

/* Apply an output height: revert whatever the previous height applied, then
 * run the full enable. ogate_revert() clears og_allow_hfr on purpose (a
 * plain revert must return to 24-30p), so the HFR guard the caller set is
 * saved and restored around the revert - otherwise enable_all() silently
 * takes the slot0 branch and records at
 * <= 30 fps while the log claims sblob/row6 (review HIGH #1). */
static void ogate_apply_height(uint32_t th) {
  int keep_hfr = og_allow_hfr;
  int keep_hfr10 = og_hfr_10bit;
  int keep_sblob = og_force_sblob;

  og_th = th;
  if (og_encsz_applied || og_orcactrl_applied || og_scaler_applied ||
      og_tbl_applied || og_orcap_applied || og_devpath_applied ||
      og_postdev_applied || og_encpool_applied) {
    if (og_applied_th != (int)th ||
        og_applied_layout != ogate_layout_id()) {
      ogate_revert(0, 0);
      if (og_defer_revert)
        return;
    }
  }
  og_allow_hfr = keep_hfr;
  og_hfr_10bit = keep_hfr10;
  og_force_sblob = keep_sblob;
  /* sets og_applied_th itself, once something is really applied */
  ogate_enable_all(0, 0);
}

static void ogate_apply_preset(int idx) {
  if (ogate_refuse_recording("preset"))
    return;
  if (idx < 0 || idx > 4)
    idx = 0;
  og_video_ar = idx;
  ogate_apply_height(og_video_ar_heights[idx]);
}

static void ogate_apply_xpan_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_preset(4);
}

static void ogate_apply_scope_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_preset(3);
}

static void ogate_apply_univis_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_preset(2);
}

static void ogate_apply_dci_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_preset(1);
}

static void ogate_apply_og32_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (og_sblob_applied) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_allow_hfr = 0;
  og_hfr_10bit = 0;
  og_force_sblob = 0;
  ogate_log("preset: Open Gate 8/10-bit (24/25/30p)\n");
  ogate_apply_preset(0);
}

static void ogate_apply_og32_30p(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (og_slot_applied) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_allow_hfr = 0;
  og_hfr_10bit = 0;
  og_force_sblob = 1;
  ogate_log("preset: Open Gate slot6 sblob exp (T2=1330/T6=13400us)\n");
  ogate_apply_preset(0);
}

static void ogate_apply_og32_hfr(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 0;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: Open Gate 50/60p (slot0 row6->0, fps guard <= 60)\n");
  ogate_apply_preset(0);
}

/* Separate 10-bit 4K50 preset: same geometry as the 50/60p preset but M1 106.25 MiB, so the
 * proven 8-bit layout (M1 105.50) is never changed by 10-bit experiments. */
static void ogate_apply_og32_hfr10(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 1;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: Open Gate 50/60p 10-bit (ring7/cme10, SuiteA 0x80 heap5=166M, M2..M4 heap5)\n");
  ogate_apply_preset(0);
}

/* 4K50 "Tall" preset (experiment): see CLAUDE_REVIEW_4K50_PLAN.md */
static void ogate_apply_og50_tall(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 0;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: 4K50 Tall 3840x2384 (slot0 row6->0)\n");
  ogate_apply_height(2384u);
}

/* Pre-reserve all 64 kB ROM pages ogate_enable_all() will touch in ONE
 * mmu_reserve_pages_for_patches() call so patch_mmu allocates them in
 * 4-page blocks (~2.2 MB total) instead of ~20 separate 1-page calls
 * (~3.4 MB due to 64 kB alignment padding per call, which caused
 * System::Memory.c:278 [MEM] NG AllocateMemory on 4K 50p). */
static int ogate_pre_reserve_mmu(int want_og, int want_sblob) {
  static const uint32_t base_pages[8] = {
      0xE0B195DCu, /* pbidx */
      0xE05ADABCu, /* encsize + encpool B1/B2/P11 */
      0xE05CF0ACu, /* encsize2 */
      0xE017E888u, /* orcaparam + devpath lit2/3 */
      0xE074D6D8u, /* devpath lit0/1 */
      0xE09D1C08u, /* orcactrl */
      0xE07BCDE0u, /* MovieRecorder H */
      0xE1F80BACu, /* 4K size table */
  };
  static const uint32_t og_pages[14] = {
      0xE0902C80u, /* encpool M1..M4/ring */
      0xE053BBB4u, /* encpool R2 */
      0xE222996Cu, /* encpool H264/HEVC/HFR */
      0xE05E77F8u, /* encpool CVrmCalc HeightCMEReduct */
      0xE066BF48u, /* AF/face canvas */
      0xE1F64788u, /* OutImageSize + sapall + DefMk2 */
      0xE13AB68Cu, /* AE 3:2 grid */
      0xE138D608u, /* timing T0..T6 + HFR */
      0xE0615010u, /* HIVSHD 3:2 lookup */
      0xE0C0BA50u, /* MvRawPro literal */
      0xE0BE26D0u, /* SapInOut literal */
      0xE0CB40C4u, /* ObInteg literal */
      0xE0CC3138u, /* ShadingItg literal */
      0xE1F7251Cu, /* ColorCshd */
  };
  static const uint32_t slot0_pages[3] = {
      0xE0731A14u, /* dafcap literals */
      0xE0C2277Cu, /* dafmode */
      0xE1393CB4u, /* slot row6/13 -> 0 */
  };
  struct patch p[32];
  char b[96];
  int i, n = 0, rc_res, heap = GetFreeMemForAllocateMemory();

  memset(p, 0, sizeof(p));
  for (i = 0; i < 8; i++)
    p[n++].addr = (uint8_t *)(uintptr_t)base_pages[i];
  if (og_th >= 2160)
    p[n++].addr = (uint8_t *)(uintptr_t)0xE021370Cu; /* scaler literals */
  if (want_og) {
    for (i = 0; i < 14; i++)
      p[n++].addr = (uint8_t *)(uintptr_t)og_pages[i];
    if (!want_sblob) {
      for (i = 0; i < 3; i++)
        p[n++].addr = (uint8_t *)(uintptr_t)slot0_pages[i];
    }
    if (og_orca_disp)
      p[n++].addr = (uint8_t *)(uintptr_t)0xE09E7A88u;
    if (og_hfr_10bit)
      p[n++].addr = (uint8_t *)(uintptr_t)0xE0770BCCu; /* Suite A 0x80 */
  } else if (og_lvl >= 51) {
    p[n++].addr = (uint8_t *)(uintptr_t)0xE222996Cu;
  }
  for (i = 0; i < n; i++) {
    p[i].size = 4;
    p[i].keep_rom_memtype = 1;
  }
  rc_res = mmu_reserve_pages_for_patches(p, (uint32_t)n);
  snprintf(b, sizeof(b),
           "enable-all: mmu pre-reserve n=%d rc_res=%d heap %dK -> %dK\n", n,
           rc_res, heap / 1024, GetFreeMemForAllocateMemory() / 1024);
  ogate_log(b);
  return rc_res;
}

/* 1-click enable: applies the verified Open Gate / Video Aspect groups,
 * then logs full verification to ML/LOGS/OGATE.LOG. */
static void ogate_enable_all(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("enable-all")) {
    og_apply_pending = 0;
    return;
  }
  if (og_defer_revert) {
    og_apply_pending = 0;
    ogate_log("enable-all: refused - a revert is still pending\n");
    NotifyBox(4000, "OG: revert pending, press Canon MENU first");
    return;
  }
  /* Mutual exclusion with xpan_mmu: prevents overflowing the 24-page MMU L2
   * budget. */
  if (*(volatile uint32_t *)(uintptr_t)0xE1F8E11Cu != 316u) {
    og_apply_pending = 0;
    ogate_log("enable-all: refused - xpan_mmu is active\n");
    NotifyBox(4000, "OG: turn Native Aspect (XPan) OFF first");
    return;
  }
  /* Mutual exclusion with MLV RAW video (raw_lv_request holds LiveView RAW
   * DMA
   * + RAM). */
  {
    extern int raw_lv_is_enabled(void);
    if (raw_lv_is_enabled()) {
      og_apply_pending = 0;
      ogate_log("enable-all: refused - RAW video (mlv_lite) is active\n");
      NotifyBox(4000, "OG: turn RAW video OFF first");
      return;
    }
  }
  /* Open Gate 4120-row sensor patch requires full 4K readout, not Standby:
   * Low res. (row=16 slot=9). Best-effort: try turning 0x800000D8 OFF via
   * prop_write_int() when property writes are enabled, wait up to 400 ms
   * for Canon to accept; if it stays ON, refuse safely as before. */
  if (video_mode_standby_low_res) {
    extern int prop_write_available(void);
    extern int prop_write_int(unsigned property, int value);
    if (prop_write_available() && prop_write_int(0x800000D8u, 0)) {
      int w;
      for (w = 0; w < 8 && video_mode_standby_low_res; w++)
        msleep(50);
      ogate_log(video_mode_standby_low_res
                    ? "enable-all: auto-off Standby Low res -> IGNORED\n"
                    : "enable-all: auto-off Standby Low res -> ACCEPTED\n");
    }
  }
  if (video_mode_standby_low_res) {
    og_apply_pending = 0;
    ogate_log("enable-all: refused - Canon Standby: Low res. is ON\n");
    NotifyBox(4500, "OG: set Canon Standby Low res -> OFF");
    return;
  }
  if ((og_encsz_applied || og_orcactrl_applied || og_scaler_applied ||
       og_tbl_applied || og_devpath_applied || og_postdev_applied ||
       og_encpool_applied) &&
      og_applied_th != 0 && og_applied_th != og_th) {
    ogate_revert(0, 0);
    if (og_defer_revert)
      return;
  }
  if (!ogate_safe_point()) {
    og_apply_pending = 1;
    og_auto_return_lv = 1;
    ogate_log("enable-all: auto-cycling Canon MENU to enter safe point\n");
    NotifyBox(2500, "Open Gate: switching sensor...");
    ogate_auto_cycle_lv();
    return;
  }
  og_apply_pending = 0;
  ogate_log("enable-all: start\n");
  if (ogate_pre_reserve_mmu(og_th > 2160, ogate_want_sblob()) != 0) {
    ogate_log("enable-all: refused - MMU pages/heap exhausted\n");
    NotifyBox(5000, "OG: not enough memory, reboot or disable gyroprb");
    return;
  }
  if (!og_pbidx_applied)
    ogate_sizeindex_apply(0, 0);
  if (!og_enccls_applied)
    ogate_encsize_apply(0, 0);
  if (og_th >= 2160 && !og_scaler_applied)
    ogate_scaler_apply(0, 0);
  if (!og_encsz_applied)
    ogate_encsize2_apply(0, 0);
  if (!og_live_applied)
    ogate_live_apply(0, 0);
  if (!og_orcap_applied)
    ogate_orcaparam_apply(0, 0);
  if (!og_devpath_applied)
    ogate_devpath_apply(0, 0);
  if (!og_orcactrl_applied)
    ogate_orcactrl_apply(0, 0);
  if (!og_enclive_applied)
    ogate_encsize_live_apply(0, 0);
  if (og_scaler_applied || og_encsz_applied)
    og_live_armed = 1;
  if (!og_tbl_applied)
    ogate_table_apply(0, 0);
  if (!og_postdev_applied)
    ogate_postdev_apply(0, 0);
  if (og_th > 2160 && !og_encpool_applied)
    ogate_encpool_apply(0, 0);
  if (og_th > 2160 && !og_canvas_applied)
    ogate_canvas_apply(0, 0);
  if (og_lvl >= 51 && !og_lvl_applied && !og_encpool_applied)
    ogate_enclevel_apply(0, 0);
  if (og_th > 2160) {
    /* Everything the 2560-row frame needs must be in before the sensor is
     * switched. Not listed because Open Gate records without them: playback
     * index, AF canvas, and the live RAM copies (not always present). */
    const char *missing = !og_enccls_applied    ? "enccls"
                          : !og_scaler_applied  ? "scaler"
                          : !og_encsz_applied   ? "encsize2"
                          : !og_orcap_applied   ? "orcaparam"
                          : !og_devpath_applied ? "devpath"
                          : !og_orcactrl_applied ? "orcactrl"
                          : !og_tbl_applied     ? "table"
                          : !og_postdev_applied ? "postdev"
                          : !og_encpool_applied ? "encpool"
                                                : NULL;
    if (missing) {
      ogate_enable_abort(missing);
      return;
    }
    if (ogate_want_sblob()) {
      if (!og_sblob_applied)
        ogate_sensor_blob_apply(0, 0);
    } else if (!og_slot_applied) {
      ogate_slot0_apply(0, 0);
    }
    if (!ogate_sensor_check())
      return;
  }
  og_applied_th = og_th;
  og_applied_layout = ogate_layout_id();
  ogate_arm_mode_snapshot();
  ogate_verify(0, 0);
  if (og_th > 2160 && og_dmlog)
    ogate_dm_arm();
  if (og_th > 2160) {
    if ((og_sblob_applied || og_slot_applied) && og_imgh_applied &&
        og_scaler_applied && og_devpath_applied && og_postdev_applied &&
        og_encpool_applied)
      NotifyBox(4000, "Open Gate 3:2 ON: 3840x%d", og_th);
    else if (!og_sblob_pending && !og_slot_pending)
      NotifyBox(3500, "Open Gate partial - check OGATE.LOG");
  } else {
    if (og_pbidx_applied && og_enccls_applied && og_postdev_applied &&
        og_encsz_applied)
      NotifyBox(3500, "Video Aspect ON: 3840x%d", og_th);
    else
      NotifyBox(3500, "Video Aspect partial - check OGATE.LOG");
  }
}

static struct menu_entry ogate_top_menu[] = {
    {
        .name = "Open Gate",
        .select = menu_open_submenu,
        .update = ogate_status_upd,
        .help = "4K 3:2 Open Gate (3840x2560) + Live View 3:2 + Playback.",
        .children =
            (struct menu_entry[]){
                {
                    .name = "Enable Open Gate (24-30p)",
                    .select = ogate_apply_og32_video,
                    .update = ogate_status_upd,
                    .help = "1-click 3840x2560 8-bit H.264 & 10-bit 4:2:2 "
                            "HEVC (C-Log3/PQ).",
                },
                {
                    .name = "Enable Open Gate 50/60p",
                    .select = ogate_apply_og32_hfr,
                    .help = "3840x2560 50/60p (8-bit H.264; Ring 7/CME 10, M2..M4 in "
                            "Heap 11). Turn OFF Canon Lens Corr!",
                },
                {
                    .name = "Enable OG 50/60p 10-bit",
                    .select = ogate_apply_og32_hfr10,
                    .help = "3840x2560 50/60p 10-bit HEVC/C-Log3: M1 106.25 MiB "
                            "(separate from the working 8-bit layout).",
                },
                {
                    .name = "Disable / Revert all",
                    .select = ogate_revert,
                    .help = "Undo all Open Gate patches cleanly without "
                            "rebooting.",
                },
                {
                    .name = "Options",
                    .select = menu_open_submenu,
                    .help = "Look/aspect toggles and the experimental "
                            "variants.",
                    .children =
                        (struct menu_entry[]){
                            {
                                .name = "Live View 3:2 full",
                                .priv = &og_lvfull,
                                .min = 0,
                                .max = 1,
                                .choices = CHOICES("OFF (16:9)", "ON (3:2 full)"),
                                .help = "Expand LCD/EVF window to full 3:2 "
                                        "when Open Gate is ON.",
                            },
                            {
                                .name = "HIVSHD bypass",
                                .priv = &og_hivshd_byp,
                                .min = 0,
                                .max = 1,
                                .choices = CHOICES("OFF (natural color)",
                                                   "ON (bypass shading)"),
                                .help = "OFF keeps Canon shading active "
                                        "(fixes yellow cast). Set before "
                                        "enabling OG.",
                            },
                            {
                                .name = "Orca DISP (Cumulo)",
                                .priv = &og_orca_disp,
                                .min = 0,
                                .max = 1,
                                .choices = CHOICES("OFF (MEMNAVI)",
                                                   "ON (Cumulo DISP)"),
                                .help = "Route >2160p via Cumulo DISP gate "
                                        "instead of MEMNAVI. Set before "
                                        "enabling OG.",
                            },
                            {
                                .name = "Experimental",
                                .select = menu_open_submenu,
                                .help = "Untested variants. Use only to "
                                        "collect logs.",
                                .children =
                                    (struct menu_entry[]){
                                        {
                                            .name = "slot6 sblob (exp)",
                                            .select = ogate_apply_og32_30p,
                                            .help = "Old sblob path; 24-30p "
                                                    "now uses slot0 row11.",
                                        },
                                        {
                                            .name = "4K50 Tall 3840x2384 (exp)",
                                            .select = ogate_apply_og50_tall,
                                            .help = "Tall 50p variant for "
                                                    "row6 T2=1240.",
                                        },
                                        MENU_EOL,
                                    },
                            },
                            {
                                .name = "Widescreen presets",
                                .select = menu_open_submenu,
                                .help = "Other 3840-wide cinema aspect "
                                        "ratios.",
                                .children =
                                    (struct menu_entry[]){
                                        {
                                            .name = "DCI Cinema 1.90:1 (2024)",
                                            .select = ogate_apply_dci_video,
                                            .help = "1-click 3840x2024.",
                                        },
                                        {
                                            .name = "Univisium 2.00:1 (1920)",
                                            .select = ogate_apply_univis_video,
                                            .help = "1-click 3840x1920.",
                                        },
                                        {
                                            .name = "CinemaScope 2.39:1 (1608)",
                                            .select = ogate_apply_scope_video,
                                            .help = "1-click 3840x1608.",
                                        },
                                        {
                                            .name = "XPan Video 2.70:1 (1424)",
                                            .select = ogate_apply_xpan_video,
                                            .help = "1-click 3840x1424.",
                                        },
                                        MENU_EOL,
                                    },
                            },
                            MENU_EOL,
                        },
                },
                {
                    .name = "Debug",
                    .select = menu_open_submenu,
                    .help = "Canon DebugMsg capture and patch verification.",
                    .children =
                        (struct menu_entry[]){
                            {
                                .name = "Verify status (log)",
                                .select = ogate_verify,
                                .help = "Write current Open Gate patch status "
                                        "to ML/LOGS/OGATE.LOG.",
                            },
                            {
                                .name = "Arm LCD REC HUD (0-SD)",
                                .select = ogate_hud_arm,
                                .update = ogate_hud_upd,
                                .help = "Live Canon DM milestones on LCD (zero "
                                        "SD writes). Exit menu & press REC; "
                                        "photograph frozen LCD.",
                            },
                            {
                                .name = "Exp: HFR encode flag 0x67 -> 0",
                                .select = ogate_hfrflag_apply,
                                .help = "4K50/60p only ROM difference: force the "
                                        "VCE encode flag to 0 so 50p takes the "
                                        "same path as the working 25p. Reboot to "
                                        "undo.",
                            },
                            {
                                .name = "Canon DM log (dumpf)",
                                .priv = &og_dmlog,
                                .min = 0,
                                .max = 1,
                                .choices = CHOICES("OFF", "ON (auto dumpf)"),
                                .help = "Capture Canon DebugMsg in RAM and "
                                        "dump after REC stops.",
                            },
                            {
                                .name = "Live SD log (risky)",
                                .priv = &og_livelog,
                                .min = 0,
                                .max = 1,
                                .choices = CHOICES("OFF (RAM+crash safe)",
                                                   "ON (1Hz SD flush)"),
                                .help = "OFF avoids SD stalls during REC.",
                            },
                            {
                                .name = "Arm dump for next REC",
                                .select = ogate_dm_arm_next_rec,
                                .help = "Arm the capture, then press REC: a "
                                        "failed REC is written to "
                                        "ML/LOGS/DMFAIL_n.LOG.",
                            },
                            {
                                .name = "Heap snap now",
                                .select = ogate_heap_snap_menu,
                                .help = "Log HEAP/BLK/BLKB (tag IDLE) of the "
                                        "MovRecResource heaps to OGATE.LOG.",
                            },
                            {
                                .name = "Dump Canon DM log now",
                                .select = ogate_dm_dump_now,
                                .help = "Call Canon dumpf now to save the RAM "
                                        "DebugMsg ring to SD root.",
                            },
                            MENU_EOL,
                        },
                },
                MENU_EOL,
            },
    },
};

#ifdef OGATE_DIAG
static void ogate_run_boot_hooks(void) {
  uint32_t sz = 0;
  if (FIO_GetFileSize("ML/SETTINGS/OGATE.RUN", &sz) == 0) {
    ogate_apply(0, 0);
    ogate_report(0, 0);
    ogate_table_apply(0, 0);
    ogate_table_report(0, 0);
    ogate_revert(0, 0);
    ogate_table_report(0, 0);
  }
  /* Separate hook: exercises the Canon aspect API. Kept apart from
   * OGATE.RUN so a regression in it cannot mask the patch tests. */
  /* CI: exercise the single-record path (the array-compaction bug lived
   * here)
   */
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_PBIDX.RUN", &sz) == 0) {
    ogate_sizeindex_apply(0, 0);
    ogate_revert(0, 0);
  }
  /* Integration: apply every verified Open Gate group together (M0 + M5 +
   * size table + vsize), then revert. Proves the patches coexist on
   * different pages before any hardware attempt. */
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ALL.RUN", &sz) == 0) {
    ogate_log("all: begin\n");
    ogate_sizeindex_apply(0, 0); /* M0: MVP_GetMovieSize 3840 x any */
    ogate_encsize_apply(0, 0);   /* M5: encoder size class */
    ogate_imgsize_apply(0, 0);   /* R1: OutImageSize 3496 -> 4120 */
    ogate_senwin_apply(0, 0);    /* R149: sensor window 3368 -> 4000 rows */
    ogate_table_apply(0, 0);     /* size table heights -> ogate.th */
    ogate_apply(0, 0);           /* vsize experiment */
    ogate_report(0, 0);
    ogate_table_report(0, 0);
    ogate_revert(0, 0);
    ogate_log("all: end\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_SBLOB.RUN", &sz) == 0) {
    ogate_sensor_blob_apply(0, 0);
    ogate_verify(0, 0);
    ogate_revert(0, 0);
    ogate_verify(0, 0);
    ogate_log("sblob-run: done\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ORCAP.RUN", &sz) == 0) {
    ogate_orcaparam_apply(0, 0);
    ogate_log("orcap-run: applied\n");
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCLIVE.RUN", &sz) == 0) {
    ogate_encsize_live_apply(0, 0);
    ogate_revert(0, 0);
    ogate_log("enclive-run: done\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCSZ.RUN", &sz) == 0) {
    ogate_encsize2_apply(0, 0);
    ogate_log("encsz-run: applied\n");
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_LEVEL.RUN", &sz) == 0) {
    ogate_enclevel_apply(0, 0);
    ogate_log("level-run: applied, now reverting for CI\n");
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_APPLY.RUN", &sz) == 0) {
    ogate_log("apply-run: begin (atomic R6-style apply)\n");
    ogate_enable_all(0, 0);
    ogate_log("apply-run: end - switch to Movie 4K and press REC\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_SLOT0.RUN", &sz) == 0) {
    ogate_log("slot0-run: start\n");
    og_th = 2560;
    ogate_slot0_apply(0, 0);
    ogate_verify(0, 0);
    ogate_revert(0, 0);
    ogate_verify(0, 0);
    ogate_log("slot0-run: done\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_DOT2.RUN", &sz) == 0) {
    ogate_log("dot2-run: start\n");
    og_th = 2560;
    og_inh = 0;
    ogate_enable_all(0, 0);
    ogate_revert(0, 0);
    ogate_verify(0, 0);
    ogate_log("dot2-run: done\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_VERIFY.RUN", &sz) == 0) {
    /* Self-check: apply all five groups, verify they read back as
     * PATCHED, revert, verify they read back as stock again. */
    ogate_log("verify-run: apply all\n");
    ogate_sizeindex_apply(0, 0);
    ogate_encsize_apply(0, 0);
    ogate_imgsize_apply(0, 0);
    ogate_senwin_apply(0, 0);
    ogate_table_apply(0, 0);
    ogate_verify(0, 0);
    ogate_log("verify-run: revert all\n");
    ogate_revert(0, 0);
    ogate_verify(0, 0);
    ogate_log("verify-run: done\n");
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_SENWIN.RUN", &sz) == 0) {
    ogate_senwin_apply(0, 0);
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_IMGSZ.RUN", &sz) == 0) {
    ogate_imgsize_apply(0, 0);
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCCLS.RUN", &sz) == 0) {
    ogate_encsize_apply(0, 0);
    ogate_revert(0, 0);
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ONEREC.RUN", &sz) == 0) {
    og_rec = 8;
    ogate_table_apply(0, 0);
    ogate_table_report(0, 0);
    ogate_revert(0, 0);
    og_rec = -1;
  }
  if (FIO_GetFileSize("ML/SETTINGS/OGATE_ASPECT.RUN", &sz) == 0) {
    ogate_log("aspect-test: start\n");
    ogate_aspect_test(0, 0);
    ogate_log("aspect-test: done\n");
  }
}
#endif

static unsigned int ogate_init(void) {
  menu_add("Movie", ogate_top_menu, COUNT(ogate_top_menu));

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
  if (og_applied || og_tbl_applied || og_pbidx_applied || og_enccls_applied ||
      og_imgh_applied || og_senwin_applied || og_lvl_applied ||
      og_scaler_applied || og_encsz_applied || og_live_applied ||
      og_enclive_applied || og_orcap_applied || og_devpath_applied ||
      og_orcactrl_applied || og_sblob_applied || og_ae_applied ||
      og_postdev_applied || og_encpool_applied || og_canvas_applied ||
      og_timing_applied || og_sapall_applied || og_hivtbl_applied ||
      og_mvraw_applied || og_sapio_applied || og_obi_applied ||
      og_shditg_applied || og_cshd_applied || og_mnav_applied ||
      og_live_armed || og_sblob_pending || og_slot_pending || og_slot_applied ||
      og_apply_pending || og_defer_revert || og_orcadisp_applied) {
    ogate_revert_impl(1);
  }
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
