/* Host unit tests for EOS R8 0xC5 touch input in modules/fsgui/fsgui_touch.c.
 *
 * Tests the exact production code in modules/fsgui/fsgui_touch.c by defining
 * FSGUI_INTERNAL_H and providing minimal mocks for ML types and __priv_FreeMemory.
 */
#define FSGUI_HOST_TEST 1
#define FSGUI_INTERNAL_H 1

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FSGUI_KEY_PASS    1u
#define FSGUI_KEY_EATEN   0u
#define FSGUI_ASPECT_N    5
#define FSGUI_TOOL_N      3
#define FS_CREATOR_WEDGES 12
#define FS_CREATOR_SLOTS  10
#define FSG_MAX_LABELS    64

struct event {
    int type;
    int param;
    void *obj;
    int arg;
};

typedef struct {
    int count;
    int sel;
} fsg_shelf_t;

#define FSG_WB_MODE_KEEP     0
#define FSG_WB_MODE_KELVIN   7
#define FSG_WB_MODE_COUNT    8
#define FSG_WB_K_MIN         2500
#define FSG_WB_K_MAX         10000
#define FSG_WB_K_STEP        100

typedef struct {
    int r, b;
    int ba, gm;
    int moved;
    int applied;
    int wb_mode;
    int kelvin;
    int stock_mode;
    int stock_k;
    int saved_rec;
} fs_wb_t;

typedef struct {
    int sat[FS_CREATOR_WEDGES];
    int rot[FS_CREATOR_WEDGES];
    int lum[FS_CREATOR_WEDGES];
    int sel;
    int field;
    int screen;
    int dirty;
    int shadow;
    int highlight;
    int grain;
    int grain_size;
    int halation;
    int chrome;
    int fx_blue;
    int saved;
    int slot_pick;
    int slot_request;
} fs_creator_t;

/* Matches gui/fsg_creator.c */
const int fs_creator_tab_field[3] = { 0, 2, 1 };

static fsg_shelf_t  fsg_shelf;
static fs_wb_t      fsg_wb;
static fs_creator_t fsg_cr;
static volatile int fsg_run;
static volatile int fsg_screen;
static volatile int fsg_sel_req;
static volatile int fsg_apply_req;
static volatile int fsg_apply_busy;
static volatile int fsg_wb_req;
static volatile int fsg_wb_save_req;
static volatile int fsg_aspect_req;
static volatile int fsg_tool_req;
static volatile int fsg_cr_save_req;
static int          fsg_set_count;
static int          fsg_aspect_sel;
static int          fsg_tool_sel;

static int          mock_ms;
static int          mock_frees;
static void        *mock_last_freed;
static int          mock_ensure_calls;
static int          mock_set_slot_calls;
static int          mock_last_slot;

static int get_ms_clock(void) { return mock_ms; }
void fsg_host_free(void *ptr) { mock_frees++; mock_last_freed = ptr; }
static void fsgui_creator_ensure(void) { mock_ensure_calls++; }
static void fsgui_creator_set_slot(int s) { mock_set_slot_calls++; mock_last_slot = s; }

static void fs_creator_step(fs_creator_t *c, int act)
{
    if (act == 5) {
        if (c->screen == 0) {
            int t;
            for (t = 0; t < 3; t++)
                if (fs_creator_tab_field[t] == c->field) break;
            c->field = fs_creator_tab_field[(t + 1) % 3];
        }
    } else if (act == 6) {
        c->screen = (c->screen + 1) % 4;
        c->field = 0;
    }
}

#include "../../modules/fsgui/fsgui_touch.c"

static uint8_t pkt_buf[12];
static int total_eaten;
static int total_passed;

static void reset_state(void)
{
    memset(&fsg_shelf, 0, sizeof(fsg_shelf));
    memset(&fsg_wb, 0, sizeof(fsg_wb));
    memset(&fsg_cr, 0, sizeof(fsg_cr));
    fsg_shelf.count = 10;
    fsg_shelf.sel = 3;
    fsg_run = 1;
    fsg_screen = 0;
    fsg_sel_req = -1;
    fsg_apply_req = 0;
    fsg_apply_busy = 0;
    fsg_wb_req = 0;
    fsg_wb_save_req = 0;
    fsg_aspect_req = 0;
    fsg_tool_req = 0;
    fsg_cr_save_req = 0;
    fsg_set_count = 0;
    fsg_aspect_sel = 0;
    fsg_tool_sel = 0;
    mock_ensure_calls = 0;
    mock_set_slot_calls = 0;
    mock_last_slot = -1;
    memset(&fsg_t, 0, sizeof(fsg_t));
}

static int send_c5(int bmp_x, int bmp_y, int is_touch, uint8_t fid)
{
    /* Invert R8 scaling: raw_x = bmp_x * 900 / 720 (rounded up to land cleanly) */
    uint16_t raw_x = (uint16_t)((bmp_x * 900 + 719) / 720);
    uint16_t raw_y = (uint16_t)((bmp_y * 600 + 479) / 480);
    if (bmp_x == 0) raw_x = 0;
    if (bmp_y == 0) raw_y = 0;
    pkt_buf[0] = (uint8_t)(raw_x & 0xFF);
    pkt_buf[1] = (uint8_t)((raw_x >> 8) & 0xFF);
    pkt_buf[2] = (uint8_t)(raw_y & 0xFF);
    pkt_buf[3] = (uint8_t)((raw_y >> 8) & 0xFF);
    pkt_buf[4] = (uint8_t)(is_touch ? 1 : 0);
    pkt_buf[5] = 0;
    pkt_buf[6] = 0;
    pkt_buf[7] = 0;
    pkt_buf[8] = fid;
    struct event ev = { 0, 0xC5, pkt_buf, 0 };
    int rc = fsgui_touch_c5(&ev);
    if (rc == (int)FSGUI_KEY_EATEN) total_eaten++;
    else total_passed++;
    return rc;
}

static void tap(int x, int y)
{
    assert(send_c5(x, y, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(x, y, 0, 0) == (int)FSGUI_KEY_EATEN);
}

int main(void)
{
    mock_ms = 10000;

    /* 1. Scaling and malformed packet safety (must never free) */
    reset_state();
    {
        struct event bad = { 0, 0xC5, NULL, 0 };
        int f0 = mock_frees;
        assert(fsgui_touch_c5(&bad) == (int)FSGUI_KEY_PASS);
        assert(mock_frees == f0);

        struct event other = { 0, 0x0A, pkt_buf, 0 };
        assert(fsgui_touch_c5(&other) == (int)FSGUI_KEY_PASS);
        assert(mock_frees == f0);

        /* Verify raw 900x600 clamps to 719x479 */
        int sx = 0, sy = 0, st = 0;
        uint8_t sf = 99;
        pkt_buf[0] = 0xFF; pkt_buf[1] = 0x03; /* 1023 > 900 */
        pkt_buf[2] = 0xFF; pkt_buf[3] = 0x03;
        pkt_buf[4] = 1; pkt_buf[8] = 2;
        struct event hi = { 0, 0xC5, pkt_buf, 0 };
        assert(fsg_decode_c5(&hi, &sx, &sy, &st, &sf) == 1);
        assert(sx == 719 && sy == 479 && st == 1 && sf == 2);
    }

    /* 2. Screen 0: Film Shelf tap strip, card, swipe, topbar, footer */
    reset_state();
    tap(250, 400); /* left of gate -> -1 */
    assert(fsg_sel_req == 2);
    tap(150, 400); /* -2 from 2 -> 0 */
    assert(fsg_sel_req == 0);
    tap(470, 400); /* +1 from 0 -> 1 */
    assert(fsg_sel_req == 1);
    tap(580, 400); /* +2 from 1 -> 3 */
    assert(fsg_sel_req == 3);
    tap(360, 400); /* center gate -> apply */
    assert(fsg_apply_req == 1 && fsg_set_count == 1);

    /* R3: tap on main card body ignores taps; only ACTIVE LOOK pill, center gate, or footer applies */
    fsg_apply_req = 0;
    fsg_set_count = 0;
    tap(260, 200);
    assert(fsg_apply_req == 0 && fsg_set_count == 0);
    tap(420, 305); /* ACTIVE LOOK pill */
    assert(fsg_apply_req == 1 && fsg_set_count == 1);

    /* R4: short 40px horizontal flick on Film Shelf steps selection by +1 */
    fsg_sel_req = -1;
    fsg_shelf.sel = 4;
    assert(send_c5(500, 220, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(460, 220, 1, 0) == (int)FSGUI_KEY_EATEN); /* -40px flick */
    assert(send_c5(460, 220, 0, 0) == (int)FSGUI_KEY_EATEN);
    assert(fsg_sel_req == 5);

    /* Horizontal swipe left across body advances selection */
    fsg_sel_req = -1;
    fsg_shelf.sel = 4;
    assert(send_c5(500, 220, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(420, 220, 1, 0) == (int)FSGUI_KEY_EATEN); /* -80 px -> +1 */
    assert(send_c5(340, 220, 1, 0) == (int)FSGUI_KEY_EATEN); /* -160 px -> +2 */
    assert(send_c5(340, 220, 0, 0) == (int)FSGUI_KEY_EATEN);
    assert(fsg_sel_req == 6);

    /* 2nd finger swallowed and freed while owned by fsgui */
    assert(send_c5(300, 200, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(400, 200, 1, 1) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(300, 200, 0, 0) == (int)FSGUI_KEY_EATEN);

    /* Top bar cycle & close + 600ms grace */
    fsg_screen = 0;
    tap(200, 20);
    assert(fsg_screen == 1);
    tap(650, 20); /* close */
    assert(fsg_run == 0);
    mock_ms += 300; /* inside 600ms grace -> swallow + free */
    assert(send_c5(300, 200, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(300, 200, 0, 0) == (int)FSGUI_KEY_EATEN);
    mock_ms += 400; /* past 600ms grace -> pass to Canon, NO free */
    {
        int f0 = mock_frees;
        assert(send_c5(300, 200, 1, 0) == (int)FSGUI_KEY_PASS);
        assert(send_c5(300, 200, 0, 0) == (int)FSGUI_KEY_PASS);
        assert(mock_frees == f0);
    }

    /* R2: finger down during grace, then ML Menu opens & grace expires without UP ->
     * next Canon LV touch MUST pass untouched with 0 frees! */
    fsg_run = 1;
    fsg_close_now();
    mock_ms += 200; /* inside 600ms grace */
    assert(send_c5(300, 200, 1, 0) == (int)FSGUI_KEY_EATEN); /* owner = 3, down = 1 */
    mock_ms += 800; /* grace expired (ML Menu ate UP) */
    {
        int f0 = mock_frees;
        assert(send_c5(300, 200, 1, 0) == (int)FSGUI_KEY_PASS);
        assert(send_c5(300, 200, 0, 0) == (int)FSGUI_KEY_PASS);
        assert(mock_frees == f0);
    }

    /* 3. Screen 1: Aspect tap-save */
    reset_state();
    fsg_screen = 1;
    tap(200, 60 + 2 * 46 + 15); /* row 2 */
    assert(fsg_aspect_sel == 2 && fsg_aspect_req == 3);

    /* 4. Screen 2: WB 19x19 grid tap & drag + mode + kelvin + reset + apply + save .REC */
    reset_state();
    fsg_screen = 2;
    /* Grid origin (71, 98), cell 15. Center cell (9,9) is r=0, b=0 */
    tap(71 + 12 * 15 + 5, 98 + 4 * 15 + 5); /* col=12 -> r=+3, row=4 -> b=+5 */
    assert(fsg_wb.r == 3 && fsg_wb.b == 5 && fsg_wb.moved == 1);
    /* Live drag to top-left corner */
    assert(send_c5(71 + 12 * 15, 98 + 4 * 15, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(71 + 1 * 15, 98 + 1 * 15, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(71 + 1 * 15, 98 + 1 * 15, 0, 0) == (int)FSGUI_KEY_EATEN);
    assert(fsg_wb.r == -8 && fsg_wb.b == 8);
    /* WB Mode selector prev/next tap */
    fsg_wb.wb_mode = 0;
    tap(600, 100); /* next -> 1 */
    assert(fsg_wb.wb_mode == 1 && fsg_wb.moved == 1);
    tap(500, 100); /* prev -> 0 */
    assert(fsg_wb.wb_mode == 0);
    tap(500, 100); /* wrap -> 7 (KELVIN) */
    assert(fsg_wb.wb_mode == FSG_WB_MODE_KELVIN && fsg_wb.kelvin == 5500);
    /* Kelvin [-] / [+] tap and drag scrub */
    fsg_wb.wb_mode = 1;
    tap(465, 158); /* [-] -> 5400K, auto-switch to KELVIN */
    assert(fsg_wb.wb_mode == FSG_WB_MODE_KELVIN && fsg_wb.kelvin == 5400);
    tap(660, 158); /* [+] -> 5500K */
    assert(fsg_wb.kelvin == 5500);
    /* Drag across Kelvin bar to right edge -> 10000K */
    assert(send_c5(550, 158, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(684, 158, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(684, 158, 0, 0) == (int)FSGUI_KEY_EATEN);
    assert(fsg_wb.kelvin == 10000);
    /* Right panel reset shift, apply, and save .REC */
    tap(500, 215);
    assert(fsg_wb.r == 0 && fsg_wb.b == 0);
    tap(500, 336);
    assert(fsg_wb_req == 1);
    tap(500, 382);
    assert(fsg_wb_save_req == 1);

    /* 5. Screen 3: Tools tap-run */
    reset_state();
    fsg_screen = 3;
    tap(300, 60 + 1 * 46 + 15); /* row 1 */
    assert(fsg_tool_sel == 1 && fsg_tool_req == 2);

    /* 6. Screen 4: Colour Creator wheel, tabs, sliders, tone, fx, slots */
    reset_state();
    fsg_screen = 4;
    fsg_cr.screen = 0;
    fsg_cr.sel = 0;
    /* Top tabs: Sat (0), Lum (2), Hue (1) */
    tap(200, 65); assert(fsg_cr.field == 2);
    tap(300, 65); assert(fsg_cr.field == 1);
    tap(80, 65);  assert(fsg_cr.field == 0);
    /* Wheel wedge tap at 9 o'clock (cx-100, cy) -> +3 wedges */
    tap(194 - 100, 252);
    assert(fsg_cr.sel == 3);
    /* Wheel wedge tap at 3 o'clock (cx+100, cy) -> +9 wedges from 3 = 0 */
    tap(194 + 100, 252);
    assert(fsg_cr.sel == 0);
    /* Hub tap cycles series (0 -> 2 -> 1 -> 0) */
    tap(194, 252);
    assert(fsg_cr.field == 2);
    /* Slider 0 (Sat) right edge -> 200 */
    tap(684, 140);
    assert(fsg_cr.field == 0 && fsg_cr.sat[0] == 200 && fsg_cr.dirty == 1);
    /* Save badge */
    tap(500, 380);
    assert(fsg_cr_save_req == 1);

    /* R4: short 40px horizontal flick on Colour Wheel steps wedge +1 */
    fsg_cr.sel = 0;
    assert(send_c5(194 + 80, 252, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(194 + 40, 252, 1, 0) == (int)FSGUI_KEY_EATEN);
    assert(send_c5(194 + 40, 252, 0, 0) == (int)FSGUI_KEY_EATEN);
    assert(fsg_cr.sel == 1);
    fsg_cr.sel = 0;

    /* Tone screen (sub 1) */
    fsg_cr.screen = 1;
    tap(446 + 238, 150); /* shadow max +60 */
    assert(fsg_cr.field == 0 && fsg_cr.shadow == 60);
    tap(446, 230); /* highlight min -60 */
    assert(fsg_cr.field == 1 && fsg_cr.highlight == -60);
    /* R1: curve graph relative to neutral diagonal knots (in=51 -> y~341, in=204 -> y~159) */
    {
        const int gy = 96, gh = 308;
        int y_sh0 = gy + gh - 2 - (51 * (gh - 4)) / 255;
        int y_hi0 = gy + gh - 2 - (204 * (gh - 4)) / 255;
        tap(100, y_sh0); /* neutral shadow knot -> 0 */
        assert(fsg_cr.field == 0 && fsg_cr.shadow == 0);
        tap(100, y_sh0 - 90); /* above neutral -> positive shadow lift +60 */
        assert(fsg_cr.field == 0 && fsg_cr.shadow == 60);
        tap(300, y_hi0); /* neutral highlight knot -> 0 */
        assert(fsg_cr.field == 1 && fsg_cr.highlight == 0);
        tap(300, y_hi0 + 90); /* below neutral -> positive highlight pull-down +60 */
        assert(fsg_cr.field == 1 && fsg_cr.highlight == 60);
        tap(300, 96); /* top of right half -> negative highlight lift */
        assert(fsg_cr.field == 1 && fsg_cr.highlight < 0);
    }

    /* FX screen (sub 2) */
    fsg_cr.screen = 2;
    tap(24 + 320, 140); /* grain midpoint -> 50 */
    assert(fsg_cr.field == 0 && fsg_cr.grain == 50);
    tap(24 + 640, 116 + 3 * 52 + 20); /* chrome max -> 2 */
    assert(fsg_cr.field == 3 && fsg_cr.chrome == 2);

    /* Slots screen (sub 3) */
    fsg_cr.screen = 3;
    tap(16 + 352 + 50, 134 + 2 * 52 + 20); /* col 1 row 2 = slot 7 */
    assert(fsg_cr.slot_pick == 7 && fsg_cr.slot_request == 1);
    tap(200, 400); /* save line saves picked slot */
    assert(mock_set_slot_calls == 1 && mock_last_slot == 7);

    /* Global zero-leak invariant */
    assert(mock_frees == total_eaten);
    printf("PASS test_fsgui_touch: eaten=%d frees=%d passed=%d\n",
           total_eaten, mock_frees, total_passed);
    return 0;
}
