#ifndef _crx_size_h_
#define _crx_size_h_

/** Fixed frame sizes for CRX (raw.crx_size). One choice sets width and height; the
 * Resolution, Max area and Aspect ratio settings are not used for CRX.
 *
 * No dependencies on ML: also compiled by tools/host_tests/test_crx_size.c.
 *
 * Widths of crops are multiples of 32 pixels (IBus address alignment at 14/12/10 bits, see crop_x).
 * Heights must be even. 6016x2517 (exactly 2.39:1) is not possible: Bayer rows come in
 * pairs, the encoder splits the frame into four planes of half height, and LibRaw rejects
 * four-plane CRX frames with an odd size. 2516 is one row less: 2.391:1.
 */

/* the config stores the position in this list: only add at the end */
#define CRX_SIZE_4K_FULL    5       /* not a crop: the whole sensor width, shrunk by the camera, see f4k.h */
#define CRX_SIZE_OPEN_GATE  8       /* needs the 6192x4120 readout of the ogate module */

static const struct { short w, h; } crx_sizes[] = {
    { 1920, 1080 },
    { 2560, 1440 },
    { 3520, 1980 },
    { 6016, 3400 },     /* everything the 1:1 readout offers; 1.769:1 */
    { 6016, 2516 },     /* 2.391:1 */
    { 4016, 2256 },     /* CRX_SIZE_4K_FULL */
    { 3840, 2560 },     /* 3:2, center crop of the stock 4K readout; the ogate module is not needed */
    { 3840, 2160 },     /* center crop, 1.6x */
    { 6016, 4000 },     /* CRX_SIZE_OPEN_GATE: the whole 3:2 sensor */
    { 5120, 2880 },     /* center crop, 1.2x */
    { 6016, 3172 },     /* 1.897:1 */
    { 4512, 3384 },     /* 4:3, for 2x and 1.33x anamorphic lenses */
    { 3392, 3392 },     /* 1:1 */
    { 4096, 2160 },     /* DCI 4K, center crop */
};

#define CRX_SIZE_COUNT  ((int) (sizeof(crx_sizes) / sizeof(crx_sizes[0])))
#define CRX_SIZE_CHOICES CHOICES("1920x1080", "2560x1440", "3520x1980", "6016x3400 16:9", "6016x2516 2.39:1", "4016x2256 full width", "3840x2560 3:2 crop", "3840x2160 crop", "6016x4000 Open Gate", \
    "5120x2880 crop", "6016x3172 1.90:1", "4512x3384 4:3", "3392x3392 1:1", "4096x2160 crop")

/* a value from a damaged config file, or from a later version: smallest size */
static int crx_size_valid(int index)
{
    return (index >= 0 && index < CRX_SIZE_COUNT) ? index : 0;
}

/* Frame to record in a readout that offers max_x * max_y pixels. squeeze: 2 for the 3x6
 * readout, where half the rows are recorded and the picture is stretched in post.
 * Returns 1 if the size fits. If not, x and y are the part that fits: good enough to set up
 * buffers while idle, but the clip must be refused, not recorded at another size. */
static int crx_size_fit(int index, int max_x, int max_y, float squeeze, int * x, int * y)
{
    index = crx_size_valid(index);

    int w = crx_sizes[index].w;
    int h = crx_sizes[index].h;
    if (squeeze > 1.0f) h = (int) (h / squeeze) & ~1;

    int fits = w <= max_x && h <= max_y;
    *x = (w < max_x ? w : max_x) & ~31;
    *y = (h < max_y ? h : max_y) & ~1;
    return fits;
}

#endif /* _crx_size_h_ */
