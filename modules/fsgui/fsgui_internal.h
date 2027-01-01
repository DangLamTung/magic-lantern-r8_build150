#ifndef FSGUI_INTERNAL_H
#define FSGUI_INTERNAL_H

#include <module.h>
#include <config.h>
#include <dryos.h>
#include <bmp.h>
#include <menu.h>
#include <picstyle.h>
#include <fio-ml.h>
#include <property.h>
#include <lens.h>
#include <string.h>
#include <stdarg.h>

#include "../r8_common/r8_mem.h"
#include "../r8_common/r8_strbuf.h"
#include "../r8_common/r8_fio.h"
#include "gui/fsg.h"
#include "gui/fsg_creator.h"
#include "gui/fsg_wb.h"
#include "gui/fs_spring.h"
#include "fsg_order.h"
#include "fsg_userlook.h"

static inline const char *fsg_sgn(int v) { return (v > 0) ? "+" : ""; }

#define FSGUI_FILM_DIR    "ML/FILM/"
#define FSGUI_CAN_PATH    "ML/DATA/FILMCAN.DAT"
#define FSGUI_AUTO_FLAG   "ML/SETTINGS/fsgui.auto"
#define FSGUI_AUTO_WB     "ML/SETTINGS/fsgui.auto.wb"
#define FSGUI_AUTO_LENS   "ML/SETTINGS/fsgui.auto.lens"
#define FSGUI_DUMP_PATH   "ML/LOGS/FLAVOR1.BIN"
/* Not FSGUI.CFG: that is the module's own config file (fsgui.cfg, FAT ignores case),
 * which ML rewrites or removes at every config save. */
#define FSGUI_CFG_PATH    "ML/SETTINGS/FILMSEL.CFG"
#define FSGUI_LOG_PATH    "ML/LOGS/FSGUI.LOG"
#define FSGUI_FILM_PROP   0x04010001u
#define FSGUI_STYLE_PROP  0x80000028u
#define FSGUI_FILM_STYLE  0x21
#define FSGUI_WB_MODE_PROP 0x8000000Du  /* PROP_WB_MODE_PH */
#define FSGUI_WB_K_PROP   0x8000000Eu   /* PROP_WB_KELVIN_PH */
#define FSGUI_WB_GM_PROP  0x80000010u   /* PROP_WBS_GM */
#define FSGUI_WB_BA_PROP  0x80000011u   /* PROP_WBS_BA */
#define FSGUI_FILM_MAX    (512 * 1024)
#define FSGUI_REC_MAX     256
#define FSGUI_CFG_MAX     384
#define FSGUI_ASPECT_PATH "ML/SETTINGS/aspect.cfg"
#define FSGUI_TOOL_N      3
#define FSGUI_FULL_MAX    83036u

#define FSGUI_CANON_GUIMODE_LV   0xC053
#define FSGUI_CANON_GUIMODE_MENU 0x2003
#define FSGUI_KEY_PASS    1u
#define FSGUI_KEY_EATEN   0u

extern int ml_ui_capture_inputs;
extern void SetGUIRequestMode(int mode);
extern uint8_t  r8_flavor1_hdr[83036];
extern uint32_t r8_flavor1_len;
#define fsg_flavor1_full r8_flavor1_hdr
#define fsg_flavor1_len  r8_flavor1_len

typedef struct {
    char name[40];
    char brand[16];
    int  wb_ba;
    int  wb_gm;
    int  wb_mode;
    int  wb_k;
    int  aspect;
    int  group;      /* GROUP= line, -1 = from the name and brand */
    int  valid;
} fsg_rec_t;

typedef struct {
    const char *label;
    const char *detail;
    int         canon_val;
} fsg_aspect_t;

extern fsg_shelf_t    fsg_shelf;
extern fs_wb_t        fsg_wb;
extern char           fsg_paths[FSG_MAX_LABELS][96];
extern char           fsg_names[FSG_MAX_LABELS][36];
extern int            fsg_real_files;
extern volatile int   fsg_run;
extern volatile int   fsg_screen;
extern fs_creator_t   fsg_cr;
extern int            fsg_photo_look_on;
extern int            fsg_hal_radius_from_recipe;
extern int            fsg_cr_ready;
extern volatile int   fsg_cr_save_req;
extern char           fsg_slot_names[FS_CREATOR_SLOTS][24];
extern int            fsg_cr_sig_valid;
extern volatile int   fsg_sel_req;
extern volatile int   fsg_apply_req;
extern volatile int   fsg_apply_busy;
extern volatile int   fsg_wb_req;
extern volatile int   fsg_wb_save_req;
extern volatile int   fsg_aspect_req;
extern volatile int   fsg_xpan_lv_req;
extern volatile int   fsg_tool_req;
extern volatile int   fsg_lens_req;
extern int            fsg_set_count;
extern uint32_t       fsg_last_len;
extern fsg_rec_t      fsg_recs[FSG_MAX_LABELS];
extern unsigned char  fsg_group[FSG_MAX_LABELS];
extern int            fsg_active_idx;
extern char           fsg_active_name[40];
#define FSGUI_ASPECT_N 5
extern const fsg_aspect_t fsg_aspects[FSGUI_ASPECT_N];
extern int            fsg_aspect_sel;
extern int            fsg_aspect_saved;
extern int            fsg_tool_sel;

/* fsgui_storage.c */
void fsgui_scan_films(void);
void fsgui_update_stock_meta(void);
int  fsgui_inject_test_lens(const char **out_name);
void fsgui_apply_wb(void);
void fsgui_sync_wb_from_camera(void);
int  fsgui_save_wb_rec(int idx);
int  fsg_wb_mode_from_canon(int canon_mode);
int  fsg_wb_mode_to_canon(int mode);
void fsgui_log_line(const char *fmt, ...);
void fsgui_cfg_save(void);
void fsgui_cfg_load(void);
int  fsgui_apply_film(int idx);
int  fsgui_present(void);
int  fsgui_film_from_cube(const char *path, const char *name, const uint8_t *cube);
int  fsgui_apply_file(const char *path, const char *name, int kelvin);
const char *fsgui_live_name(void);
int  fsgui_film_off(void);
int  fsgui_film_live(void);
void fsgui_ensure_films(void);
const char *fsgui_apply_error(int rc);
int  fsgui_write_rec(int idx);
int  fsgui_load_template(uint8_t *tpl);
int  fsgui_save_aspect(int sel);
unsigned int fsgui_probe_cbr(unsigned int ctx);
int  fsgui_dump_flavor1(void);

/* fsgui_creator.c */
void fsgui_creator_ensure(void);
void fsgui_creator_set_slot(int slot);
void fsgui_creator_scan_slots(void);
const char *fsgui_creator_slot_path(void);
int  fsgui_creator_save(void);
int  fsgui_creator_load_slot(void);
void fsgui_sel_look_push(void *p, int s);
void fsgui_sel_look_toggle(void *p, int s);
void fsgui_sel_creator_save(void *p, int s);
void fsgui_sel_creator_load(void *p, int s);
void fsgui_sel_creator_wheel(void *p, int s);
int  fsgui_bake_wheel(char *msg, int cap);
void fsgui_sel_bake(void *p, int s);

/* fsgui_touch.c */
void fsgui_touch_reset(void);
void fsgui_touch_mark_close(void);
int  fsgui_touch_c5(struct event *ev);

/* ---- LiveView Translucent Film Bar + floating [FILM] pill (fsgui_lvbar.c) ---- */
#define FSG_LV_PILL_X        610
#define FSG_LV_PILL_Y        276
#define FSG_LV_PILL_W        96
#define FSG_LV_PILL_H        48
#define FSG_LV_PILL_HIT_X0   604
#define FSG_LV_PILL_HIT_X1   712
#define FSG_LV_PILL_HIT_Y0   270
#define FSG_LV_PILL_HIT_Y1   330

#define FSG_LV_BAR_Y         296
#define FSG_LV_BAR_H         184   /* y = 296..479 */
#define FSG_LV_HDR_Y         298
#define FSG_LV_HDR_H         32    /* y = 298..329 */
#define FSG_LV_BODY_Y        330
#define FSG_LV_BODY_H        126   /* y = 330..455 */
#define FSG_LV_FTR_Y         456
#define FSG_LV_FTR_H         24    /* y = 456..479 */
#define FSG_LV_CARD_PITCH    132

/* Header tab buttons */
#define FSG_LV_TAB_Y0        300
#define FSG_LV_TAB_Y1        328
#define FSG_LV_BTN_FILM_X0   404
#define FSG_LV_BTN_FILM_X1   468
#define FSG_LV_BTN_WB_X0     474
#define FSG_LV_BTN_WB_X1     526
#define FSG_LV_BTN_RATIO_X0  532
#define FSG_LV_BTN_RATIO_X1  608
#define FSG_LV_BTN_FULL_X0   614
#define FSG_LV_BTN_FULL_X1   672
#define FSG_LV_BTN_CLOSE_X0  678
#define FSG_LV_BTN_CLOSE_X1  714

/* RATIO sub-mode controls */
#define FSG_LV_ASPECT_N      7
#define FSG_LV_ASP_CARD_X0   13
#define FSG_LV_ASP_CARD_W    94
#define FSG_LV_ASP_CARD_GAP  6
#define FSG_LV_ASP_CARD_Y0   338
#define FSG_LV_ASP_CARD_Y1   404
#define FSG_LV_ASP_ACT_Y0    412
#define FSG_LV_ASP_ACT_Y1    446
#define FSG_LV_ASP_LV_X0     444
#define FSG_LV_ASP_LV_X1     592
#define FSG_LV_ASP_RST_X0    600
#define FSG_LV_ASP_RST_X1    704

/* from xpan_mmu.mo, if loaded */
extern WEAK_FUNC(ret_0) int xpan_api_present(void);
extern WEAK_FUNC(ret_0) int xpan_api_count(void);
extern WEAK_FUNC(ret_0) int xpan_api_mode(void);
extern WEAK_FUNC(ret_0) const char *xpan_api_name(int idx);
extern WEAK_FUNC(ret_0) int xpan_api_lv_mode(void);
extern WEAK_FUNC(ret_0) int xpan_api_set(int idx, int auto_lv);
extern WEAK_FUNC(ret_0) int xpan_api_set_lv_mode(int m);

/* WB sub-mode controls */
#define FSG_LV_WB_PILL_N     6
#define FSG_LV_WB_PILL_X0    16
#define FSG_LV_WB_PILL_W     42
#define FSG_LV_WB_PILL_GAP   2
#define FSG_LV_WB_PILL_Y0    338
#define FSG_LV_WB_PILL_Y1    370

#define FSG_LV_WB_K_Y0       384
#define FSG_LV_WB_K_Y1       422
#define FSG_LV_WB_K_MIN_X0   16
#define FSG_LV_WB_K_MIN_X1   42
#define FSG_LV_WB_K_SLD_X0   44
#define FSG_LV_WB_K_SLD_X1   240
#define FSG_LV_WB_K_PLS_X0   242
#define FSG_LV_WB_K_PLS_X1   268

#define FSG_LV_WB_PAD_X0     296
#define FSG_LV_WB_PAD_Y0     338
#define FSG_LV_WB_PAD_W      170
#define FSG_LV_WB_PAD_H      110
#define FSG_LV_WB_PAD_X1     (FSG_LV_WB_PAD_X0 + FSG_LV_WB_PAD_W)
#define FSG_LV_WB_PAD_Y1     (FSG_LV_WB_PAD_Y0 + FSG_LV_WB_PAD_H)

#define FSG_LV_WB_RST_X0     484
#define FSG_LV_WB_RST_X1     590
#define FSG_LV_WB_SAV_X0     598
#define FSG_LV_WB_SAV_X1     704
#define FSG_LV_WB_ACT_Y0     412
#define FSG_LV_WB_ACT_Y1     446

extern int          fsg_lv_pill;
extern volatile int fsg_lv_open;
extern volatile int fsg_lv_pill_shown;
extern volatile int fsg_lv_tab;
extern volatile int fsg_lv_sel;
extern volatile int fsg_lv_drag_active;
extern volatile int fsg_lv_drag_px;
extern volatile int fsg_lv_wb_reset_req;
extern volatile int fsg_lv_wb_save_req;
extern volatile int fsg_lv_open_full_req;
extern volatile int fsg_lv_aspect_sel;
extern volatile int fsg_lv_aspect_req;
extern volatile int fsg_lv_xpan_lv_req;
extern volatile int fsg_lv_dirty;

void fsgui_lv_ensure_task(void);
void fsgui_lv_open(int tab);
void fsgui_lv_open_after_menu(int tab);
void fsgui_lv_close(void);
void fsgui_lv_stop(void);
void fsgui_lv_step(int step, int delay_ms);
void fsgui_lv_select_aspect(int idx, int delay_ms);
void fsgui_lv_schedule_wb(int delay_ms);
unsigned int fsgui_lv_keypress_raw(struct event *ev);
int  fsgui_lv_wb_mode_from_pill(int pill_idx);

/* fsgui.c */
void fsgui_open(int screen);
int  fsgui_shortcut_is_press(int param);
int  fsgui_shortcut_is_unpress(int param);

#endif
