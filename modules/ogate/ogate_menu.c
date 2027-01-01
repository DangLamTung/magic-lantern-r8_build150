/* Open Gate menu callbacks, aspect/HFR presets & top-level menu table. */
#include "ogate_internal.h"

static MENU_UPDATE_FUNC(ogate_status_upd) {
  int n = (og_enccls_applied ? 1 : 0) +
          (og_imgh_applied ? 1 : 0) + (og_tbl_applied ? 1 : 0) +
          (og_scaler_applied ? 1 : 0) + (og_encsz_applied ? 1 : 0);
  if (og_apply_pending)
    MENU_SET_VALUE("PENDING -> press MENU");
  else if (og_defer_revert)
    MENU_SET_VALUE("REVERT -> press MENU");
  else if (og_raw_only && og_slot_applied)
    MENU_SET_VALUE("ON (RAW 6192x4120)");
  else if (og_encsz_applied && (og_scaler_applied || og_postdev_applied))
    MENU_SET_VALUE("ON (%dx%d%s)", 3840, og_th, og_lvl_applied ? " L6.1" : "");
  else if (n > 0)
    MENU_SET_VALUE("PARTIAL (%d/5)", n);
  else
    MENU_SET_VALUE("OFF");
}

static const int og_video_ar_heights[5] = {2560, 2024, 1920, 1608, 1424};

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
  int keep_raw_only = og_raw_only;

  og_th = th;
  if (og_encsz_applied || og_orcactrl_applied || og_scaler_applied ||
      og_tbl_applied || og_orcap_applied || og_devpath_applied ||
      og_postdev_applied || og_encpool_applied) {
    if (og_applied_th != (int)th ||
        og_applied_layout != ogate_layout_id()) {
      ogate_revert(0, 0);
      if (og_defer_revert) {
        ogate_apply_after_revert((int)th, keep_hfr, keep_hfr10, keep_sblob,
                                 keep_raw_only);
        return;
      }
    }
  }
  og_allow_hfr = keep_hfr;
  og_hfr_10bit = keep_hfr10;
  og_force_sblob = keep_sblob;
  og_raw_only = keep_raw_only;
  /* sets og_applied_th itself, once something is really applied */
  ogate_enable_all(0, 0);
}

static void ogate_apply_preset(int idx) {
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", og_allow_hfr))
    return;
  if (idx < 0 || idx > 4)
    idx = 0;
  og_video_ar = idx;
  ogate_apply_height(og_video_ar_heights[idx]);
}

static void ogate_apply_xpan_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  og_raw_only = 0;
  ogate_apply_preset(4);
}

static void ogate_apply_scope_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  og_raw_only = 0;
  ogate_apply_preset(3);
}

static void ogate_apply_univis_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  og_raw_only = 0;
  ogate_apply_preset(2);
}

static void ogate_apply_dci_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  og_raw_only = 0;
  ogate_apply_preset(1);
}

static void ogate_apply_og32_video(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", 0))
    return;
  if (og_sblob_applied) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_allow_hfr = 0;
  og_hfr_10bit = 0;
  og_raw_only = 0;
  og_force_sblob = 0;
  ogate_log("preset: Open Gate 8/10-bit (24/25/30p)\n");
  ogate_apply_preset(0);
}

static void ogate_apply_og32_30p(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", 0))
    return;
  if (og_slot_applied) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_allow_hfr = 0;
  og_hfr_10bit = 0;
  og_raw_only = 0;
  og_force_sblob = 1;
  ogate_log("preset: Open Gate slot6 sblob exp (T2=1330/T6=13400us)\n");
  ogate_apply_preset(0);
}

static void ogate_apply_og32_hfr(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", 1))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 0;
  og_raw_only = 0;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: Open Gate 50/60p (slot0 row6->0, fps guard <= 60)\n");
  ogate_apply_preset(0);
}

/* Separate 10-bit 4K50 preset: same geometry as the 50/60p preset but M1 106.25 MiB, so the
 * proven 8-bit layout (M1 105.50) is never changed by 10-bit experiments. */
static void ogate_apply_hfr10(int layout) {
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", 1))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = layout;
  og_raw_only = 0;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: Open Gate 50/60p 10-bit (ring7/cme10, SuiteA 0x80 heap5=166M, M2..M4 heap5)\n");
  if (layout == OG_HFR10_3BUF)
    ogate_log("preset: 3-buffer test, m7[0x00] ring stays x3\n");
  ogate_apply_preset(0);
}

static void ogate_apply_og32_hfr10(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_hfr10(1);
}

static void ogate_apply_og32_hfr10_3buf(void *priv, int delta) {
  (void)priv;
  (void)delta;
  ogate_apply_hfr10(OG_HFR10_3BUF);
}

/* Lightweight 50/60p preset for RAW video only: widens sensor to 6192x4120 while
 * keeping Canon's stock 2160p LiveView/ORCA/PostDev/YUV pipeline. */
static void ogate_apply_og50_rawonly(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_anything_applied() && !og_raw_only) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 0;
  og_raw_only = 1;
  og_th = 2160;
  og_inh = 0;
  ogate_log("preset: Open Gate 50/60p RAW-only (slot0 6192x4120, stock 2160p LV/YUV)\n");
  ogate_enable_all(0, 0);
}

/* 4K50 "Tall" preset (experiment): see CLAUDE_REVIEW_4K50_PLAN.md */
static void ogate_apply_og50_tall(void *priv, int delta) {
  (void)priv;
  (void)delta;
  if (ogate_refuse_recording("preset"))
    return;
  if (ogate_refuse_video_mode("preset", 1))
    return;
  if (og_sblob_applied || (og_slot_applied && !og_allow_hfr)) {
    NotifyBox(3000, "OG: Disable / Revert first");
    return;
  }
  og_force_sblob = 0;
  og_allow_hfr = 1;
  og_hfr_10bit = 0;
  og_raw_only = 0;
  if (og_lvl < 61)
    og_lvl = 61;
  ogate_log("preset: 4K50 Tall 3840x2384 (slot0 row6->0)\n");
  ogate_apply_height(2384u);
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
                    .name = "OG 50p 10-bit 3-buf TEST",
                    .select = ogate_apply_og32_hfr10_3buf,
                    .help = "Test: 10-bit 50/60p with 3 frame buffers against torn "
                            "right half. Cold boot first.",
                },
                {
                    .name = "OG 50p RAW-only TEST",
                    .select = ogate_apply_og50_rawonly,
                    .help = "6192x4120 50/60p sensor for RAW only (stock 2160p LV, lighter bus load).",
                },
                {
                    .name = "Disable / Revert all",
                    .select = ogate_revert,
                    .help = "Undo all Open Gate patches cleanly without "
                            "rebooting.",
                },
                {
                    .name = "Play Open Gate clips",
                    .priv = &og_playback,
                    .min = 0,
                    .max = 1,
                    .choices = CHOICES("Only with a preset", "Always"),
                    .help = "Canon's player shows 3840x2560 clips, also after "
                            "a restart.",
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
#ifdef OGATE_DIAG
                            {
                                .name = "Arm LCD REC HUD (0-SD)",
                                .select = ogate_hud_arm,
                                .update = ogate_hud_upd,
                                .help = "Live Canon DM milestones on LCD (zero "
                                        "SD writes). Exit menu & press REC; "
                                        "photograph frozen LCD.",
                            },
#endif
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
#ifdef OGATE_DIAG
                            {
                                .name = "Arm dump for next REC",
                                .select = ogate_dm_arm_next_rec,
                                .help = "Arm the capture, then press REC: a "
                                        "failed REC is written to "
                                        "ML/LOGS/DMFAIL_n.LOG.",
                            },
#endif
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


void ogate_menu_register(void) {
  menu_add("Movie", ogate_top_menu, COUNT(ogate_top_menu));
}
