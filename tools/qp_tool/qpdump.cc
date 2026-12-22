/* qpdump IN.hevc OUT.bin [YUVOUT]
 * qpdump --raw W H BYTES_PER_SAMPLE OUT.bin < luma     (any codec, no QP)
 *
 * Decodes an Annex-B HEVC file with libde265 and writes, per picture in output
 * order:
 *   int32 width, height, ctb size (0 in --raw mode), poc
 *   double motion: mean |difference| to the previous picture on a 1/4 grid (-1 for the first)
 *   double[height] detail:   mean |2p[x] - p[x-1] - p[x+1]| of each row
 *   double[height] row step: mean |p[y][x] - p[y-1][x]|
 *   int8[h/8][w/8] QP_Y, int32[ctbH][ctbW] CABAC bytes per CTU   (not in --raw)
 * YUVOUT, if given, gets the raw luma for a comparison with ffmpeg.
 * Single threaded on purpose: the byte hook is a global. */
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>
#include "libde265/de265.h"
#include "libde265/image.h"

extern void (*qp_tool_ctu_hook)(const de265_image*, int, int, int);
static std::map<const de265_image*, std::vector<int32_t>> bytes_;

static void hook(const de265_image* img, int x, int y, int n)
{
    const seq_parameter_set& s = img->get_sps();
    auto& v = bytes_[img];
    if (x == 0 && y == 0) v.clear();
    v.resize(s.PicWidthInCtbsY * s.PicHeightInCtbsY, 0);
    v[y * s.PicWidthInCtbsY + x] = n;
}

template <class T> static void stats(const uint8_t* base, size_t stride, int w, int h, FILE* o)
{
    static std::vector<uint16_t> prev;
    std::vector<uint16_t> cur;
    std::vector<double> det(h), step(h);
    const T* up = 0;
    for (int y = 0; y < h; y++) {
        const T* p = (const T*)(base + y * stride);
        int64_t d = 0, s = 0;
        for (int x = 1; x < w - 1; x++) d += abs(2 * p[x] - p[x - 1] - p[x + 1]);
        if (up) for (int x = 0; x < w; x++) s += abs(p[x] - up[x]);
        det[y] = (double)d / (w - 2); step[y] = (double)s / w;
        if (y % 4 == 0) for (int x = 0; x < w; x += 4) cur.push_back(p[x]);
        up = p;
    }
    double mo = -1;
    if (prev.size() == cur.size()) {
        int64_t m = 0;
        for (size_t i = 0; i < cur.size(); i++) m += abs(cur[i] - prev[i]);
        mo = (double)m / cur.size();
    }
    prev.swap(cur);
    fwrite(&mo, 8, 1, o); fwrite(det.data(), 8, h, o); fwrite(step.data(), 8, h, o);
}

static void emit(const de265_image* img, FILE* o, FILE* yuv)
{
    const seq_parameter_set& s = img->get_sps();
    int w = img->get_width(), h = img->get_height();
    int nx = w / 8, ny = h / 8, st, bpp = (de265_get_bits_per_pixel(img, 0) + 7) / 8;
    const uint8_t* p = de265_get_image_plane(img, 0, &st);
    int32_t hd[4] = { w, h, s.CtbSizeY, img->PicOrderCntVal };
    fwrite(hd, 4, 4, o);
    if (bpp == 1) stats<uint8_t>(p, st, w, h, o); else stats<uint16_t>(p, st, w, h, o);
    std::vector<int8_t> q(nx * ny);
    for (int y = 0; y < ny; y++)
        for (int x = 0; x < nx; x++) q[y * nx + x] = (int8_t)img->get_QPY(x * 8, y * 8);
    fwrite(q.data(), 1, q.size(), o);
    auto& v = bytes_[img];
    v.resize(s.PicWidthInCtbsY * s.PicHeightInCtbsY, 0);
    fwrite(v.data(), 4, v.size(), o);
    if (yuv) {
        for (int y = 0; y < h; y++) fwrite(p + (size_t)y * st, bpp, w, yuv);
    }
}

static int raw(int w, int h, int bpp, const char* out)
{
    FILE* o = fopen(out, "wb"); if (!o || w < 8 || h < 8 || w > 16384 || h > 16384 || bpp < 1 || bpp > 2) return 2;
    std::vector<uint8_t> b((size_t)w * h * bpp);
    int n = 0;
    for (; fread(b.data(), 1, b.size(), stdin) == b.size(); n++) {
        int32_t hd[4] = { w, h, 0, n };
        fwrite(hd, 4, 4, o);
        if (bpp == 1) stats<uint8_t>(b.data(), w, w, h, o); else stats<uint16_t>(b.data(), (size_t)w * 2, w, h, o);
    }
    fclose(o); return !n;
}

int main(int c, char** a)
{
    if (c == 6 && !strcmp(a[1], "--raw")) return raw(atoi(a[2]), atoi(a[3]), atoi(a[4]), a[5]);
    if (c < 3) { fprintf(stderr, "qpdump IN.hevc OUT.bin [YUV]\n"); return 2; }
    FILE* f = fopen(a[1], "rb"); FILE* o = fopen(a[2], "wb");
    FILE* yuv = c > 3 ? fopen(a[3], "wb") : 0;
    if (!f || !o) { perror("open"); return 2; }
    qp_tool_ctu_hook = hook;
    de265_decoder_context* d = de265_new_decoder();
    static uint8_t buf[1 << 20];
    int more = 1, n = 0, bad = 0; bool eof = false;
    de265_error e;
    while (more) {
        more = 0;
        e = de265_decode(d, &more);
        if (e == DE265_ERROR_WAITING_FOR_INPUT_DATA) {
            if (eof) break;
            size_t k = fread(buf, 1, sizeof buf, f);
            if (k) de265_push_data(d, buf, (int)k, 0, 0);
            else { de265_flush_data(d); eof = true; }
            more = 1;
        } else if (e != DE265_OK) { fprintf(stderr, "decode: %s\n", de265_get_error_text(e)); bad = 1; break; }
        while (const de265_image* i = de265_get_next_picture(d)) { emit(i, o, yuv); n++; }
        while ((e = de265_get_warning(d)) != DE265_OK) { fprintf(stderr, "warning: %s\n", de265_get_error_text(e)); bad = 1; }
    }
    fclose(o); if (yuv) fclose(yuv);
    fprintf(stderr, "%d pictures\n", n);
    return bad || !n;
}
