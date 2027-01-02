/* Host test: the camera's white balance in the metadata of every .CRM frame
 * (modules/raw_video/mlv_lite/crm_rec.c, crm/crm_writer.h).
 *
 *   gcc -O1 -Wall -Wno-unused-function -fsanitize=address,undefined -o /tmp/t tools/host_tests/test_crm_wb.c && /tmp/t
 *
 * Checked: the values are at the places where ColorData and ProcessingInfo have them, nothing else changes,
 * and unknown or impossible gains leave the frame as it was. */
#define _FILE_OFFSET_BITS 64
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define CRM_HOST_TEST
#define CRM_DATA_DIR "modules/raw_video/mlv_lite/crm/"
#define CRM_BARRIER()
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define ABS(a) ((a) > 0 ? (a) : -(a))
#define COUNT(x) ((int)(sizeof(x) / sizeof((x)[0])))
#define COERCE(x,lo,hi) MAX(MIN(x, hi), lo)
static int FIO_WriteFile(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f); }
static int FIO_ReadFile(FILE *f, void *p, size_t n) { return fread(p, 1, n, f); }
static int64_t FIO_SeekSkipFile(FILE *f, int64_t pos, int whence) { return fseeko(f, pos, whence) ? -1 : ftello(f); }
#include "../../modules/raw_video/mlv_lite/crm_rec.c"


static uint8_t before[CRM_FRAME_CRX];
static const uint8_t *now;

static int u16(int at) { return now[at] | now[at + 1] << 8; }

static int color_data_at(void)
{
    /* version 33 and the gains of the template, once in a frame */
    static const uint8_t gains[10] = { 0x80, 0x06, 0, 4, 0, 4, 0x99, 0x07, 0x0C, 0x10 };
    for (int i = 0; i + 10 < CRM_FRAME_CRX; i++)
        if (!memcmp(crm_ctmd + i, gains, 10)) return 8 + i;
    return -1;
}

static int changed(void)
{
    int n = 0;
    for (int i = 0; i < CRM_FRAME_CRX; i++) n += now[i] != before[i];
    return n;
}

int main(void)
{
    static uint64_t mem[CRM_REC_MEM / 8];
    struct crm_rec_info info = { .width = 6016, .height = 3400, .fps_x1000 = 25000, .expo = { 100, 20000, 280 } };
    struct crm_wb wb = { 0, 0, 0 };
    const int at = color_data_at();
    assert(at > 0);

    /* unknown: the template stays */
    assert(!crm_rec_init(mem, &info));
    now = crm_rec_prefix(0, &info.expo, &wb);
    assert(u16(at) == 1664 && u16(at + 6) == 1945 && u16(at + 8) == 4108);
    memcpy(before, now, sizeof(before));

    /* Kelvin set in the camera */
    wb = (struct crm_wb) { 2028, 1489, 5600 };
    now = crm_rec_prefix(0, &info.expo, &wb);
    assert(u16(at) == 2028 && u16(at + 2) == 1024 && u16(at + 4) == 1024 && u16(at + 6) == 1489 && u16(at + 8) == 5600);
    assert(changed() > 0 && changed() <= 10);       /* the five values, and ProcessingInfo has 5600 already */
    for (int i = 0; i < CRM_FRAME_CRX; i++) assert(now[i] == before[i] || (i >= at && i < at + 10));

    /* impossible gains: the last ones stay */
    memcpy(before, now, sizeof(before));
    wb = (struct crm_wb) { 100, 1489, 0 };
    now = crm_rec_prefix(0, &info.expo, &wb);
    assert(changed() == 0);

    /* the temperature follows the gains, and is that of the presets */
    assert(kelvin_of_gains(1664, 1945) == 4108 && kelvin_of_gains(1879, 1608) == 5200);
    assert(kelvin_of_gains(300, 4000) == 2479 && kelvin_of_gains(4000, 300) == 7000);
    for (int r = 900, last = 0; r < 2400; r += 10)
    {
        int k = kelvin_of_gains(r, 1800);
        assert(k >= last);
        last = k;
    }
    wb = (struct crm_wb) { 1664, 1945, 0 };
    now = crm_rec_prefix(0, &info.expo, &wb);
    assert(u16(at + 8) == 4108);
    int processing = 0;
    for (int i = 0; i < CRM_FRAME_CRX; i++) processing += now[i] != before[i] && (i < at || i >= at + 10);
    assert(processing == 2);                        /* 5600 -> 4108 in ProcessingInfo */

    /* known from the start: also in the makernote of the file header */
    info.wb = (struct crm_wb) { 2171, 1382, 0 };
    assert(!crm_rec_init(mem, &info));
    now = crm_rec_prefix(0, &info.expo, &info.wb);
    assert(u16(at) == 2171 && u16(at + 8) == 7000 && shot.kelvin == 7000);
    puts("white balance OK");
    return 0;
}
