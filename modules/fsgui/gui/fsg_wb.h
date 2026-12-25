/*
 * The Fuji-style white balance shift screen: a 19x19 grid, +-9 on each axis.
 *
 * This is the shape Fuji's own WB shift uses -- two axes rather than two
 * sliders -- because the two shifts are one decision. A blue cast and a
 * magenta cast are not independent quantities; the grid says so, and a pair
 * of number boxes does not.
 *
 * The values are pushed into the CAMERA's own white balance (PROP_WBS_BA /
 * PROP_WBS_GM), not into the look, which is what makes this a Fuji recipe
 * rather than a tint.
 */
#ifndef FSG_WB_H
#define FSG_WB_H

#define FSG_WB_MODE_KEEP     0
#define FSG_WB_MODE_AWB      1
#define FSG_WB_MODE_DAYLIGHT 2
#define FSG_WB_MODE_SHADE    3
#define FSG_WB_MODE_CLOUDY   4
#define FSG_WB_MODE_TUNGSTEN 5
#define FSG_WB_MODE_FLUOR    6
#define FSG_WB_MODE_KELVIN   7
#define FSG_WB_MODE_COUNT    8

#define FSG_WB_K_MIN         2500
#define FSG_WB_K_MAX         10000
#define FSG_WB_K_STEP        100

typedef struct
{
    /*
     * FUJI'S AXES, not Canon's.
     *
     * A Fuji recipe is written "White Balance: Daylight, +2 Red & -5 Blue",
     * so the numbers a user has in front of them are R and B -- not the
     * Blue/Amber and Green/Magenta that PROP_WBS_BA/GM speak. The screen
     * edits R and B so a published recipe can be typed in as written, and
     * the two are mapped onto the camera's axes on the way out:
     *
     *   Fuji Blue (+ = cooler)  ->  Canon B/A (- = blue)
     *   Fuji Red  (+ = warmer)  ->  Canon G/M (- = magenta)
     *
     * The scale is 1:1 because both are -9..+9. That mapping is a
     * reasonable structural match, NOT a measured equivalence: no Fuji body
     * was available to compare against, so treat a transcribed recipe as
     * approximate.
     */
    int r;           /* -9..+9  Fuji Red axis, the user's number  */
    int b;           /* -9..+9  Fuji Blue axis                      */
    int ba;          /* the same pair on Canon's axes, for display */
    int gm;
    int stock_ba;    /* the base stock's own shift, which this    */
    int stock_gm;    /* one is added to                           */
    int moved;       /* the crosshair has been moved            */
    int applied;     /* the current pair is in the camera        */
    int apply_ms;    /* age of the last APPLY, for the flash-off */
    int wb_mode;     /* 0=KEEP, 1=AWB, 2=DAYLIGHT, 3=SHADE, 4=CLOUDY, 5=TUNGSTEN, 6=FLUOR, 7=KELVIN */
    int kelvin;      /* 2500..10000 (step 100), used when wb_mode == FSG_WB_MODE_KELVIN */
    int stock_mode;  /* active film .REC WB mode (0..7) */
    int stock_k;     /* active film .REC Kelvin (0 = unset) */
    int saved_rec;   /* 1 after saving WB to active film .REC */
} fs_wb_t;

const char *fsg_wb_mode_name(int mode);
void fsg_draw_wb(const fs_wb_t *w);

#endif
