/* Host test for the .cube and Lightroom .xmp readers of the module looks.
 *
 *   gcc -O1 -Wall -Wextra -fsanitize=address,undefined \
 *       tools/host_tests/test_looks.c -o /tmp/t && /tmp/t
 */
#define LOOK_HOST_TEST
#include <stdio.h>
#include "../../modules/looks/look_cube.c"
#undef N
#undef ONE
#undef MICRO
#include "../../modules/looks/look_xmp.c"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define NEAR(a, b, d) CHECK((a) - (b) <= (d) && (b) - (a) <= (d))

static uint8_t out[LOOK_SIZE];
static uint8_t *node(int r, int g, int b) { return out + ((b * 17 + g) * 17 + r) * 3; }

typedef struct { const char *p; int n; } mem_t;
static int mem_read(void *ctx, void *buf, int n)
{
    mem_t *m = ctx;
    if (n > m->n) n = m->n;
    memcpy(buf, m->p, (size_t)n);
    m->p += n;
    m->n -= n;
    return n;
}
static look_src_t src;
static mem_t mem;
static look_src_t *open_mem(const char *t, int n)
{
    memset(&src, 0, sizeof src);
    mem.p = t;
    mem.n = n;
    src.read = mem_read;
    src.ctx = &mem;
    return &src;
}

/* ---- .cube */

static char text[1200000];
static int cube_text(int size, const char *head)
{
    int r, g, b, n = sprintf(text, "%sLUT_3D_SIZE %d\n", head, size);
    for (b = 0; b < size; b++)
        for (g = 0; g < size; g++)
            for (r = 0; r < size; r++)
                n += sprintf(text + n, "%.6f %.6f %.6f\n", (double)b / (size - 1),
                             (double)g / (size - 1), (double)r / (size - 1));
    return n;
}
static int cube(int n, int log) { return look_cube_read(open_mem(text, n), log, out); }

static void test_cube(void)
{
    static const int sizes[] = { 2, 17, 25, 33 };
    unsigned k;
    int i, n;
    for (k = 0; k < sizeof sizes / sizeof sizes[0]; k++)       /* red and blue swapped */
    {
        CHECK(cube(cube_text(sizes[k], ""), 0) == LOOK_OK);
        for (i = 0; i < 17; i++)
        {
            NEAR(node(i, 3, 9)[2], i * 255 / 16, 1);
            NEAR(node(i, 3, 9)[1], 3 * 255 / 16, 1);
            NEAR(node(i, 3, 9)[0], 9 * 255 / 16, 1);
        }
    }
    CHECK(cube(cube_text(17, "\xEF\xBB\xBFTITLE \"x\"\r\n# note\n\nDOMAIN_MAX 2 2 2\n"), 0) == LOOK_OK);
    NEAR(node(16, 16, 16)[0], 127, 1);
    n = cube_text(17, "");
    CHECK(cube(n - 40, 0) == LOOK_E_SHORT);
    CHECK(cube(n, look_log_name("My vlog look")) == LOOK_OK);  /* not black at 1/16 */
    CHECK(cube(n, look_log_name("clog3_to_arri_logc3")) == LOOK_E_LOG);
    CHECK(!look_log_name("Catalog 7"));
    CHECK(!look_log_name("Kodak to Fuji"));

    n = sprintf(text, "LUT_1D_SIZE 3\n0 0 0\n6e-1 .5 0.4\n1 1 1\n");
    CHECK(cube(n, 0) == LOOK_OK);
    NEAR(node(8, 8, 8)[0], 153, 1);
    NEAR(node(8, 0, 16)[2], 255, 1);
    n = sprintf(text, "LUT_1D_SIZE 3\n0 0 0\n0 0 0\n1 1 1\n");
    CHECK(cube(n, 1) == LOOK_E_LOG);
    CHECK(cube(n, 0) == LOOK_OK);
    n = sprintf(text, "LUT_1D_SIZE 4096\n");       /* the size does not fit in millionths */
    for (i = 0; i < 4096; i++) n += sprintf(text + n, "%.5f %.5f %.5f\n", i / 4095., 1 - i / 4095., .5);
    CHECK(cube(n, 0) == LOOK_OK);
    NEAR(node(8, 4, 0)[0], 128, 1);
    NEAR(node(16, 4, 0)[0], 255, 1);
    NEAR(node(8, 4, 0)[1], 191, 1);
    n = sprintf(text, "LUT_1D_SIZE 2\nLUT_3D_SIZE 2\n0 0 0\n");
    CHECK(cube(n, 0) == LOOK_E_1D3D);
    n = sprintf(text, "hello\n1 2\n");
    CHECK(cube(n, 0) == LOOK_E_FORMAT);
    CHECK(cube(0, 0) == LOOK_E_FORMAT);
}

/* ---- .xmp */

static look_xmp_t xmp;
static float chart_pivot;       /* Contrast turns around a level that depends on the photo */
static int preset(const char *attrs, const char *inside)
{
    int rc, n = snprintf(text, sizeof text,
        "<?xpacket begin=''?><!-- a > b -->\n<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF>"
        "<rdf:Description rdf:about=\"\" xmlns:crs=\"http://ns.adobe.com/camera-raw-settings/1.0/\"\n"
        " crs:PresetType=\"Normal\" %s>%s</rdf:Description></rdf:RDF></x:xmpmeta>\n", attrs, inside);
    rc = look_xmp_read(open_mem(text, n), &xmp);
    if (rc != LOOK_OK) return rc;
    if (chart_pivot > 0.0f) xmp.pivot = chart_pivot;
    rc = look_xmp_bake(&xmp, out, 0);
    look_xmp_free(&xmp);
    return rc;
}

/* The unpacked record in one stored deflate block, in Adobe's base 85. */
static int pack_table(const uint8_t *rec, int size, char *o)
{
    static const char abc[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                              ".-:+=^!/*?`'|()[]{}@%$#";
    static uint8_t z[40000];
    uint32_t a = 1, b = 0, v;
    int i, k, n = 0, m = 0;
    for (i = 0; i < 4; i++) z[n++] = (uint8_t)(size >> (8 * i));
    z[n++] = 0x78; z[n++] = 0x01; z[n++] = 1;
    z[n++] = (uint8_t)size; z[n++] = (uint8_t)(size >> 8);
    z[n++] = (uint8_t)~size; z[n++] = (uint8_t)(~size >> 8);
    for (i = 0; i < size; i++) { z[n++] = rec[i]; a = (a + rec[i]) % 65521; b = (b + a) % 65521; }
    v = (b << 16) | a;
    for (i = 3; i >= 0; i--) z[n++] = (uint8_t)(v >> (8 * i));
    for (i = 0; i < n; i += 4)
    {
        int left = n - i < 4 ? n - i : 4;
        for (v = 0, k = 0; k < left; k++) v |= (uint32_t)z[i + k] << (8 * k);
        for (k = 0; k < left + 1; k++, v /= 85)
        {
            if (abc[v % 85] == '\'') m += sprintf(o + m, "&apos;");
            else o[m++] = abc[v % 85];
        }
    }
    o[m] = 0;
    return m;
}

static void put32(uint8_t **p, uint32_t v)
{
    int i;
    for (i = 0; i < 4; i++) *(*p)++ = (uint8_t)(v >> (8 * i));
}

/* A 3D table of `d` steps that turns red into blue and back, sRGB in and out. */
static int swap_table(uint8_t *rec, int d)
{
    uint8_t *p = rec;
    int r, g, b, c;
    put32(&p, 1); put32(&p, 1); put32(&p, 3); put32(&p, (uint32_t)d);
    for (r = 0; r < d; r++)
        for (g = 0; g < d; g++)
            for (b = 0; b < d; b++)
            {
                int in[3] = { r, g, b }, to[3] = { b, g, r };
                for (c = 0; c < 3; c++)
                {
                    int v = (to[c] * 65535 + (d >> 1)) / (d - 1) - (in[c] * 65535 + (d >> 1)) / (d - 1);
                    *p++ = (uint8_t)v;
                    *p++ = (uint8_t)(v >> 8);
                }
            }
    put32(&p, 0); put32(&p, 1); put32(&p, 0);
    for (r = 0; r < 4; r++) put32(&p, r == 1 ? 0 : r == 3 ? 0x40000000u : 0);
    return (int)(p - rec);
}

/* A look table of 2 hues x 2 saturations x 1 value that turns every hue by `turn`
 * degrees, usable between the amounts 0 and `max`. */
static int hue_table(uint8_t *rec, float turn, int max)
{
    uint8_t *p = rec;
    float f[3] = { turn, 1.0f, 1.0f };
    int i, k;
    uint32_t u;
    put32(&p, 0); put32(&p, 2); put32(&p, 2); put32(&p, 2); put32(&p, 1);
    for (i = 0; i < 4; i++) for (k = 0; k < 3; k++) { memcpy(&u, &f[k], 4); put32(&p, u); }
    put32(&p, 0);
    put32(&p, 0); put32(&p, 0);
    put32(&p, 0); put32(&p, max == 2 ? 0x40000000u : 0x3FF00000u);
    return (int)(p - rec);
}

static char attrs[60000];

/* A preset that carries a look, with the look's Amount and its table and settings. */
static int with_look(const char *user, const char *amount, const char *look, const uint8_t *rec, int n)
{
    static char body[60000];
    int i = sprintf(body, "<crs:Look><rdf:Description crs:Name=\"Mine\" crs:Amount=\"%s\"><crs:Parameters>"
                    "<rdf:Description %s", amount, look);
    if (n)
    {
        i += sprintf(body + i, " crs:Table_AB=\"");
        i += pack_table(rec, n, body + i);
        i += sprintf(body + i, "\"");
    }
    strcpy(body + i, "/></crs:Parameters></rdf:Description></crs:Look>");
    return preset(user, body);
}

static void test_looks(void)
{
    static uint8_t rec[20000];
    uint8_t want[3];
    int n;

    /* Settings of a look follow its Amount: +0.5 EV at 200 % is +0.91, at 0 nothing. */
    CHECK(preset("crs:Exposure2012=\"0.909\"", "") == LOOK_OK);
    memcpy(want, node(8, 6, 4), 3);
    CHECK(with_look("", "2", "crs:Exposure2012=\"+0.50\"", 0, 0) == LOOK_OK);
    NEAR(node(8, 6, 4)[0], want[0], 1);
    NEAR(node(8, 6, 4)[2], want[2], 1);
    CHECK(with_look("", "0", "crs:Exposure2012=\"+0.50\"", 0, 0) == LOOK_OK);
    NEAR(node(8, 6, 4)[0], 128, 1);

    /* A look with its settings decides between colour and grey. */
    CHECK(with_look("crs:ConvertToGrayscale=\"True\"", "1", "crs:ConvertToGrayscale=\"False\" crs:Vibrance=\"1\"",
                    0, 0) == LOOK_OK);
    CHECK(node(16, 0, 0)[0] > node(16, 0, 0)[2] + 100);

    /* The table of a look comes before colour grading: a swap of red and blue must
     * not swap the tint of the shadows. */
    n = swap_table(rec, 9);
    CHECK(with_look("crs:SplitToningShadowHue=\"0\" crs:SplitToningShadowSaturation=\"60\"", "1", "", rec, n) == LOOK_OK);
    CHECK(node(4, 4, 4)[0] > node(4, 4, 4)[2] + 5);

    /* The older kind of table: half of a turn by 120 degrees in ProPhoto RGB. */
    n = hue_table(rec, 120.0f, 2);
    CHECK(with_look("", "1", "", rec, n) == LOOK_OK);
    CHECK(node(12, 4, 4)[1] > node(12, 4, 4)[0] && node(12, 4, 4)[1] > node(12, 4, 4)[2]);
    NEAR(node(8, 8, 8)[0], 128, 1);
    CHECK(with_look("", "0", "", rec, n) == LOOK_OK);
    NEAR(node(12, 4, 4)[0], 191, 1);
    CHECK(with_look("", "2", "", rec, n) == LOOK_OK);
    memcpy(want, node(12, 4, 4), 3);
    CHECK(want[2] > want[0] && want[2] > want[1]);
    n = hue_table(rec, 120.0f, 1);                  /* 200 % asked, but it ends at 100 % */
    CHECK(with_look("", "2", "", rec, n) == LOOK_OK);
    CHECK(node(12, 4, 4)[1] > node(12, 4, 4)[2]);
    rec[8] = rec[12] = 255;                         /* larger than the record */
    CHECK(with_look("", "1", "", rec, n) == LOOK_E_TABLE);

    /* Lightroom 3: the sliders of then, at their start they are no change at all. */
    CHECK(preset("crs:ProcessVersion=\"5.7\" crs:Exposure=\"0.00\" crs:Brightness=\"50\" crs:Contrast=\"25\" "
                 "crs:Shadows=\"5\"", "<crs:ToneCurve><rdf:Seq><rdf:li>0, 0</rdf:li><rdf:li>32, 22</rdf:li>"
                 "<rdf:li>64, 56</rdf:li><rdf:li>128, 128</rdf:li><rdf:li>192, 196</rdf:li>"
                 "<rdf:li>255, 255</rdf:li></rdf:Seq></crs:ToneCurve>") == LOOK_E_EMPTY);
    CHECK(preset("crs:ProcessVersion=\"5.7\" crs:Exposure=\"0.50\" crs:Brightness=\"75\"", "") == LOOK_OK);
    NEAR(node(8, 8, 8)[0], 181, 2);                 /* together one stop */
    CHECK(preset("crs:ProcessVersion=\"11.0\" crs:Exposure=\"2.00\" crs:Vibrance=\"5\"", "") == LOOK_OK);
    NEAR(node(8, 8, 8)[0], 128, 1);                 /* left over from an older version */

    /* What can't be done is said. */
    CHECK(preset("crs:AutoTone=\"True\" crs:Vibrance=\"5\" crs:IncrementalTemperature=\"+10\"",
                 "<crs:PointColors><rdf:Seq><rdf:li>-1.000000, -1.0</rdf:li></rdf:Seq></crs:PointColors>") == LOOK_OK);
    CHECK(xmp.skipped == (LOOK_XMP_NO_AUTO | LOOK_XMP_NO_TINT));
    CHECK(preset("crs:Vibrance=\"5\"", "<crs:PointColors><rdf:Seq><rdf:li>0.5, 0.3</rdf:li></rdf:Seq></crs:PointColors>") == LOOK_OK);
    CHECK(xmp.skipped == LOOK_XMP_NO_POINT);
    CHECK(preset("crs:WhiteBalance=\"Daylight\" crs:Temperature=\"5500\" crs:Vibrance=\"5\"", "") == LOOK_OK);
    CHECK((int)xmp.temperature == 5500);
    CHECK(preset("crs:WhiteBalance=\"As Shot\" crs:Temperature=\"5500\" crs:Vibrance=\"5\"", "") == LOOK_OK);
    CHECK((int)xmp.temperature == 0);

    /* Regression: negative grade/split-tone hue must not index before lr_tint[r][0]. */
    CHECK(preset("crs:ColorGradeMidtoneHue=\"-30\" crs:ColorGradeMidtoneSat=\"50\" "
                 "crs:SplitToningShadowHue=\"-180\" crs:SplitToningShadowSaturation=\"60\"", "") == LOOK_OK);

    /* Regression: non-finite or huge hue_table values must not hang apply_hue_table(). */
    {
        uint32_t bad_vals[3] = { 0x7F800000u /* +Inf */, 0x60A00000u /* ~9.2e19 */, 0x7FC00000u /* NaN */ };
        for (int bi = 0; bi < 3; bi++)
        {
            float bf;
            memcpy(&bf, &bad_vals[bi], 4);
            n = hue_table(rec, bf, 2);
            CHECK(with_look("", "1", "", rec, n) == LOOK_OK);
        }
    }

    /* Regression: short DOMAIN_MI line must not read past NUL; huge near-equal domain must fail cleanly. */
    {
        const char *short_dom = "LUT_3D_SIZE 2\nDOMAIN_MI\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
        CHECK(look_cube_read(open_mem(short_dom, (int)strlen(short_dom)), 0, out) == LOOK_OK);
        const char *tiny_span = "LUT_3D_SIZE 2\nDOMAIN_MIN 1999.999999 0 0\nDOMAIN_MAX 2000.000000 1 1\n"
                                "0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
        CHECK(look_cube_read(open_mem(tiny_span, (int)strlen(tiny_span)), 0, out) == LOOK_E_FORMAT);
    }
}

static void test_xmp(void)
{
    static uint8_t rec[20000];
    int i, n;

    CHECK(preset("", "") == LOOK_E_EMPTY);
    CHECK(preset("crs:Sharpness=\"40\"", "") == LOOK_E_EMPTY);
    CHECK(look_xmp_read(open_mem("404: Not Found", 14), &xmp) == LOOK_E_FORMAT);

    /* Camera Raw 18.7 takes neutral 64, 128 and 191 to 103, 181 and 227 with
     * Exposure +1, and to 35, 117 and 211 with Contrast +100. */
    CHECK(preset("crs:Exposure2012=\"+1.00\"", "") == LOOK_OK);
    NEAR(node(4, 4, 4)[0], 103, 2);
    NEAR(node(8, 8, 8)[0], 181, 2);
    NEAR(node(12, 12, 12)[0], 227, 2);
    CHECK(node(8, 8, 8)[0] == node(8, 8, 8)[1]);
    CHECK(node(0, 0, 0)[0] == 0);
    CHECK(node(16, 16, 16)[0] == 255);
    CHECK(preset("", "<crs:Exposure2012>+1.00</crs:Exposure2012>") == LOOK_OK);
    NEAR(node(8, 8, 8)[0], 181, 2);
    chart_pivot = 0.54f;
    CHECK(preset("crs:Contrast2012=\"+100\"", "") == LOOK_OK);
    chart_pivot = 0.0f;
    NEAR(node(4, 4, 4)[0], 35, 3);
    NEAR(node(8, 8, 8)[0], 117, 3);
    NEAR(node(12, 12, 12)[0], 211, 3);

    CHECK(preset("crs:Saturation=\"-100\"", "") == LOOK_OK);
    for (i = 0; i < 17; i++) NEAR(node(i, 5, 16 - i)[0], node(i, 5, 16 - i)[2], 1);
    CHECK(preset("crs:ConvertToGrayscale=\"True\" crs:GrayMixerRed=\"-60\"", "") == LOOK_OK);
    NEAR(node(16, 0, 0)[0], node(16, 0, 0)[1], 1);

    /* A point curve, the old one ignored beside it; a mask and grain left out. */
    CHECK(preset("crs:GrainAmount=\"20\" crs:Clarity2012=\"0\"",
        "<crs:ToneCurvePV2012><rdf:Seq><rdf:li>0, 30</rdf:li><rdf:li>255, 220</rdf:li></rdf:Seq>"
        "</crs:ToneCurvePV2012><crs:ToneCurve><rdf:Seq><rdf:li>0, 0</rdf:li><rdf:li>255, 9</rdf:li>"
        "</rdf:Seq></crs:ToneCurve><crs:MaskGroupBasedCorrections><rdf:Seq><rdf:li>"
        "<rdf:Description crs:LocalExposure2012=\"1\" crs:Exposure2012=\"4\"/></rdf:li></rdf:Seq>"
        "</crs:MaskGroupBasedCorrections>") == LOOK_OK);
    NEAR(node(0, 0, 0)[0], 30, 1);
    NEAR(node(16, 16, 16)[1], 220, 1);
    CHECK(xmp.skipped == (LOOK_XMP_NO_GRAIN | LOOK_XMP_NO_LOCAL));

    CHECK(preset("crs:WhiteBalance=\"Custom\" crs:Temperature=\"5200\" crs:Vibrance=\"+10\"", "") == LOOK_OK);
    CHECK((int)xmp.temperature == 5200);

    /* A look inside a preset: by name only, then Adobe's own, then with its settings. */
    CHECK(preset("", "<crs:Look><rdf:Description crs:Name=\"Artistic 01\"/></crs:Look>") == LOOK_E_PROFILE);
    CHECK(preset("crs:Vibrance=\"+10\"", "<crs:Look><rdf:Description crs:Name=\"Artistic 01\"/></crs:Look>") == LOOK_OK);
    CHECK(xmp.look_missing == 1);
    CHECK(preset("", "<crs:Look><rdf:Description crs:Name=\"B&amp;W 11\"/></crs:Look>") == LOOK_OK);
    CHECK(xmp.look_missing == 1 && xmp.set[0].mono == 1.0f);     /* grey without its profile */
    CHECK(preset("crs:Vibrance=\"+10\"", "<crs:Look><rdf:Description crs:Name=\"Adobe Color\"/></crs:Look>") == LOOK_OK);
    CHECK(!xmp.look_missing);
    CHECK(preset("", "<crs:Look><rdf:Description crs:Name=\"Mine\"><crs:Parameters><rdf:Description "
                 "crs:Exposure2012=\"+1.00\"/></crs:Parameters></rdf:Description></crs:Look>") == LOOK_OK);
    NEAR(node(8, 8, 8)[0], 181, 2);

    /* A profile with a table, written as an attribute and as an element. */
    n = swap_table(rec, 9);
    i = sprintf(attrs, "crs:RGBTable=\"AB\" crs:Table_AB=\"");
    i += pack_table(rec, n, attrs + i);
    strcpy(attrs + i, "\" crs:HasSettings=\"True\"");
    CHECK(preset(attrs, "") == LOOK_OK);
    NEAR(node(16, 8, 2)[0], 32, 2);
    NEAR(node(16, 8, 2)[2], 255, 2);
    i = sprintf(attrs, "<crs:Table_AB>");
    i += pack_table(rec, n, attrs + i);
    strcpy(attrs + i, "</crs:Table_AB>");
    CHECK(preset("", attrs) == LOOK_OK);
    NEAR(node(16, 8, 2)[2], 255, 2);
    rec[0] = 2;                                     /* a kind that does not exist */
    i = sprintf(attrs, "crs:Table_AB=\"");
    i += pack_table(rec, n, attrs + i);
    strcpy(attrs + i, "\"");
    CHECK(preset(attrs, "") == LOOK_E_TABLE);
    attrs[200] ^= 1;
    CHECK(preset(attrs, "") == LOOK_E_TABLE);
}

/* Broken files must end in an answer, not in a crash. */
static void test_garbage(void)
{
    static char good[60000];
    uint32_t seed = 1;
    int len, i, k, p = 0;
    static uint8_t rec[20000];

    i = sprintf(attrs, "crs:Contrast2012=\"+20\" crs:RGBTable=\"AB\" crs:Table_AB=\"");
    i += pack_table(rec, swap_table(rec, 5), attrs + i);
    strcpy(attrs + i, "\"");
    CHECK(preset(attrs, "<crs:ToneCurvePV2012><rdf:Seq><rdf:li>0, 3</rdf:li><rdf:li>255, 250</rdf:li>"
                 "</rdf:Seq></crs:ToneCurvePV2012>") == LOOK_OK);
    len = (int)strlen(text);
    memcpy(good, text, (size_t)len);
    for (i = 0; i < 3000; i++)
    {
        memcpy(text, good, (size_t)len);
        for (k = 0; k < 1 + i % 4; k++)
        {
            seed = seed * 1103515245u + 12345u;
            p = (int)((seed >> 8) % (uint32_t)len);
            text[p] = (char)(seed >> 24);
        }
        if (look_xmp_read(open_mem(text, i % 5 ? len : p), &xmp) == LOOK_OK)
        {
            if (i % 50 == 0) CHECK(look_xmp_bake(&xmp, out, 0) == LOOK_OK);
            look_xmp_free(&xmp);
        }
    }
    len = cube_text(5, "TITLE \"a\"\nDOMAIN_MIN 0 0 0\n");
    memcpy(good, text, (size_t)len);
    for (i = 0; i < 3000; i++)
    {
        memcpy(text, good, (size_t)len);
        seed = seed * 1103515245u + 12345u;
        text[(seed >> 8) % (uint32_t)(i % 2 ? 60 : len)] = (char)(seed >> 24);
        cube(len, i & 1);
    }
}

int main(void)
{
    test_cube();
    test_xmp();
    test_looks();
    test_garbage();
    printf(fails ? "FAILED: %d\n" : "OK\n", fails);
    return fails != 0;
}
