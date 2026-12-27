/* fsg_import.h - turn a .cube LUT or a Lightroom .xmp into the 17^3 RGB cube
 * that r8_blob_build() makes a film of.
 *
 * Both readers take the file as a stream, because a 65^3 .cube is 7 MB of text,
 * and call nothing of Magic Lantern except malloc and free, so
 * tools/host_tests/test_fsgui_import.c runs them on a computer.
 */
#ifndef FSG_IMPORT_H
#define FSG_IMPORT_H

#include <stdint.h>

#define FSG_IMP_N    17
#define FSG_IMP_SIZE (FSG_IMP_N * FSG_IMP_N * FSG_IMP_N * 3)

/* Where the file comes from. read() returns the bytes read, 0 at the end. */
typedef struct
{
    int  (*read)(void *ctx, void *buf, int n);
    void (*yield)(void);        /* called now and then, may be NULL */
    void *ctx;
    int  pos, len;              /* start both at 0 */
    char buf[4096];
} fsg_src_t;

enum
{
    FSG_IMP_OK = 0,
    FSG_IMP_E_MEM,
    FSG_IMP_E_FORMAT,           /* not a .cube / .xmp we can read         */
    FSG_IMP_E_SHORT,            /* the file ends too early                */
    FSG_IMP_E_1D3D,             /* a 1D and a 3D table in one .cube       */
    FSG_IMP_E_LOG,              /* a LUT for Log video                    */
    FSG_IMP_E_BIG,              /* the profile's table is over 33^3       */
    FSG_IMP_E_TABLE,            /* the profile's table can't be decoded   */
    FSG_IMP_E_PROFILE,          /* only names a profile kept elsewhere    */
    FSG_IMP_E_HUETABLE,         /* the profile is an older hue table      */
    FSG_IMP_E_EMPTY,            /* nothing in it that a LUT can hold      */
};
const char *fsg_import_error(int code);

/* 1 if a file name or TITLE says the LUT is for Log video. */
int fsg_import_log_name(const char *name);

/* `out` gets FSG_IMP_SIZE bytes, red fastest. `log_name` is the answer of
 * fsg_import_log_name() for the file name. */
int fsg_cube_read(fsg_src_t *src, int log_name, uint8_t *out);

/* ------------------------------------------------------------ Lightroom */

#define FSG_XMP_CURVE_PTS 32

typedef struct
{
    int     n;                  /* under 2 = straight */
    uint8_t x[FSG_XMP_CURVE_PTS], y[FSG_XMP_CURVE_PTS];
} fsg_xmp_curve_t;

/* What an XMP asks for that a colour table cannot do. */
enum
{
    FSG_XMP_NO_DETAIL   = 1,    /* Clarity, Texture, Dehaze     */
    FSG_XMP_NO_GRAIN    = 2,
    FSG_XMP_NO_VIGNETTE = 4,
    FSG_XMP_NO_LOCAL    = 8,    /* masks, brushes, gradients    */
    FSG_XMP_NO_POINT    = 16,   /* Point Color                  */
    FSG_XMP_NO_TINT     = 32,   /* white balance tint           */
    FSG_XMP_NO_OLD      = 64,   /* sliders of Lightroom 3 and older */
    FSG_XMP_NO_PROFILE  = 128,  /* set by the caller for look_missing */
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
    fsg_xmp_curve_t curve[4];   /* RGB, red, green, blue */

    /* the 3D (or 1D) table of a profile */
    uint8_t *table;             /* the unpacked record, NULL = none */
    int   dims, divs, primaries, gamma;
    float amount;               /* 1 = as made */
    int   used;                 /* some setting is not zero */
} fsg_xmp_set_t;

typedef struct
{
    fsg_xmp_set_t set[2];       /* the preset, then the look inside it */
    float temperature;          /* Kelvin, 0 = as shot */
    float tint;
    float pivot;                /* grey level that Contrast leaves alone, 0..1 */
    int   skipped;              /* FSG_XMP_NO_* */
    int   look_missing;         /* 1: names a profile that is not in the file, 2: a hue table */
    int   linear_profile;       /* made for a profile without contrast */
    char  look_name[40];
} fsg_xmp_t;

/* Read the file. On FSG_IMP_OK, bake and then free. */
int  fsg_xmp_read(fsg_src_t *src, fsg_xmp_t *x);
int  fsg_xmp_bake(const fsg_xmp_t *x, uint8_t *out, void (*yield)(void));
void fsg_xmp_free(fsg_xmp_t *x);

/* shared by the two readers */
int  fsg_src_get(fsg_src_t *s);     /* next byte, -1 at the end */

#endif /* FSG_IMPORT_H */
