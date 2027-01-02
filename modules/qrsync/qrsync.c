/* Reads the running time QR code of GoPro Labs from RAW live view, then sets the clock and
 * the free run time code. EOS R8 firmware 1.5.0 only: Canon's functions are called by address. */
#include <dryos.h>
#include <module.h>
#include <menu.h>
#include <config.h>
#include <raw.h>
#include <bmp.h>
#include <fio-ml.h>
#include <timer.h>
#include <property.h>
#include <propvalues.h>
#include <lens.h>
#include <string.h>
#include "quirc/quirc.h"
#include "qr_time.h"
#include "qr_luma.h"
#include "qr_offset.h"

#define SCAN_SECONDS        20
#define IMAGE_WIDTH_MAX     1100
#define TIMECODE_FREE_RUN   2

/* Meta::TimeCodeMaster.c. mode and time[] exclude each other: with mode 0 and hdmi 0 the four
 * bytes hh, mm, ss, ff become the running time code at once, as in Canon's "Start time setting". */
static void (*const TCM_SetTimeCodeSetting)(int mode, const uint8_t *time, int hdmi, void *cbr, void *arg) = (void *) 0xE099F99B;
/* As called by Canon's FA_SetCalendar; copies *tm and returns before the clock is written. */
static int (*const SetCalendar)(const struct tm *tm, int a, int b, int c, void *cbr, void *arg) = (void *) 0xE08A0107;

#define TCM_OBJECT          (*(volatile uint32_t *) 0x5928)
#define TCM_MODE            0x1C
#define TCM_RATE            0x68        /* frames per second * 100 */
#define TCM_DROP_FRAME      0x20
#define DAY_MS              (24LL * 3600 * 1000)

struct rom_check { uint32_t address, first_word; };
static const struct rom_check rom_checks[] = {
    { 0xE099F99A, 0x4FFEE92D },
    { 0xE08A0106, 0x4FF8E92D },
};

static CONFIG_INT("qrsync.clock", set_clock, 1);
static CONFIG_INT("qrsync.timecode", set_timecode, 1);
static CONFIG_INT("qrsync.trim", trim_ms, 0);

static volatile int scanning;
static volatile int stop_scan;
static int firmware_ok;
static char status[64] = "Not synced since power on";

void *qr_calloc(unsigned int size)
{
    void *p = malloc(size);
    if (p) memset(p, 0, size);
    return p;
}

float rintf(float x)
{
    return (float) (int) (x < 0 ? x - 0.5f : x + 0.5f);
}

/* from ogate, if that module is loaded */
extern WEAK_FUNC(ret_0) int ogate_is_active(void);

static int64_t now_ms(void)
{
    return (int64_t) (get_us_clock() / 1000);
}

static uint32_t tcm(int field)
{
    return *(volatile uint32_t *) (TCM_OBJECT + field);
}

static void sleep_until(int64_t cam_ms)
{
    int64_t left;
    while ((left = cam_ms - now_ms()) > 0) msleep(left > 20 ? (int) left - 10 : 1);
}

static void log_line(const char *text)
{
    struct tm t;
    LoadCalendarFromRTC(&t);
    FILE *f = FIO_CreateFileOrAppend("ML/LOGS/QRSYNC.LOG");
    if (!f) return;
    my_fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d  %s\n", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
               t.tm_hour, t.tm_min, t.tm_sec, text);
    FIO_CloseFile(f);
}

/* One reduced picture. Returns the camera clock at the middle of the copy, or 0. */
static int64_t grab(struct quirc *qr, uint8_t *rows, int rows_size, int *ready_w, int *ready_h)
{
    if (!raw_update_params() || raw_info.bits_per_pixel != 14) return 0;

    int x0 = raw_info.active_area.x1 & ~1, y0 = raw_info.active_area.y1 & ~1;
    int w = raw_info.active_area.x2 - x0, h = raw_info.active_area.y2 - y0;
    int pitch = raw_info.pitch;
    int step = 2;
    while (w / step > IMAGE_WIDTH_MAX) step += 2;
    int out_w = w / step, out_h = h / step;
    if (out_w < 100 || out_h < 100 || out_h * pitch > rows_size) return 0;

    const uint8_t *raw = UNCACHEABLE(raw_info.buffer);
    int64_t start = now_ms();
    for (int j = 0; j < out_h; j++)
        memcpy(rows + j * pitch, raw + (y0 + j * step) * pitch, pitch);
    int64_t end = now_ms();

    if (out_w != *ready_w || out_h != *ready_h)
    {
        *ready_w = *ready_h = 0;
        if (quirc_resize(qr, out_w, out_h) < 0) return 0;
        *ready_w = out_w;
        *ready_h = out_h;
    }
    uint8_t *image = quirc_begin(qr, 0, 0);
    int ok = qr_luma_from_raw14le(rows, pitch, x0, w, step, image, out_w, out_h);
    quirc_end(qr);
    return ok ? (start + end) / 2 : 0;
}

static int find_time(struct quirc *qr, struct quirc_code *code, struct quirc_data *data, struct qr_time *t)
{
    for (int i = 0; i < quirc_count(qr); i++)
    {
        quirc_extract(qr, i, code);
        quirc_decode_error_t e = quirc_decode(code, data);
        if (e == QUIRC_ERROR_DATA_ECC)
        {
            quirc_flip(code);
            e = quirc_decode(code, data);
        }
        if (!e && qr_time_parse((const char *) data->payload, data->payload_len, t)) return 1;
    }
    return 0;
}

static void write_clock(int64_t offset)
{
    int64_t second = ((now_ms() + offset) / 1000 + 1) * 1000;
    if (second - offset - now_ms() < 100) second += 1000;

    struct qr_time q;
    qr_time_from_ms(second, &q);
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_sec = q.second;
    t.tm_min = q.minute;
    t.tm_hour = q.hour;
    t.tm_mday = q.day;
    t.tm_mon = q.month - 1;
    t.tm_year = q.year - 1900;
    sleep_until(second - offset);
    SetCalendar(&t, 0, 0x10, 0, 0, 0);
}

struct rate { int hundredths, fps, fractional, count; };     /* count: the free run counter that runs at fps */
static const struct rate rates[] = {
    { 2398, 24, 1, 0x98 },
    { 2400, 24, 0, 0xA0 },
    { 2500, 25, 0, 0xA8 },
    { 2997, 30, 1, 0xB0 },
};

static const struct rate *timecode_rate(void)
{
    for (int i = 0; i < COUNT(rates); i++)
        if (rates[i].hundredths == (int) tcm(TCM_RATE)) return &rates[i];
    return 0;
}

/* Time code minus wanted time, in ms, at this moment. */
static int timecode_error(const struct rate *r, int64_t offset)
{
    int64_t shown = (int64_t) tcm(r->count) * (r->fractional ? 1001 : 1000) / r->fps;
    int64_t diff = (shown - (now_ms() + offset)) % DAY_MS;
    if (diff < -DAY_MS / 2) diff += DAY_MS;
    if (diff > DAY_MS / 2) diff -= DAY_MS;
    return (int) diff;
}

/* Canon reads its clock (whole seconds) twice while it stores the start time. A tick in between
 * makes the time code one second wrong, hence the middle of a second and the second try. */
static int write_timecode(int64_t offset, int *error)
{
    const struct rate *r = timecode_rate();
    if (!r) return 0;
    if (tcm(TCM_MODE) != TIMECODE_FREE_RUN)
    {
        TCM_SetTimeCodeSetting(TIMECODE_FREE_RUN, 0, 0, 0, 0);
        msleep(300);
        if (tcm(TCM_MODE) != TIMECODE_FREE_RUN) return 0;
    }
    for (int attempt = 0; attempt < 3; attempt++)
    {
        int64_t wall = (now_ms() + offset) / 1000 * 1000 + 450;
        if (wall - offset - now_ms() < 50) wall += 1000;
        int64_t midnight = wall / DAY_MS * DAY_MS;
        struct qr_frame f;
        qr_next_frame((int) (wall - midnight), r->fps, r->fractional && !tcm(TCM_DROP_FRAME), &f);
        uint8_t time[4] = { f.hour, f.minute, f.second, f.frame };
        sleep_until(midnight + f.wall_ms - offset);
        TCM_SetTimeCodeSetting(0, time, 0, 0, 0);
        msleep(300);
        *error = timecode_error(r, offset);
        if (ABS(*error) < 200) return 1;
    }
    return 0;
}

static void apply(int64_t offset, int spread)
{
    char line[160];
    int error = 0, timecode_ok = 0;
    offset += trim_ms;
    if (set_clock)
    {
        write_clock(offset);
        msleep(300);
    }
    if (set_timecode) timecode_ok = write_timecode(offset, &error);

    struct qr_time q;
    qr_time_from_ms(now_ms() + offset, &q);
    if (set_timecode && !timecode_ok)
        snprintf(status, sizeof(status), "Time code was not set");
    else
        snprintf(status, sizeof(status), "Synced at %02d:%02d:%02d", q.hour, q.minute, q.second);
    snprintf(line, sizeof(line), "%s, clock %d, time code %d, code spread %d ms, time code error %d ms, trim %d ms",
             status, set_clock, timecode_ok, spread, error, trim_ms);
    log_line(line);
}

static const char *scan(void)
{
    const char *message = "No time code found";
    int rows_size = 7 * 1024 * 1024;
    int w = 0, h = 0, pictures = 0, found = 0;
    struct quirc *qr = quirc_new();
    struct quirc_code *code = malloc(sizeof(*code));
    struct quirc_data *data = malloc(sizeof(*data));
    uint8_t *rows = fio_malloc(rows_size);
    struct qr_offset offset;
    qr_offset_reset(&offset);

    if (!qr || !code || !data || !rows)
        message = "Not enough memory";
    else
    {
        raw_lv_request();
        int64_t begin = now_ms();
        while (!stop_scan && lv && video_mode_fps <= 30 && NOT_RECORDING && now_ms() - begin < SCAN_SECONDS * 1000)
        {
            int64_t taken = grab(qr, rows, rows_size, &w, &h);
            if (!taken)
            {
                msleep(50);
                continue;
            }
            pictures++;
            struct qr_time t;
            if (!find_time(qr, code, data, &t))
            {
                msleep(10);
                continue;
            }
            found++;
            enum qr_offset_state s = qr_offset_add(&offset, qr_time_to_ms(&t), taken);
            if (s == QR_OFFSET_STILL)
            {
                break;
            }
            if (s == QR_OFFSET_READY)
            {
                message = 0;
                break;
            }
        }
        raw_lv_release();
        if (stop_scan) message = "Scan cancelled";
        else if (message && found) message = "Code seen, but its time did not run on";

        char line[120];
        snprintf(line, sizeof(line), "scan: %d pictures %dx%d, %d codes read, %d ms",
                 pictures, w, h, found, (int) (now_ms() - begin));
        log_line(line);
    }
    if (rows) free(rows);
    if (data) free(data);
    if (code) free(code);
    if (qr) quirc_destroy(qr);

    if (!message) apply(offset.max_ms, (int) (offset.max_ms - offset.min_ms));
    return message;
}

static void scan_task(void *unused)
{
    gui_stop_menu();
    msleep(500);
    NotifyBox(SCAN_SECONDS * 1000, "Point at the time QR code");
    const char *message = scan();
    if (message) snprintf(status, sizeof(status), "%s", message);
    NotifyBox(4000, "%s", status);
    scanning = 0;
}

static const char *blocked(void)
{
    if (!firmware_ok) return "Needs EOS R8 firmware 1.5.0";
    if (!lv) return "Needs live view";
    if (RECORDING) return "Not while recording";
    /* The scan uses Canon's 14-bit RAW stream, which mlv_lite refuses in these cases too. */
    if (video_mode_fps > 30) return "Needs 24, 25 or 30p";
    if (ogate_is_active()) return "Turn Open Gate off first";
    if (raw_lv_is_enabled() && !scanning) return "Turn RAW video off first";
    if (!set_clock && !set_timecode) return "Clock and time code are both off";
    return 0;
}

static MENU_SELECT_FUNC(scan_select)
{
    if (scanning)
    {
        stop_scan = 1;
        return;
    }
    if (blocked()) return;
    stop_scan = 0;
    scanning = 1;
    /* DryOS returns an odd error code when it has no memory for the task */
    if ((int) task_create("qrsync", 0x1C, 0x10000, scan_task, 0) & 1)
    {
        scanning = 0;
        snprintf(status, sizeof(status), "Not enough memory");
    }
}

static MENU_UPDATE_FUNC(scan_update)
{
    const char *why = blocked();
    MENU_SET_VALUE(scanning ? "Scanning" : "");
    if (why) MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "%s", why);
    else MENU_SET_WARNING(MENU_WARN_INFO, "%s", status);
}

/* Recording at 24 to 30p with the RAW stream on stops the camera (SensorDriverState.c:2858). */
static unsigned int keypress(unsigned int key)
{
    if (!scanning) return 1;
    if (key == MODULE_KEY_REC)
    {
        stop_scan = 1;
        return 0;
    }
    return 1;
}

static struct menu_entry qrsync_menu[] = {
    {
        .name   = "QR time sync",
        .select = menu_open_submenu,
        .help   = "Sets clock and time code from the GoPro Labs time QR code.",
        .children = (struct menu_entry[]) {
            {
                .name   = "Scan",
                .select = scan_select,
                .update = scan_update,
                .help   = "Show gopro.github.io/labs/control/precisiontime on a phone.",
            },
            {
                .name   = "Set clock",
                .priv   = &set_clock,
                .max    = 1,
                .help   = "Camera date and time.",
            },
            {
                .name   = "Set time code",
                .priv   = &set_timecode,
                .max    = 1,
                .help   = "Switches Canon's time code to Free run.",
            },
            {
                .name   = "Trim",
                .priv   = &trim_ms,
                .min    = -500,
                .max    = 500,
                .unit   = UNIT_DEC,
                .help   = "Milliseconds added to the time in the code.",
            },
            MENU_EOL,
        },
    },
};

static unsigned int qrsync_init(void)
{
    firmware_ok = 1;
    for (int i = 0; i < COUNT(rom_checks); i++)
        if (*(volatile uint32_t *) rom_checks[i].address != rom_checks[i].first_word) firmware_ok = 0;
    menu_add("Movie", qrsync_menu, COUNT(qrsync_menu));
    return 0;
}

static unsigned int qrsync_deinit(void)
{
    stop_scan = 1;
    /* setting clock and time code takes up to about 7 s */
    for (int i = 0; i < 100 && scanning; i++) msleep(100);
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(qrsync_init)
    MODULE_DEINIT(qrsync_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(set_clock)
    MODULE_CONFIG(set_timecode)
    MODULE_CONFIG(trim_ms)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_KEYPRESS, keypress, 0)
MODULE_CBRS_END()
