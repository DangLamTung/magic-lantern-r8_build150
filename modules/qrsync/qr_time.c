#include "qr_time.h"

#include <limits.h>
#include <string.h>

static const int month_days[12] = {
    31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
};

static const int month_before[12] = {
    0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
};

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int is_leap(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static int days_in_month(int year, int month)
{
    return month_days[month - 1] + (month == 2 && is_leap(year));
}

static int64_t days_before_year(int year)
{
    int64_t y = (int64_t) year - 1;
    return 365 * y + y / 4 - y / 100 + y / 400;
}

static int parse_tz(const char *text, int len, int pos, int *minutes)
{
    int negative = 0;
    if (pos < len && (text[pos] == '-' || text[pos] == '+')) {
        negative = text[pos] == '-';
        pos++;
    }
    if (pos >= len || !is_digit(text[pos]))
        return 0;

    int64_t magnitude = 0;
    while (pos < len && is_digit(text[pos])) {
        int digit = text[pos++] - '0';
        if (magnitude > (INT_MAX - digit) / 10)
            return 0;
        magnitude = magnitude * 10 + digit;
    }

    int value = negative ? (int) -magnitude : (int) magnitude;
    *minutes = magnitude < 15 ? value * 60 : value;
    return 1;
}

int qr_time_parse(const char *text, int len, struct qr_time *out)
{
    struct qr_time parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (!out || !text || len <= 0) {
        if (out)
            memset(out, 0, sizeof(*out));
        return 0;
    }

    for (int i = 0; i + 1 < len; i++) {
        if (text[i] != 'o' || text[i + 1] != 'T')
            continue;

        if (!parsed.has_time && i + 14 <= len) {
            int digits_ok = 1;
            for (int k = 0; k < 12; k++) {
                if (!is_digit(text[i + 2 + k])) {
                    digits_ok = 0;
                    break;
                }
            }
            if (digits_ok) {
                int fields[6];
                for (int k = 0; k < 6; k++) {
                    int part = 0;
                    for (int d = 0; d < 2; d++)
                        part = part * 10 + text[i + 2 + k * 2 + d] - '0';
                    fields[k] = part;
                }

                int ms = 0;
                int fraction_ok = 1;
                if (i + 14 < len && text[i + 14] == '.') {
                    if (i + 15 >= len || !is_digit(text[i + 15])) {
                        fraction_ok = 0;
                    } else {
                        ms = (text[i + 15] - '0') * 100;
                        if (i + 16 < len && is_digit(text[i + 16])) {
                            ms += (text[i + 16] - '0') * 10;
                            if (i + 17 < len && is_digit(text[i + 17]))
                                ms += text[i + 17] - '0';
                        }
                    }
                }

                int year = 2000 + fields[0];
                int month = fields[1];
                int day = fields[2];
                if (fraction_ok && month >= 1 && month <= 12 &&
                    day >= 1 && day <= days_in_month(year, month) &&
                    fields[3] <= 23 && fields[4] <= 59 && fields[5] <= 59) {
                    parsed.year = year;
                    parsed.month = month;
                    parsed.day = day;
                    parsed.hour = fields[3];
                    parsed.minute = fields[4];
                    parsed.second = fields[5];
                    parsed.ms = ms;
                    parsed.has_time = 1;
                }
            }
        }

        if (i + 3 < len && text[i + 2] == 'Z') {
            int minutes;
            if (parse_tz(text, len, i + 3, &minutes)) {
                parsed.has_tz = 1;
                parsed.tz_minutes = minutes;
            }
        } else if (i + 4 <= len && text[i + 2] == 'D') {
            if (text[i + 3] == '0' || text[i + 3] == '1') {
                parsed.has_dst = 1;
                parsed.dst = text[i + 3] - '0';
            }
        }
    }

    if (!parsed.has_time) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    *out = parsed;
    return 1;
}

int64_t qr_time_to_ms(const struct qr_time *t)
{
    if (!t || t->year < 2000 || t->year > 2099 ||
        t->month < 1 || t->month > 12)
        return 0;
    if (t->day < 1 || t->day > days_in_month(t->year, t->month) ||
        t->hour < 0 || t->hour > 23 ||
        t->minute < 0 || t->minute > 59 ||
        t->second < 0 || t->second > 59 ||
        t->ms < 0 || t->ms > 999)
        return 0;

    int64_t days = days_before_year(t->year) - days_before_year(2000) +
                   month_before[t->month - 1] + (t->day - 1);
    if (is_leap(t->year) && t->month > 2)
        days++;

    return (((days * 24 + t->hour) * 60 + t->minute) * 60 + t->second) *
               1000 + t->ms;
}

void qr_time_from_ms(int64_t ms, struct qr_time *out)
{
    if (!out)
        return;

    int64_t days_2100 = days_before_year(2100) - days_before_year(2000);
    int64_t max_ms = days_2100 * 86400000LL - 1;
    if (ms < 0)
        ms = 0;
    if (ms > max_ms)
        ms = max_ms;

    memset(out, 0, sizeof(*out));
    int64_t days = ms / 86400000LL;
    int64_t rem = ms % 86400000LL;

    int year = 2000;
    for (;;) {
        int year_days = is_leap(year) ? 366 : 365;
        if (days < year_days)
            break;
        days -= year_days;
        year++;
    }
    int month = 1;
    for (;;) {
        int this_month = days_in_month(year, month);
        if (days < this_month)
            break;
        days -= this_month;
        month++;
    }

    out->year = year;
    out->month = month;
    out->day = (int) days + 1;
    out->hour = (int) (rem / 3600000LL);
    rem %= 3600000LL;
    out->minute = (int) (rem / 60000LL);
    rem %= 60000LL;
    out->second = (int) (rem / 1000LL);
    out->ms = (int) (rem % 1000LL);
    out->has_time = 1;
}
