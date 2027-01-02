#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../qr_luma.h"
#include "../qr_offset.h"
#include "../qr_time.h"
#include "../quirc/quirc.h"

static int checks;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
    checks++; \
} while (0)

#define NELEM(a) ((int) (sizeof(a) / sizeof((a)[0])))

static void check_bytes(const uint8_t *data, size_t len, uint8_t value)
{
    for (size_t i = 0; i < len; i++)
        CHECK(data[i] == value);
}

static int is_leap_test(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int days_in_month_test(int year, int month)
{
    static const int days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    return days[month - 1] + (month == 2 && is_leap_test(year));
}

static void set_qr_time(struct qr_time *t, int year, int month, int day,
                        int hour, int minute, int second, int ms)
{
    memset(t, 0, sizeof(*t));
    t->year = year;
    t->month = month;
    t->day = day;
    t->hour = hour;
    t->minute = minute;
    t->second = second;
    t->ms = ms;
    t->has_time = 1;
}

static void expect_time(const struct qr_time *t, int year, int month, int day,
                        int hour, int minute, int second, int ms)
{
    CHECK(t->year == year);
    CHECK(t->month == month);
    CHECK(t->day == day);
    CHECK(t->hour == hour);
    CHECK(t->minute == minute);
    CHECK(t->second == second);
    CHECK(t->ms == ms);
    CHECK(t->has_time == 1);
}

static void expect_zero_time(const struct qr_time *t)
{
    CHECK(t->year == 0);
    CHECK(t->month == 0);
    CHECK(t->day == 0);
    CHECK(t->hour == 0);
    CHECK(t->minute == 0);
    CHECK(t->second == 0);
    CHECK(t->ms == 0);
    CHECK(t->has_time == 0);
    CHECK(t->has_tz == 0);
    CHECK(t->tz_minutes == 0);
    CHECK(t->has_dst == 0);
    CHECK(t->dst == 0);
}

static struct qr_time parse_ok(const char *text)
{
    struct qr_time t;
    memset(&t, 0xA5, sizeof(t));
    CHECK(qr_time_parse(text, (int) strlen(text), &t) == 1);
    CHECK(t.has_time == 1);
    return t;
}

static void parse_bad(const char *text)
{
    struct qr_time t;
    memset(&t, 0xA5, sizeof(t));
    CHECK(qr_time_parse(text, (int) strlen(text), &t) == 0);
    expect_zero_time(&t);
}

static struct qr_time parse_exact_alloc(const char *text, int expect)
{
    size_t len = strlen(text);
    char *copy = malloc(len ? len : 1);
    CHECK(copy != NULL);
    if (len)
        memcpy(copy, text, len);
    struct qr_time t;
    memset(&t, 0xA5, sizeof(t));
    CHECK(qr_time_parse(copy, (int) len, &t) == expect);
    free(copy);
    return t;
}

static void expect_meta(const char *text, int has_tz, int tz,
                        int has_dst, int dst)
{
    struct qr_time t = parse_ok(text);
    CHECK(t.has_tz == has_tz);
    CHECK(t.tz_minutes == tz);
    CHECK(t.has_dst == has_dst);
    CHECK(t.dst == dst);
}

static void test_time_parse(void)
{
    struct qr_time t = parse_ok("oT241208174033.556");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    CHECK(t.has_tz == 0 && t.tz_minutes == 0);
    CHECK(t.has_dst == 0 && t.dst == 0);

    t = parse_ok("oT000229000000");
    expect_time(&t, 2000, 2, 29, 0, 0, 0, 0);
    t = parse_ok("oT240229235959.999");
    expect_time(&t, 2024, 2, 29, 23, 59, 59, 999);
    t = parse_ok("oT991231235959");
    expect_time(&t, 2099, 12, 31, 23, 59, 59, 0);
    t = parse_ok("oT251231235959.001");
    expect_time(&t, 2025, 12, 31, 23, 59, 59, 1);

    t = parse_ok("oT241208174033");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 0);
    t = parse_ok("oT241208174033.5");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 500);
    t = parse_ok("oT241208174033.05");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 50);
    t = parse_ok("oT241208174033.005");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 5);
    t = parse_ok("oT241208174033.55");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 550);
    t = parse_ok("oT241208174033.556789");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    t = parse_ok("oT241208174033.123456789");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 123);
    t = parse_ok("oT241208174033.9");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 900);

    static const char *const bad[] = {
        "",
        "oT24120817403",
        "oT2412081740x3",
        "oT241208174033.",
        "oT241208174033.x",
        "oT241302000000",
        "oT241300000000",
        "oT240431000000",
        "oT250229000000",
        "oT250230000000",
        "oT251231240000",
        "oT251231236000",
        "oT251231235960",
        "oT251200000000"
    };
    for (int i = 0; i < NELEM(bad); i++)
        parse_bad(bad[i]);

    t = parse_ok("oT250229120000.123oT241208174033.556");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    t = parse_ok("oT241208174033.556oT251231120000.000");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    t = parse_ok("oT241208174033.oT251231120000.000");
    expect_time(&t, 2025, 12, 31, 12, 0, 0, 0);
    t = parse_ok("prefixoT241208174033.556suffix");
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);

    memset(&t, 0xA5, sizeof(t));
    CHECK(qr_time_parse("oT241208174033", 0, &t) == 0);
    expect_zero_time(&t);
    memset(&t, 0xA5, sizeof(t));
    CHECK(qr_time_parse(NULL, 20, &t) == 0);
    expect_zero_time(&t);
    CHECK(qr_time_parse("oT241208174033", 14, NULL) == 0);

    t = parse_ok("mVr4oTD0oTZ-480oT251231120000.000!S");
    expect_time(&t, 2025, 12, 31, 12, 0, 0, 0);
    CHECK(t.has_tz == 1 && t.tz_minutes == -480);
    CHECK(t.has_dst == 1 && t.dst == 0);

    expect_meta("oT241208174033oTZ-7", 1, -420, 0, 0);
    expect_meta("oT241208174033oTZ5", 1, 300, 0, 0);
    expect_meta("oT241208174033oTZ-420", 1, -420, 0, 0);
    expect_meta("oT241208174033oTZ420", 1, 420, 0, 0);
    expect_meta("oT241208174033oTZ14", 1, 840, 0, 0);
    expect_meta("oT241208174033oTZ-14", 1, -840, 0, 0);
    expect_meta("oT241208174033oTZ15", 1, 15, 0, 0);
    expect_meta("oT241208174033oTZ-15", 1, -15, 0, 0);
    expect_meta("oT241208174033oTZ0", 1, 0, 0, 0);
    expect_meta("oT241208174033oTD1", 0, 0, 1, 1);
    expect_meta("oT241208174033oTD0", 0, 0, 1, 0);
    expect_meta("oTD1oTZ90oT241208174033", 1, 90, 1, 1);
    expect_meta("oT241208174033oTZ-480oTD1", 1, -480, 1, 1);
    expect_meta("oT241208174033oTZ-oT241208174033", 0, 0, 0, 0);
    expect_meta("oT241208174033oTD2", 0, 0, 0, 0);

    t = parse_exact_alloc("oT241208174033.556", 1);
    expect_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    t = parse_exact_alloc("oT251231235959", 1);
    expect_time(&t, 2025, 12, 31, 23, 59, 59, 0);
    t = parse_exact_alloc("oT24120817403", 0);
    expect_zero_time(&t);
    t = parse_exact_alloc("oTZ-480", 0);
    expect_zero_time(&t);
    t = parse_exact_alloc("oTZ", 0);
    expect_zero_time(&t);
    t = parse_exact_alloc("oTD", 0);
    expect_zero_time(&t);
}

static void test_time_convert(void)
{
    struct qr_time t, out;
    set_qr_time(&t, 2000, 1, 1, 0, 0, 0, 0);
    CHECK(qr_time_to_ms(&t) == 0);
    set_qr_time(&t, 2000, 1, 2, 0, 0, 0, 0);
    CHECK(qr_time_to_ms(&t) == 86400000LL);
    set_qr_time(&t, 2000, 2, 29, 0, 0, 0, 0);
    CHECK(qr_time_to_ms(&t) == 59LL * 86400000LL);
    set_qr_time(&t, 2000, 3, 1, 0, 0, 0, 0);
    CHECK(qr_time_to_ms(&t) == 60LL * 86400000LL);
    set_qr_time(&t, 2001, 1, 1, 0, 0, 0, 0);
    CHECK(qr_time_to_ms(&t) == 366LL * 86400000LL);

    set_qr_time(&t, 2024, 12, 8, 17, 40, 33, 556);
    int64_t sample_ms = qr_time_to_ms(&t);
    t.has_tz = 1;
    t.tz_minutes = -480;
    t.has_dst = 1;
    t.dst = 1;
    CHECK(qr_time_to_ms(&t) == sample_ms);

    memset(&out, 0xA5, sizeof(out));
    qr_time_from_ms(0, &out);
    expect_time(&out, 2000, 1, 1, 0, 0, 0, 0);
    CHECK(out.has_tz == 0 && out.tz_minutes == 0);
    CHECK(out.has_dst == 0 && out.dst == 0);

    qr_time_from_ms(3155759999999LL, &out);
    expect_time(&out, 2099, 12, 31, 23, 59, 59, 999);
    set_qr_time(&t, 2099, 12, 31, 23, 59, 59, 999);
    CHECK(qr_time_to_ms(&t) == 3155759999999LL);
    qr_time_from_ms(0, NULL);

    int total_days = 0;
    for (int year = 2000; year <= 2099; year++) {
        for (int month = 1; month <= 12; month++) {
            int days = days_in_month_test(year, month);
            for (int day = 1; day <= days; day++) {
                int hour = (year + month + day) % 24;
                int minute = (day * 11 + month * 5 + year) % 60;
                int second = (year * 3 + month * 7 + day * 13) % 60;
                int ms = (year * 17 + month * 19 + day * 23) % 1000;
                set_qr_time(&t, year, month, day, hour, minute, second, ms);
                int64_t got = qr_time_to_ms(&t);
                int64_t wanted = (int64_t) total_days * 86400000LL +
                                 (((int64_t) hour * 60 + minute) * 60 + second) *
                                     1000 + ms;
                CHECK(got == wanted);
                memset(&out, 0xA5, sizeof(out));
                qr_time_from_ms(got, &out);
                expect_time(&out, year, month, day, hour, minute, second, ms);
                CHECK(out.has_tz == 0 && out.tz_minutes == 0);
                CHECK(out.has_dst == 0 && out.dst == 0);
                total_days++;
            }
        }
    }
    CHECK(total_days == 36525);
}

static void set_sample14(uint8_t *row, int x, int value)
{
    size_t bit = (size_t) x * 14u;
    for (int k = 0; k < 14; k++) {
        size_t pos = bit + (size_t) k;
        uint8_t mask = (uint8_t) (1u << (pos & 7u));
        if (((uint32_t) value >> k) & 1u)
            row[pos >> 3] |= mask;
        else
            row[pos >> 3] &= (uint8_t) ~mask;
    }
}

static int expected_map(int value, int black, int white)
{
    if (value <= black)
        return 0;
    if (value >= white)
        return 255;
    return (int) (((uint32_t) (value - black) * 255u) /
                  (uint32_t) (white - black));
}

static int column_gray(int k)
{
    if (k == 0)
        return 1000;
    if (k == 36)
        return 13000;
    return 2000 + (k * 317) % 10000;
}

static void run_column_case(int x0)
{
    int pitch = 56, dst_w = 8, dst_h = 5, w = x0 + 38;
    uint8_t *raw = calloc((size_t) pitch * dst_h, 1);
    CHECK(raw != NULL);
    for (int j = 0; j < dst_h; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < dst_w; i++) {
            int value = column_gray(j * dst_w + i);
            int x = ((x0 + i * 4) | 1);
            set_sample14(row, x, value);
            set_sample14(row, x - 1, value < 8000 ? 15000 : 500);
            if (x + 2 <= 31)
                set_sample14(row, x + 2, value < 8000 ? 15000 : 500);
        }
    }
    uint8_t dst[40];
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, x0, w, 4, dst, dst_w, dst_h) == 1);
    for (int k = 0; k < 40; k++)
        CHECK(dst[k] == expected_map(column_gray(k), 1000, 13000));
    free(raw);
}

static void test_luma_columns_and_rows(void)
{
    run_column_case(2);
    run_column_case(3);
    run_column_case(0);
}

static void test_luma_histogram_sampling(void)
{
    int pitch = 28;
    uint8_t *raw = calloc((size_t) pitch * 4, 1);
    CHECK(raw != NULL);
    int values[32];
    for (int k = 0; k < 32; k++)
        values[k] = 7000;
    values[0] = 3000;
    values[1] = 100;
    values[2] = 15000;
    values[3] = 12000;
    values[8] = 9000;
    values[12] = 8000;
    values[16] = 5000;
    values[20] = 4000;
    values[24] = 6000;
    values[28] = 11000;

    for (int j = 0; j < 4; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < 8; i++) {
            int x = (i * 2) | 1;
            set_sample14(row, x, values[j * 8 + i]);
        }
    }

    uint8_t dst[32];
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 16, 2, dst, 8, 4) == 1);
    for (int k = 0; k < 32; k++)
        CHECK(dst[k] == expected_map(values[k], 3000, 11000));
    free(raw);
}

static void test_luma_percentiles(void)
{
    enum { SIDE = 40, WIDTH = 80, SAMPLE_COUNT = SIDE * SIDE / 4 };
    int pitch = WIDTH * 14 / 8;
    uint8_t *raw = calloc((size_t) pitch * SIDE, 1);
    CHECK(raw != NULL);

    int samples[SAMPLE_COUNT];
    for (int s = 0; s < SAMPLE_COUNT; s++) {
        if (s < 3)
            samples[s] = 1000;
        else if (s >= SAMPLE_COUNT - 3)
            samples[s] = 15000;
        else
            samples[s] = 7000 + (s - 3) * 4000 / (SAMPLE_COUNT - 6);
    }
    int black = samples[3];
    int white = samples[SAMPLE_COUNT - 5];
    CHECK(black == 7000);
    CHECK(white > 10900 && white < 11000);

    for (int j = 0; j < SIDE; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < SIDE; i++) {
            int k = j * SIDE + i;
            int value = (k & 3) == 0 ? samples[k >> 2] : 9000;
            set_sample14(row, (i * 2) | 1, value);
        }
    }

    uint8_t dst[SIDE * SIDE];
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, WIDTH, 2, dst, SIDE, SIDE) == 1);
    for (int k = 0; k < SIDE * SIDE; k++) {
        int value = (k & 3) == 0 ? samples[k >> 2] : 9000;
        CHECK(dst[k] == expected_map(value, black, white));
    }
    CHECK(dst[0] == 0);
    CHECK(dst[1596] == 255);
    CHECK(dst[1] == expected_map(9000, black, white));
    free(raw);
}

static void test_luma_flat_and_threshold(void)
{
    int pitch = 14;
    uint8_t *raw = calloc((size_t) pitch * 4, 1);
    CHECK(raw != NULL);
    uint8_t dst[16];

    int values[16];
    for (int k = 0; k < 16; k++)
        values[k] = 7990 + (k / 4) * 10;
    for (int j = 0; j < 4; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < 4; i++)
            set_sample14(row, (i * 2) | 1, values[j * 4 + i]);
    }
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 8, 2, dst, 4, 4) == 0);
    check_bytes(dst, sizeof(dst), 0xA5);

    for (int k = 0; k < 16; k++)
        values[k] = 8000;
    for (int j = 0; j < 4; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < 4; i++)
            set_sample14(row, (i * 2) | 1, values[j * 4 + i]);
    }
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 8, 2, dst, 4, 4) == 0);
    check_bytes(dst, sizeof(dst), 0xA5);

    static const int edge[16] = {
        7000, 7048, 7032, 7056,
        7016, 7048, 7032, 7056,
        7032, 7048, 7032, 7056,
        7064, 7048, 7032, 7056
    };
    for (int j = 0; j < 4; j++) {
        uint8_t *row = raw + (size_t) j * pitch;
        for (int i = 0; i < 4; i++)
            set_sample14(row, (i * 2) | 1, edge[j * 4 + i]);
    }
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 8, 2, dst, 4, 4) == 1);
    for (int k = 0; k < 16; k++)
        CHECK(dst[k] == expected_map(edge[k], 7000, 7064));
    CHECK(dst[0] == 0);
    CHECK(dst[4] == 63);
    CHECK(dst[8] == 127);
    CHECK(dst[12] == 255);
    free(raw);
}

static void expect_luma_reject(const uint8_t *raw, int pitch, int x0, int w,
                               int step, int dst_w, int dst_h)
{
    uint8_t dst[32];
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, x0, w, step, dst, dst_w, dst_h) == 0);
    check_bytes(dst, sizeof(dst), 0xA5);
}

static void test_luma_validation(void)
{
    int pitch = 21, dst_w = 6, dst_h = 2;
    uint8_t *raw = calloc((size_t) pitch * dst_h, 1);
    CHECK(raw != NULL);
    for (int k = 0; k < 12; k++) {
        int value = k == 0 ? 7000 : (k == 8 ? 13000 : 9000);
        int j = k / dst_w, i = k % dst_w;
        set_sample14(raw + (size_t) j * pitch, (i * 2) | 1, value);
    }
    uint8_t dst[12];
    memset(dst, 0xA5, sizeof(dst));
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 12, 2, dst, dst_w, dst_h) == 1);
    CHECK(dst[0] == 0);
    CHECK(dst[4] == 85);
    CHECK(dst[8] == 255);

    expect_luma_reject(raw, pitch, 0, 12, 0, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 1, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 3, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, -2, dst_w, dst_h);
    expect_luma_reject(raw, 0, 0, 12, 2, dst_w, dst_h);
    expect_luma_reject(raw, -4, 0, 12, 2, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 0, 2, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, -3, 2, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 2, 0, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 2, -1, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 2, dst_w, 0);
    expect_luma_reject(raw, pitch, 0, 12, 2, dst_w, -2);
    expect_luma_reject(raw, pitch, -1, 12, 2, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 11, 2, dst_w, dst_h);
    expect_luma_reject(raw, 20, 0, 12, 2, dst_w, dst_h);
    expect_luma_reject(NULL, pitch, 0, 12, 2, dst_w, dst_h);
    expect_luma_reject(raw, pitch, 0, 12, 2, INT_MAX, 1);
    expect_luma_reject(raw, 16, INT_MAX - 2, 4, 2, 3, 1);

    CHECK(qr_luma_from_raw14le(raw, pitch, 0, 12, 2, NULL, 6, 2) == 0);
    free(raw);
}

static void test_offset(void)
{
    struct qr_offset offset;
    qr_offset_reset(&offset);
    static const int lags[5] = { 55, 20, 40, 10, 60 };
    int64_t start = 100000;
    for (int i = 0; i < QR_SAMPLES_NEEDED; i++) {
        int64_t code = start + i * 100;
        enum qr_offset_state state = qr_offset_add(&offset, code, code + lags[i]);
        if (i + 1 < QR_SAMPLES_NEEDED)
            CHECK(state == QR_OFFSET_MORE);
        else
            CHECK(state == QR_OFFSET_READY);
    }
    CHECK(offset.n == QR_SAMPLES_NEEDED);
    CHECK(offset.max_ms == -10);
    CHECK(offset.min_ms == -60);
    CHECK(offset.first_code_ms == start);
    CHECK(offset.last_code_ms == start + 400);
    CHECK(offset.first_cam_ms == start + lags[0]);

    qr_offset_reset(&offset);
    CHECK(qr_offset_add(&offset, 50000, 1000) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 50000, 2500) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 50000, 2501) == QR_OFFSET_STILL);
    CHECK(offset.n == 1);

    qr_offset_reset(&offset);
    CHECK(qr_offset_add(&offset, 100000, 10000) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 100100, 10100) == QR_OFFSET_MORE);
    CHECK(offset.n == 2);
    CHECK(qr_offset_add(&offset, 102100, 10200) == QR_OFFSET_MORE);
    CHECK(offset.n == 1);
    CHECK(offset.first_code_ms == 102100 && offset.last_code_ms == 102100);
    CHECK(offset.first_cam_ms == 10200);
    CHECK(offset.min_ms == 91900 && offset.max_ms == 91900);

    qr_offset_reset(&offset);
    CHECK(qr_offset_add(&offset, 200000, 5000) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 200100, 5100) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 199900, 5200) == QR_OFFSET_MORE);
    CHECK(offset.n == 1);
    CHECK(offset.first_code_ms == 199900 && offset.last_code_ms == 199900);
    CHECK(offset.first_cam_ms == 5200);
    CHECK(offset.min_ms == 194700 && offset.max_ms == 194700);
}

/* segno QR version 2, level Q, payload "oT251231120000.000" */
static void test_offset_back_to_first(void)
{
    struct qr_offset offset;
    qr_offset_reset(&offset);
    CHECK(qr_offset_add(&offset, 1000, 0) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 1100, 100) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 1000, 200) == QR_OFFSET_MORE);
    CHECK(offset.n == 1 && offset.last_code_ms == 1000);
    CHECK(offset.min_ms == 800 && offset.max_ms == 800);
    CHECK(qr_offset_add(&offset, 1000, 1601) == QR_OFFSET_MORE);
    CHECK(qr_offset_add(&offset, 1000, 1701) == QR_OFFSET_STILL);
}

static void expect_frame(int wall_ms, int fps, int ntsc, int h, int m, int s, int f, int at_ms)
{
    struct qr_frame out;
    qr_next_frame(wall_ms, fps, ntsc, &out);
    CHECK(out.hour == h && out.minute == m && out.second == s && out.frame == f);
    CHECK(out.wall_ms == at_ms);
}

static void test_next_frame(void)
{
    static const int rates[] = { 24, 25, 30 };
    expect_frame(0, 25, 0, 0, 0, 0, 0, 0);
    expect_frame(1, 25, 0, 0, 0, 0, 1, 40);
    expect_frame(40, 25, 0, 0, 0, 0, 1, 40);
    expect_frame(3661450, 25, 0, 1, 1, 1, 12, 3661480);
    expect_frame(450, 24, 0, 0, 0, 0, 11, 459);
    expect_frame(86399999, 25, 0, 0, 0, 0, 0, 86400000);
    expect_frame(3603600, 30, 1, 1, 0, 0, 0, 3603600);
    expect_frame(3603600, 24, 1, 1, 0, 0, 0, 3603600);
    for (int r = 0; r < 3; r++)
        for (int ntsc = 0; ntsc < 2; ntsc++)
            for (int wall = 0; wall < 86400000; wall += 7919) {
                struct qr_frame out;
                qr_next_frame(wall, rates[r], ntsc, &out);
                CHECK(out.wall_ms >= wall && out.wall_ms - wall <= 1001 / rates[r] + 1);
                CHECK(out.hour < 24 && out.minute < 60 && out.second < 60 && out.frame < rates[r]);
            }
}

static const uint8_t qr_modules[25][25] = {
    {1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1},
    {1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 1, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1},
    {1, 0, 1, 1, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1},
    {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 1, 0, 1, 0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 0, 1},
    {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 0, 0, 1, 0, 1, 1, 1, 0, 1},
    {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1},
    {1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0},
    {1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 0},
    {1, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0, 1, 1, 0},
    {0, 0, 0, 0, 1, 1, 0, 1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0, 0},
    {1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 0, 1, 1, 1, 0, 1, 1, 1},
    {0, 1, 1, 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 1, 0, 0, 0},
    {0, 1, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0},
    {1, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 0},
    {0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 1, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 1},
    {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 1, 0, 0, 0, 1, 0, 1, 0, 1},
    {1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 1, 1, 1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1},
    {1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 1, 0, 0, 1, 1},
    {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 1, 1, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0},
    {1, 0, 1, 1, 1, 0, 1, 0, 1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1, 0, 1, 1},
    {1, 0, 1, 1, 1, 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 1, 1, 0},
    {1, 0, 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0},
    {1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 0, 0, 0, 1, 1, 1},
};

static void unit_to_quad(const double quad[4][2], double h[9])
{
    static const double unit[4][2] = {
        {0.0, 0.0}, {1.0, 0.0}, {1.0, 1.0}, {0.0, 1.0}
    };
    double a[8][9];
    memset(a, 0, sizeof(a));
    for (int p = 0; p < 4; p++) {
        double u = unit[p][0], v = unit[p][1];
        double x = quad[p][0], y = quad[p][1];
        int r = p * 2;
        a[r][0] = u; a[r][1] = v; a[r][2] = 1.0;
        a[r][6] = -x * u; a[r][7] = -x * v; a[r][8] = x;
        a[r + 1][3] = u; a[r + 1][4] = v; a[r + 1][5] = 1.0;
        a[r + 1][6] = -y * u; a[r + 1][7] = -y * v; a[r + 1][8] = y;
    }
    for (int col = 0; col < 8; col++) {
        int pivot = col;
        for (int r = col + 1; r < 8; r++) {
            if (fabs(a[r][col]) > fabs(a[pivot][col]))
                pivot = r;
        }
        CHECK(fabs(a[pivot][col]) > 1e-12);
        if (pivot != col) {
            for (int c = 0; c < 9; c++) {
                double tmp = a[col][c];
                a[col][c] = a[pivot][c];
                a[pivot][c] = tmp;
            }
        }
        double div = a[col][col];
        for (int c = col; c < 9; c++)
            a[col][c] /= div;
        for (int r = 0; r < 8; r++) {
            if (r == col)
                continue;
            double factor = a[r][col];
            for (int c = col; c < 9; c++)
                a[r][c] -= factor * a[col][c];
        }
    }
    for (int i = 0; i < 8; i++)
        h[i] = a[i][8];
    h[8] = 1.0;
}

static void invert_homography(const double h[9], double inv[9])
{
    double a = h[0], b = h[1], c = h[2];
    double d = h[3], e = h[4], f = h[5];
    double g = h[6], k = h[7];
    double det = a * (e - f * k) - b * (d - f * g) + c * (d * k - e * g);
    CHECK(fabs(det) > 1e-12);
    inv[0] = (e - f * k) / det;
    inv[1] = (c * k - b) / det;
    inv[2] = (b * f - c * e) / det;
    inv[3] = (f * g - d) / det;
    inv[4] = (a - c * g) / det;
    inv[5] = (c * d - a * f) / det;
    inv[6] = (d * k - e * g) / det;
    inv[7] = (b * g - a * k) / det;
    inv[8] = (a * e - b * d) / det;
}

enum {
    FRAME_W = 640,
    FRAME_H = 480,
    QR_MODULES = 25,
    QR_QUIET = 4
};

static void render_qr_frame(uint8_t *raw, int pitch)
{
    static const double quad[4][2] = {
        {160.0, 70.0}, {504.0, 96.0}, {478.0, 408.0}, {138.0, 396.0}
    };
    double h[9], inv[9];
    unit_to_quad(quad, h);
    invert_homography(h, inv);
    uint32_t rng = 0x9e3779b9u;
    int border = QR_MODULES + QR_QUIET * 2;

    for (int y = 0; y < FRAME_H; y++) {
        uint8_t *row = raw + (size_t) y * pitch;
        for (int x = 0; x < FRAME_W; x++) {
            double px = x + 0.5, py = y + 0.5;
            double w = inv[6] * px + inv[7] * py + inv[8];
            double u = (inv[0] * px + inv[1] * py + inv[2]) / w;
            double v = (inv[3] * px + inv[4] * py + inv[5]) / w;
            int dark = 0;
            if (u >= 0.0 && u < 1.0 && v >= 0.0 && v < 1.0) {
                int mx = (int) floor(u * border) - QR_QUIET;
                int my = (int) floor(v * border) - QR_QUIET;
                if (mx >= 0 && mx < QR_MODULES && my >= 0 && my < QR_MODULES)
                    dark = qr_modules[my][mx] != 0;
            }
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            int noise = (int) (rng & 0xffu) - 128;
            int shade = ((x - FRAME_W / 2) * 900) / FRAME_W +
                        ((y - FRAME_H / 2) * 500) / FRAME_H;
            int value = (dark ? 1900 : 12400) + shade + noise;
            if (value < 0)
                value = 0;
            if (value > 16383)
                value = 16383;
            set_sample14(row, (x * 2) | 1, value);
        }
    }
}

static void test_qr_end_to_end(void)
{
    int pitch = (FRAME_W * 2 * 14 + 7) / 8;
    uint8_t *raw = calloc((size_t) pitch * FRAME_H, 1);
    CHECK(raw != NULL);
    render_qr_frame(raw, pitch);

    struct quirc *qr = quirc_new();
    CHECK(qr != NULL);
    CHECK(quirc_resize(qr, FRAME_W, FRAME_H) == 0);
    int qw = 0, qh = 0;
    uint8_t *image = quirc_begin(qr, &qw, &qh);
    CHECK(image != NULL);
    CHECK(qw == FRAME_W && qh == FRAME_H);
    memset(image, 0xA5, (size_t) FRAME_W * FRAME_H);
    CHECK(qr_luma_from_raw14le(raw, pitch, 0, FRAME_W * 2, 2,
                               image, FRAME_W, FRAME_H) == 1);
    quirc_end(qr);

    int count = quirc_count(qr);
    CHECK(count >= 1);
    int found = 0;
    for (int index = 0; index < count; index++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(qr, index, &code);
        quirc_decode_error_t err = quirc_decode(&code, &data);
        if (err == QUIRC_ERROR_DATA_ECC) {
            quirc_flip(&code);
            err = quirc_decode(&code, &data);
        }
        if (err != QUIRC_SUCCESS)
            continue;
        CHECK(data.payload_len == 18);
        CHECK(memcmp(data.payload, "oT251231120000.000", 18) == 0);
        struct qr_time t;
        CHECK(qr_time_parse((const char *) data.payload, data.payload_len, &t) == 1);
        expect_time(&t, 2025, 12, 31, 12, 0, 0, 0);
        found++;
    }
    CHECK(found >= 1);
    quirc_destroy(qr);
    free(raw);
}

int main(void)
{
    test_time_parse();
    test_time_convert();
    test_luma_columns_and_rows();
    test_luma_histogram_sampling();
    test_luma_percentiles();
    test_luma_flat_and_threshold();
    test_luma_validation();
    test_offset();
    test_offset_back_to_first();
    test_next_frame();
    test_qr_end_to_end();
    printf("ALL PASS (%d checks)\n", checks);
    return 0;
}
