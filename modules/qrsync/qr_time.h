#ifndef QR_TIME_H
#define QR_TIME_H

#include <stdint.h>

struct qr_time {
    int year, month, day, hour, minute, second, ms;
    int has_time;
    int has_tz, tz_minutes;
    int has_dst, dst;
};

int qr_time_parse(const char *text, int len, struct qr_time *out);
int64_t qr_time_to_ms(const struct qr_time *t);
void qr_time_from_ms(int64_t ms, struct qr_time *out);

#endif
