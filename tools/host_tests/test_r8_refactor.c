/* Host unit tests for R8 1.5.0 refactor fixes (compiled with ASan + UBSan). */
#define R8_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../modules/r8_common/r8_strbuf.h"
#include "../../modules/r8_common/r8_fio.h"
#include "../../modules/fspost/se/se.h"
#include "../../modules/fspost/se/look.h"
#include "../../modules/fspost/se/jpeg_enc.h"
#include "../../modules/fspost/se/jpeg_dec.h"

static int test_r8_tail_round(int v)
{
    int neg = (v < 0);
    int av = neg ? -v : v;
    int q = av / 2;
    int r = av & 1;
    if (r != 0 && (q & 1)) q++;
    return neg ? -q : q;
}

static void test_strbuf(void)
{
    char small[16];
    struct r8_strbuf sb;
    r8_sb_init(&sb, small, (int)sizeof(small));
    r8_sb_printf(&sb, "hello ");
    assert(sb.len == 6 && !sb.truncated);
    r8_sb_printf(&sb, "world 1234567890abcdef");
    assert(sb.truncated == 1);
    assert(sb.len < (int)sizeof(small));
    assert(strstr(sb.buf, "[TRUNC]") != NULL);
    r8_sb_printf(&sb, "more");
    assert(strlen(sb.buf) == (size_t)sb.len);

    char tiny1[1] = { 'X' };
    r8_sb_init(&sb, tiny1, 1);
    r8_sb_printf(&sb, "abc");
    assert(tiny1[0] == '\0');
    assert(r8_safe_snprintf(tiny1, 1, "abc") == 0 && tiny1[0] == '\0');
    assert(r8_safe_snprintf(tiny1, 0, "abc") == 0);
    printf("[PASS] test_strbuf\n");
}

static void test_fio_helpers(void)
{
    assert(r8_has_ext_ci("IMG_1234.JPG", ".jpg") == 1);
    assert(r8_has_ext_ci("_MG_0042.jpg", ".JPG") == 1);
    assert(r8_has_ext_ci("MVI_0007.MP4", ".mp4") == 1);
    assert(r8_has_ext_ci("IMG_1234.CR3", ".JPG") == 0);
    assert(r8_dcf_number("IMG_0001.JPG") == 1);
    assert(r8_dcf_number("_MG_9999.JPG") == 9999);
    assert(r8_dcf_number("MVI_0042.MP4") == 42);
    assert(r8_dcf_number("NOTDCF.JPG") == -1);
    printf("[PASS] test_fio_helpers\n");
}

static void test_tail_round(void)
{
    assert(test_r8_tail_round(0) == 0);
    assert(test_r8_tail_round(1) == 0);
    assert(test_r8_tail_round(-1) == 0);
    assert(test_r8_tail_round(2) == 1);
    assert(test_r8_tail_round(-2) == -1);
    assert(test_r8_tail_round(3) == 2);
    assert(test_r8_tail_round(-3) == -2);
    assert(test_r8_tail_round(5) == 2);
    assert(test_r8_tail_round(-5) == -2);
    assert(test_r8_tail_round(7) == 4);
    assert(test_r8_tail_round(-7) == -4);
    printf("[PASS] test_tail_round\n");
}

struct mem_sink { uint8_t *buf; size_t cap; size_t len; };

static int sink_write(void *ctx, const uint8_t *data, size_t n)
{
    struct mem_sink *s = (struct mem_sink *)ctx;
    if (s->len + n > s->cap) return -1;
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    return 0;
}

static int dec_sink(void *ctx, const uint8_t *rgb, int nrows, int width)
{
    (void)ctx; (void)rgb; (void)nrows; (void)width;
    return SE_OK;
}

static void test_jpeg_q98_roundtrip(void)
{
    enum { W = 16, H = 16 };
    uint8_t img[W * H * 3];
    for (int y = 0; y < H; y++)
    {
        for (int x = 0; x < W; x++)
        {
            uint8_t v = (((x / 8) ^ (y / 8)) & 1) ? 255 : 0;
            img[(y * W + x) * 3 + 0] = v;
            img[(y * W + x) * 3 + 1] = v;
            img[(y * W + x) * 3 + 2] = v;
        }
    }
    uint8_t arena_mem[128 * 1024];
    se_arena a;
    se_arena_init(&a, arena_mem, sizeof(arena_mem));

    uint8_t jpg[16384];
    struct mem_sink sk = { jpg, sizeof(jpg), 0 };
    se_jpeg *j = (se_jpeg *)calloc(1, sizeof(se_jpeg));
    uint8_t strip[SE_JPEG_MCU_ROWS * W * 3];
    assert(j != NULL);
    assert(se_jpeg_begin(j, W, H, 98, strip, NULL, sink_write, &sk) == SE_OK);
    assert(se_jpeg_write_rows(j, img, H) == SE_OK);
    assert(se_jpeg_end(j) == SE_OK);
    free(j);
    assert(sk.len > 100);

    se_jdec_info info;
    assert(se_jpeg_decode(jpg, sk.len, &a, dec_sink, NULL, &info) == SE_OK);
    assert(info.width == W && info.height == H);
    printf("[PASS] test_jpeg_q98_roundtrip (bytes=%zu)\n", sk.len);
}

static int emit_copy(void *ctx, const uint8_t *rgb, int nrows)
{
    memcpy(ctx, rgb, (size_t)nrows * 3);
    return SE_OK;
}

static void test_fx_blue_and_fade_init(void)
{
    uint8_t arena_mem[64 * 1024];
    se_arena a;
    se_arena_init(&a, arena_mem, sizeof(arena_mem));

    se_look lk;
    memset(&lk, 0, sizeof(lk));
    lk.strength = 100;
    lk.sat = 256;
    lk.fx_blue = 256;
    for (int i = 0; i < 256; i++)
    {
        lk.map[0][i] = lk.map[1][i] = lk.map[2][i] = (uint8_t)i;
        lk.luma_map[i] = 256;
    }
    se_look_run *run = NULL;
    assert(se_look_begin(&run, &lk, 1, &a) == SE_OK);

    uint8_t blue_in[3] = { 20, 40, 220 }, blue_out[3] = { 0 };
    uint8_t orange_in[3] = { 220, 130, 20 }, orange_out[3] = { 0 };
    assert(se_look_rows(run, blue_in, 1, emit_copy, blue_out) == SE_OK);
    se_look_run *run2 = NULL;
    se_arena_init(&a, arena_mem, sizeof(arena_mem));
    assert(se_look_begin(&run2, &lk, 1, &a) == SE_OK);
    assert(se_look_rows(run2, orange_in, 1, emit_copy, orange_out) == SE_OK);

    int b_delta = abs((int)blue_out[2] - 220) + abs((int)blue_out[0] - 20);
    int o_delta = abs((int)orange_out[0] - 220) + abs((int)orange_out[2] - 20);
    assert(b_delta > 0);
    assert(o_delta == 0);

    se_yuvtbl yt;
    se_look_bake_yuv(&lk, &yt);
    assert(yt.strength == 100);
    printf("[PASS] test_fx_blue_and_fade_init (blue_delta=%d orange_delta=%d)\n", b_delta, o_delta);
}

int main(void)
{
    test_strbuf();
    test_fio_helpers();
    test_tail_round();
    test_jpeg_q98_roundtrip();
    test_fx_blue_and_fade_init();
    printf("ALL test_r8_refactor checks PASSED!\n");
    return 0;
}
