/* Open Gate diagnostics: aspect test, heap/DM-ring, HUD, CVFULL, watchdog, OGATE_DIAG boot hooks. */
#include "ogate_internal.h"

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

/* Live View 3:2 full-screen display window (.data RAM, 0 ROM slots).
 * Expands the 16:9 letterbox display rows (0x00022B84 LCD, 0x00022D64 EVF1,
 * 0x00022F44 EVF2) to full 3:2 (900x600 / 1024x682) when Open Gate is ON. */
/* Default 0 = keep Canon hardware HIVSHD shading active (prevents yellow cast
 * in LV + MP4). Set 1 only if vertical shading knots ever misbehave. */
/* Yellow-cast diagnostics for Open Gate 3:2. The 3:2 shading integration and
 * ColorCshd records are patched to a hard-coded 4020-row window while the rest
 * of the pipeline uses 4120 (see OGATE.LOG). A vertical shading mismatch shows
 * up as a colour cast (yellow/green) over the frame.
 *   ogate.shd_off = 1  -> skip the ShadingItg + ColorCshd patches entirely
 *   ogate.shd_h        -> height written into those records (default 4020)
 * Both are plain cfg values so one card cycle can tell which one is wrong. */
/* 4K60 "taller than 16:9" experiment (row6/HFR readout).
 * The 60p half-word of T2 (rows) and T6 (readout us) can be overridden so one
 * card cycle can try how many rows still fit in a 16.667 ms frame:
 *   T2=1400, T6=14320  -> 10.2 us/row, i.e. the native row6 line rate, +25 %
 * rows T2=1600, T6=16370  -> same rate, +43 % rows (about the 60p ceiling) 0 =
 * keep the stock ogate values (T2 1120 / T6 13000). */
/* Optional H.264 level bump (patch #6, experimental, default OFF).
 * 3840x2560 is 38400 macroblocks/frame, above MaxFS 36864 of level 5.1/5.2, so
 * the standard requires level >= 6.0 (MaxFS 139264). Set ogate.lvl to the
 * target level idc (e.g. 61) to raise every level-51/52 encoder record to it.
 */
/* Direction A (R6 OG_LVCAP style): how 4K 24/25/30p (row 13) gets its 3:2
 * readout. 0 = remap 0xE1393CD0 row13 slot 6->0 + daf_mode 4->2 without timing
 * bump 1 = same + timing T0/T4 bump (required default: slot 0 + daf_mode=2 sets
 *       D2413064 = 1235 > stock T_2 = 1174, so T_2/T_5 = 1330/12840 is
 * mandatory) 2 = legacy: edit Slot #6 CMOS/DIGIC RAM blobs (sblob) */
/* Optional ORCA Cumulo DISP height gate (analysis/ORCA_HEIGHT_R8.md).
 * Default 0 (OFF) so proven 4K25p behavior stays untouched unless enabled in
 * ogate.cfg. */
/* Capture Canon DryosDebugMsg in RAM (default OFF for production). */
/* Optional continuous 1 Hz SD flush while RECORDING (default OFF because
 * FAT32 writes during REC can trigger tearing/INT-10h misses; turn ON only
 * to diagnose a hard freeze that produces no CRASHxx.LOG). */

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

#ifdef OGATE_DIAG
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
#endif

static char og_cv_sum[112];       /* "CvFull r=.. img=x/ring prm=y/cme" (CVFULL detector)       */

/* Count a new REC exactly once, whichever of the 1 Hz CBR and the 40 ms watchdog sees the
 * RECORDING edge first. */
void ogate_rec_track(void) {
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

void ogate_heap_snap(const char *tag)
{
  char b[300];
  /* the partition tables only on the snapshots the plan reads them from, so the rolling
   * 16 KB ogate_buf does not lose the HEAP lines of earlier clips as fast */
  int blk = !strcmp(tag, "RS1") || !strcmp(tag, "ST1") || !strcmp(tag, "IDLE") ||
            !strcmp(tag, "CVF");
  ogate_heap_snap_ex(tag, blk, b, (int)sizeof(b), NULL, 0);
}

void ogate_heap_snap_menu(void *priv, int delta) {
  char b[300], h[112];
  (void)priv;
  (void)delta;
  ogate_heap_snap_ex("IDLE", 1, b, (int)sizeof(b), h, (int)sizeof(h));
  if (!RECORDING)
    ogate_log_flush(0);
  NotifyBox(5000, "%s", h);
}

void ogate_dm_rec_mark(const char *tag, int sec);
void ogate_dm_auto_dump(void);
void ogate_dm_config_classes(int diag);
void ogate_heap_snap(const char *tag);
/* Canon's REC path logs from MovieRecorder ("mvr..."/[MR]) and CameraController. The
 * keypress CBR is proven not to see the REC event in movie LiveView, and a REC that fails
 * before RECORDING rises leaves no other signal, so scan the newest ring slots for those
 * message bodies instead. Called from the 200 ms watchdog while armed. */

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

#ifdef OGATE_DIAG
static uint32_t ogate_dm_newest_seq(void)
{
    uint32_t dm_obj = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;

    if (!ogate_ram_ptr_ok(dm_obj))
        return 0u;
    return ogate_ring_newest_seq(*(volatile uint32_t *)(uintptr_t)(dm_obj + 16u));
}
#endif

static void ogate_livedm_flush(const char *reason, int max_task, int max_isr);
/* One-shot window for a REC press that never reaches RECORDING ("record failed"):
 * the normal auto-dump only fires on a RECORDING -> idle transition, so a failed
 * attempt left no dump at all. The menu arms this, the CBR counts it down, and if the
 * body is still not recording when it expires the ring is flushed on purpose. */
int og_dm_arm_window;
static int og_dm_diag;          /* thresholds currently all-level-1 */
int og_dm_dump_pending;  /* ring frozen, waiting for a safe point to dump */
/* REC-failure capture: the freeze must be anchored to the REC KEYPRESS, not to when
 * the menu item was pressed, otherwise the ring is frozen before REC is even pressed.
 * The keypress CBR sees the Canon REC/BGMT event (0x2D), the watchdog (200 ms) does the
 * freeze itself and writes a dedicated DMFAIL_<n>.LOG, because ogate_safe_point() is
 * false for the whole movie LiveView and a pending dump would never run. */
int og_dm_recwatch;         /* armed, waiting for the REC key            */
/* 4K50/60p only ROM-proven difference on the record path: encdrwrapSetH26XEncodeParam
 * (0xE05ACEE4) writes [CVramParam+0x78] = 0x67 when the width is 3840/4096 AND fps is
 * 50000/60000 (0xE05ACFE8..E05AD032); at 24/25/30p the same field is 0. Stock only ever
 * pairs that flag with 2160 lines. Forcing it to 0 makes 50p take the same encode-param
 * path as the working 25p, which is the decisive experiment from
 * analysis/CLAUDE_4K50_REC_ROUND3.md section 5.2. */
int og_hfr_flag_applied;
uint32_t og_dm_press_ms;    /* get_ms_clock() at arm time                */
#ifdef OGATE_DIAG
static uint32_t og_dm_arm_seq;     /* newest TASK seq at arm time               */
static uint32_t og_dm_attempt_ms;  /* get_ms_clock() when REC attempt seen      */
static int og_dm_rec_seen;         /* RECORDING became 1 after the key          */
#endif
static const char *og_dm_out_path; /* NULL = LIVE_DM.LOG                        */
uint32_t og_dm_key_log_until;   /* key-event probe deadline (ms)         */
volatile int og_wd_running;
volatile int og_wd_stop;
#ifdef OGATE_DIAG
static volatile int og_hud_active;
static uint32_t og_hud_arm_seq;
static uint32_t og_hud_start_ms;
static void ogate_wd_task(void *unused);
#endif
void ogate_wd_ensure(void);

void ogate_dm_arm(void);

static int ogate_dm_ready(void) {
  uint32_t p = *(volatile uint32_t *)(uintptr_t)OG_DM_OBJ_PTR;
  return ogate_ram_ptr_ok(p);
}

void ogate_dm_config_classes(int diag) {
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

void ogate_dm_arm(void) {
  if (!og_dmlog || !ogate_dm_ready())
    return;
  if (!og_dm_armed) {
    ogate_dm_config_classes(0);
    call("dmstart");
    og_dm_armed = 1;
    ogate_log("dmlog: armed (all=3 WARN/ERR + PM=16 muted + 16 movie/ISP "
              "classes=1 + dmstart)\n");
  }
  ogate_wd_ensure();
  ogate_log("dmlog: live watchdog requested\n");
  DryosDebugMsg(0, 15, "[OGATE] armed th=%d slot0=%d sblob=%d orcadisp=%d fps=%d",
                (int)og_applied_th, og_slot_applied, og_sblob_applied,
                og_orcadisp_applied, (int)video_mode_fps);
}

void ogate_dm_rec_mark(const char *tag, int sec) {
  if (!og_dmlog || !ogate_dm_ready())
    return;
  DryosDebugMsg(0, 15, "[OGATE] REC %s t=%ds fps=%d slot0=%d sblob=%d disp=%d",
                tag, sec, (int)video_mode_fps, og_slot_applied,
                og_sblob_applied, og_orcadisp_applied);
}

void ogate_dm_auto_dump(void) {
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
#ifdef OGATE_DIAG
void ogate_dm_arm_next_rec(void *priv, int delta) {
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
  ogate_wd_ensure();
  ogate_log_ram("dmlog: REC capture armed (quiet MR/MP4W/LVENCO@0, IMGSCHE@3, all@6, 50ms poll)\n");
  ogate_log_flush(0);
  NotifyBox(4000, "OG: quiet REC trap armed (25s)\nexit menu & press REC -> LIVE_REC_*.LOG");
}
#endif

void ogate_dm_dump_now(void *priv, int delta) {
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

void ogate_log_rec_tick(int sec) {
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

#ifdef OGATE_DIAG
/* Zero-FIO LCD Debug HUD buffers (kept static off ogate_wd_task's 4 KB stack). */
/* 14, not 16: the RS0 + CvFull rows added at the bottom must end where the old 23-row
 * HUD ended (y ~366), clear of Canon's bottom-row icons. */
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

void ogate_hud_arm(void *priv, int delta) {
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
  ogate_wd_ensure();
  NotifyBox(3000, "OG: LCD REC HUD ON (0-SD)\nExit menu & press REC");
}

MENU_UPDATE_FUNC(ogate_hud_upd) {
  MENU_SET_VALUE(og_hud_active ? "ON" : "OFF");
}
#endif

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

void ogate_wd_ensure(void) {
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

#ifdef OGATE_DIAG
void ogate_run_boot_hooks(void) {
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

