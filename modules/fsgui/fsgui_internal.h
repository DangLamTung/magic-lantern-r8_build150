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
#define FSGUI_FILM_MAX    (512 * 1024)
#define FSGUI_REC_MAX     256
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
    int  skip;       /* SKIP= line, FSG_XMP_NO_*: what an import left out */
    uint32_t src;    /* SRC= line: the .cube/.xmp the film was made of, 0 = not made yet */
    uint32_t src_now;/* the .cube/.xmp that is on the card */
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
int  fsgui_write_rec(int idx);
int  fsgui_load_template(uint8_t *tpl);
int  fsgui_save_aspect(int sel);
unsigned int fsgui_probe_cbr(unsigned int ctx);
int  fsgui_dump_flavor1(void);

/* fsgui_import.c: .cube and .xmp files. Errors of fsgui_apply_film() from these: */
#define FSGUI_IMP_ERR         (-100)    /* minus an FSG_IMP_E_* */
#define FSGUI_IMP_NO_TEMPLATE (-90)
#define FSGUI_IMP_BLOB        (-91)
#define FSGUI_IMP_WRITE       (-92)
#define FSGUI_IMP_READ        (-93)
#define FSGUI_IMP_RECORDING   (-94)
int  fsgui_is_import(const char *path);         /* 1 .cube, 2 .xmp, 0 neither */
uint32_t fsgui_import_id(const struct file_info *fi);
void fsgui_import_path(const char *path, const char *ext, char *out, int cap);
int  fsgui_import_film(int idx);
int  fsgui_import_note(int idx, char *out, int cap);
const char *fsgui_apply_error(int rc);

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

/* fsgui.c */
void fsgui_open(int screen);

#endif
