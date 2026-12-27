/* look_read.h - turn a .cube LUT or a Lightroom .xmp into the 17^3 RGB cube
 * that r8_blob_build() makes a film of.
 *
 * Both readers take the file as a stream, because a 65^3 .cube is 7 MB of text,
 * and call nothing of Magic Lantern except malloc and free, so
 * tools/host_tests/test_looks.c runs them on a computer.
 */
#ifndef LOOK_READ_H
#define LOOK_READ_H

#include <stdint.h>

#define LOOK_N    17
#define LOOK_SIZE (LOOK_N * LOOK_N * LOOK_N * 3)

/* Where the file comes from. read() returns the bytes read, 0 at the end. */
typedef struct
{
    int  (*read)(void *ctx, void *buf, int n);
    void (*yield)(void);        /* called now and then, may be NULL */
    void *ctx;
    int  pos, len;              /* start both at 0 */
    char buf[4096];
} look_src_t;

enum
{
    LOOK_OK = 0,
    LOOK_E_MEM,
    LOOK_E_FORMAT,           /* not a .cube / .xmp we can read         */
    LOOK_E_SHORT,            /* the file ends too early                */
    LOOK_E_1D3D,             /* a 1D and a 3D table in one .cube       */
    LOOK_E_LOG,              /* a LUT for Log video                    */
    LOOK_E_BIG,              /* the profile's table is over 64^3       */
    LOOK_E_TABLE,            /* the profile's table can't be decoded   */
    LOOK_E_PROFILE,          /* only names a profile kept elsewhere    */
    LOOK_E_EMPTY,            /* nothing in it that a LUT can hold      */
};
const char *look_read_error(int code);

/* If a file name or TITLE says the LUT is for Log video: 1 perhaps ("vlog look"),
 * 2 for sure ("CLog3 to 709"). */
int look_log_name(const char *name);

/* `out` gets LOOK_SIZE bytes, red fastest. `log_name` is the answer of
 * look_log_name() for the file name. */
int look_cube_read(look_src_t *src, int log_name, uint8_t *out);

/* ------------------------------------------------------------ Lightroom */

#define LOOK_XMP_CURVE_PTS 32

typedef struct
{
    int     n;                  /* under 2 = straight */
    uint8_t x[LOOK_XMP_CURVE_PTS], y[LOOK_XMP_CURVE_PTS];
} look_xmp_curve_t;

/* What an XMP asks for that a colour table cannot do. */
enum
{
    LOOK_XMP_NO_DETAIL   = 1,    /* Clarity, Texture, Dehaze     */
    LOOK_XMP_NO_GRAIN    = 2,
    LOOK_XMP_NO_VIGNETTE = 4,
    LOOK_XMP_NO_LOCAL    = 8,    /* masks, brushes, gradients    */
    LOOK_XMP_NO_POINT    = 16,   /* Point Color                  */
    LOOK_XMP_NO_TINT     = 32,   /* white balance shift, shadows tint */
    LOOK_XMP_NO_AUTO     = 64,   /* Auto Tone, auto B&W mix: they look at the photo */
    LOOK_XMP_NO_PROFILE  = 128,  /* set by the caller for look_missing */
};

/* One set of settings: the sliders as Lightroom shows them. */
typedef struct
{
    float exposure;
    float contrast, highlights, shadows, whites, blacks;
    float vibrance, saturation;
    float par[4];               /* parametric curve: shadows, darks, lights, highlights */
    float split[3];             /* its three splits */
    float hue[8], sat[8], lum[8];   /* red orange yellow green aqua blue purple magenta */
    float gray[8];              /* black & white mix */
    float grade_hue[4], grade_sat[4], grade_lum[4]; /* shadows midtones highlights global */
    float blending, balance;
    float cal[3][2];            /* calibration: red green blue, hue and saturation */
    float mono;
    look_xmp_curve_t curve[4];   /* RGB, red, green, blue */

    /* the 3D (or 1D) table of a profile */
    uint8_t *table;             /* the unpacked record, NULL = none */
    int   dims, divs, primaries, gamma;
    float amount;               /* 1 = as made */
    float table_min, table_max; /* the amounts it can be used at */
    /* the older table: hue shift, saturation and value scales over HSV */
    uint8_t *hue_table;
    int   hue_dims[3], hue_srgb;
    float hue_min, hue_max;
    int   used;                 /* some setting is not zero */
} look_xmp_set_t;

typedef struct
{
    look_xmp_set_t set[2];       /* the preset, then the look inside it */
    float temperature;          /* Kelvin, 0 = as shot */
    float tint;
    float pivot;                /* grey level that Contrast leaves alone, 0..1 */
    int   skipped;              /* LOOK_XMP_NO_* */
    int   look_missing;         /* names a profile that is not in the file */
    float look_amount;          /* how much of set[1], 0..2 */
    int   linear_profile;       /* made for a profile without contrast */
    char  look_name[40];
} look_xmp_t;

/* Read the file. On LOOK_OK, bake and then free. */
int  look_xmp_read(look_src_t *src, look_xmp_t *x);
int  look_xmp_bake(const look_xmp_t *x, uint8_t *out, void (*yield)(void));
void look_xmp_free(look_xmp_t *x);

/* shared by the two readers */
int  look_src_get(look_src_t *s);     /* next byte, -1 at the end */

#endif /* LOOK_READ_H */
