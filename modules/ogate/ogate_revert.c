/* Open Gate lifecycle: verify, revert_impl, pre_reserve_mmu, enable_all. */
#include "ogate_internal.h"

void ogate_verify(void *priv, int delta) {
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
                 : (reg01 == 4u && sz01 == OG_MNAV_E01_SZ_OLD && cnt01 == 2u &&
                    sz12 == OG_MNAV_E12_SZ_NEW)
                     ? "PATCHED(raw-only: 12.75Mx2+23.6Mx2)"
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

/* Each entry is {region, offset, size, count}. Only while Canon still uses the
 * map we changed, see ogate_restore_ram_u32(). */
static void ogate_restore_mnav_ram(void) {
  int s;
  if (og_mnav_obj &&
      og_mnav_obj == *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR) {
    for (s = 0; s < 10; s++) {
      uint32_t e00 = og_mnav_obj + og_mnav_subs[s].ofs + 0x00u * 16u;
      uint32_t e01 = og_mnav_obj + og_mnav_subs[s].ofs + 0x01u * 16u;
      uint32_t e12 = og_mnav_obj + og_mnav_subs[s].ofs + 0x12u * 16u;
      if (og_mnav_kind[s] == 4u) {
        ogate_restore_ram_u32(e00 + 8u, OG_MNAV_E00_SZ_NEW, OG_MNAV_E00_SZ_OLD);
        ogate_restore_ram_u32(e00 + 12u, OG_MNAV_E00_CNT_NEW,
                              OG_MNAV_E00_CNT_OLD);
        ogate_restore_ram_u32(e01 + 0u, 3u, 4u);
        ogate_restore_ram_u32(e01 + 4u, OG_MNAV_E01_R3_OFS, 0u);
        ogate_restore_ram_u32(e01 + 8u, OG_MNAV_E01_SZ_NEW, OG_MNAV_E01_SZ_OLD);
        ogate_restore_ram_u32(e01 + 12u, 3u, OG_MNAV_E01_CNT_OLD);
        ogate_restore_ram_u32(e12 + 4u, OG_MNAV_E12_R4_OFS,
                              OG_MNAV_E12_OFS_OLD);
        ogate_restore_ram_u32(e12 + 8u, OG_MNAV_E12_SZ_NEW, OG_MNAV_E12_SZ_OLD);
        ogate_restore_ram_u32(e12 + 12u, OG_MNAV_E12_R4_CNT, 2u);
      } else if (og_mnav_kind[s] == 5u) {
        ogate_restore_ram_u32(e01 + 12u, 2u, OG_MNAV_E01_CNT_OLD);
        ogate_restore_ram_u32(e12 + 4u, 0x01980000u, OG_MNAV_E12_OFS_OLD);
        ogate_restore_ram_u32(e12 + 8u, OG_MNAV_E12_SZ_NEW, OG_MNAV_E12_SZ_OLD);
      } else if (og_mnav_kind[s] == 1u) {
        ogate_restore_ram_u32(e01 + 8u, OG_MNAV_E01_SZ_NEW, OG_MNAV_E01_SZ_OLD);
        ogate_restore_ram_u32(e01 + 12u, OG_MNAV_E01_CNT_NEW,
                              OG_MNAV_E01_CNT_OLD);
        ogate_restore_ram_u32(e12 + 4u, OG_MNAV_E12_OFS_NEW,
                              OG_MNAV_E12_OFS_OLD);
        ogate_restore_ram_u32(e12 + 8u, OG_MNAV_E12_SZ_NEW, OG_MNAV_E12_SZ_OLD);
      } else if (og_mnav_kind[s] == 2u) {
        ogate_restore_ram_u32(e12 + 8u, OG_MNAV_E12_SZ_NEW, OG_MNAV_E12_SZ_OLD);
        ogate_restore_ram_u32(e12 + 12u, 2u, 3u);
      }
    }
  } else {
    ogate_log("revert mnav: Canon rebuilt the map, nothing to undo\n");
  }
  memset(og_mnav_kind, 0, sizeof(og_mnav_kind));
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

int ogate_anything_applied(void) {
  return og_applied || og_tbl_applied || og_pbidx_applied ||
         og_enccls_applied || og_imgh_applied || og_senwin_applied ||
         og_lvl_applied || og_scaler_applied || og_encsz_applied ||
         og_live_applied || og_enclive_applied || og_orcap_applied ||
         og_devpath_applied || og_orcactrl_applied || og_sblob_applied ||
         og_ae_applied || og_postdev_applied || og_encpool_applied ||
         og_canvas_applied || og_timing_applied || og_sapall_applied ||
         og_hivtbl_applied || og_mvraw_applied || og_sapio_applied ||
         og_obi_applied || og_shditg_applied || og_cshd_applied ||
         og_mnav_applied || og_slot_applied || og_orcadisp_applied ||
         og_hfr_flag_applied;
}

/* For mlv_lite: the 3:2 readout (6192x4120) is set up and stays, so
 * RAW video may start. Returns 1 for 24-30p Open Gate, 2 for 50/60p. */
int ogate_raw_ready(void) {
  if (!((og_applied_th > 2160 || og_raw_only) && og_imgh_applied &&
        (og_slot_applied || og_sblob_applied) &&
        !og_apply_pending && !og_slot_pending &&
        !og_sblob_pending && !og_defer_revert && !og_mode_changed))
    return 0;
  return og_allow_hfr ? 2 : 1;
}

/* For mlv_lite: RAW video and Open Gate use the same sensor path. */
int ogate_is_active(void) {
  return ogate_anything_applied() || og_apply_pending || og_slot_pending ||
         og_sblob_pending;
}

/* Revert everything this module applied, without a reboot.
 * unpatch_memory() is the patch API's counterpart to apply_patches(). */
void ogate_revert_impl(int force_ram) {
  char b[256];
  int i, ok = 0, applied = ogate_anything_applied();

  if (!applied && !og_slot_pending && !og_live_armed && !og_sblob_pending &&
      !og_apply_pending && !og_defer_revert) {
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
  og_raw_only = 0;
  og_force_sblob = 0;

  og_next_th = 0;

  /* Not while LiveView streams: up to 60 patches go, and CPU1 stops for some
   * of them (see ogate_safe_point). */
  if (applied && !force_ram && !ogate_safe_point()) {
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
    ogate_afblack_sync();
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
      /* {width, height}: still a 3840 pair, and still our height */
      if (*(volatile uint32_t *)(uintptr_t)(og_enclive_addr[j] - 4u) ==
          OG_ENC_LIVE_W)
        ogate_restore_ram_u32(og_enclive_addr[j], og_enclive_new[j],
                              og_enclive_old[j]);
    }
    og_enclive_n = 0;
    og_enclive_applied = 0;
    ogate_log("revert live enc done\n");
    ok++;
  }

  if (og_live_applied) {
    int j;
    for (j = 0; j < og_live_n; j++) {
      ogate_restore_ram_u32(og_live_addr[j], og_live_new[j], og_live_old[j]);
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

/* What to switch on when the deferred revert is done; 0 = nothing. */
int og_next_th;
static int og_next_hfr, og_next_hfr10, og_next_sblob, og_next_raw_only;

void ogate_apply_after_revert(int th, int hfr, int hfr10, int sblob, int raw_only) {
  og_next_hfr = hfr;
  og_next_hfr10 = hfr10;
  og_next_sblob = sblob;
  og_next_raw_only = raw_only;
  og_next_th = th;
  ogate_log("revert: the new preset follows after it\n");
}

/* At a safe point: the revert that was put off, then the preset the user chose. */
void ogate_run_deferred_revert(void) {
  int th = og_next_th;

  og_defer_revert = 0;
  ogate_revert_impl(1);
  if (!th || og_unpatch_failed)
    return;
  og_th = th;
  og_allow_hfr = og_next_hfr;
  og_hfr_10bit = og_next_hfr10;
  og_force_sblob = og_next_sblob;
  og_raw_only = og_next_raw_only;
  ogate_enable_all(0, 0);
}

void ogate_revert(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("revert"))
    return;
  ogate_revert_impl(0);
}

/* Asks for the RAM of the ROM pages ogate_enable_all() will patch before it
 * patches the first one, so that a full heap refuses Open Gate as a whole. One
 * address for each group: the few pages more that a group needs, it reserves
 * itself. */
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
  static const uint32_t slot0_pages[4] = {
      0xE0731A14u, /* dafcap literals */
      0xE0C2277Cu, /* dafmode */
      0xE1393CB4u, /* slot row6/13 -> 0 */
      0xE1F9DAF4u, /* AF black level */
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
      for (i = 0; i < 4; i++)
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
void ogate_enable_all(void *priv, int delta) {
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
  /* RAW video was refused above; its stream may still be stopping, or belong
   * to another feature. RAW video can be turned on after Open Gate. */
  {
    extern int raw_lv_is_enabled(void);
    if (raw_lv_is_enabled()) {
      og_apply_pending = 0;
      ogate_log("enable-all: refused - RAW stream is active\n");
      NotifyBox(4000, "OG: turn RAW video OFF first");
      return;
    }
  }
  /* Open Gate 3:2 (4120 rows) stalls Canon's ISP/RawPro (miss=0x52 ->
   * LiveViewCore::LvJob.c:387) in Movie Av (mode=2) / Auto modes.
   * Require Movie M (3) or Tv (1) when enabling in Movie mode. */
  if ((og_th > 2160 || og_raw_only) && is_movie_mode() &&
      shooting_mode != SHOOTMODE_M && shooting_mode != SHOOTMODE_TV) {
    char b[112];
    og_apply_pending = 0;
    snprintf(b, sizeof(b),
             "enable-all: refused - shooting_mode=%d (Open Gate needs Movie M or Tv)\n",
             shooting_mode);
    ogate_log(b);
    NotifyBox(5000, "OG: switch Movie mode to M or Tv\n(Av/Auto is not supported)");
    return;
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
      ((og_applied_th != 0 && og_applied_th != og_th) ||
       (og_applied_layout != 0 && og_applied_layout != ogate_layout_id()))) {
    int hfr = og_allow_hfr, hfr10 = og_hfr_10bit, sblob = og_force_sblob;
    int raw_only = og_raw_only;
    ogate_revert(0, 0);
    if (og_defer_revert) {
      ogate_apply_after_revert(og_th, hfr, hfr10, sblob, raw_only);
      return;
    }
    og_allow_hfr = hfr;
    og_hfr_10bit = hfr10;
    og_force_sblob = sblob;
    og_raw_only = raw_only;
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
  raw_f4k_unpatch();
  if (og_raw_only) {
    if (ogate_pre_reserve_mmu(1, 0) != 0) {
      ogate_log("enable-all: refused - MMU pages/heap exhausted\n");
      NotifyBox(8000, "Open Gate: not enough memory\nFree %d KB, needs about 900 KB\n"
                "Switch gyroprb or others off, restart",
                GetFreeMemForAllocateMemory() / 1024);
      return;
    }
    if (!og_scaler_applied)
      ogate_scaler_apply(0, 0);
    if (!og_scaler_applied) {
      ogate_enable_abort("scaler");
      return;
    }
    if (!og_postdev_applied)
      ogate_postdev_apply(0, 0);
    if (!og_canvas_applied)
      ogate_canvas_apply(0, 0);
    if (!og_slot_applied)
      ogate_slot0_apply(0, 0);
    if (!ogate_sensor_check())
      return;
    og_applied_th = og_th;
    og_applied_layout = ogate_layout_id();
    ogate_arm_mode_snapshot();
    ogate_verify(0, 0);
    if (og_slot_applied && og_imgh_applied && og_scaler_applied && og_postdev_applied)
      NotifyBox(4000, "OG 50p RAW-only ON: 6192x4120");
    else if (!og_slot_pending)
      NotifyBox(3500, "OG RAW-only partial - check OGATE.LOG");
    return;
  }
  if (ogate_pre_reserve_mmu(og_th > 2160, ogate_want_sblob()) != 0) {
    ogate_log("enable-all: refused - MMU pages/heap exhausted\n");
    NotifyBox(8000, "Open Gate: not enough memory\nFree %d KB, needs about 900 KB\n"
              "Switch gyroprb or others off, restart",
              GetFreeMemForAllocateMemory() / 1024);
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

