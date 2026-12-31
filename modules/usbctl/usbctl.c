/** usbctl, a developer tool: files, menu settings and REC over USB, for tests without taking the card out.
 *
 * EOS R8 1.5.0. Canon keeps its PTP operations in a list, 0xE03D3990(opcode, handler, notify) adds
 * one. Handlers get (?, context, opcode, session, transaction, param1..5), as on older cameras.
 * Different here: the send function takes a 64-bit address, so Canon's own wrapper is used.
 */
#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <fio-ml.h>
#include <property.h>
#include <propvalues.h>
#include <raw.h>
#include <shoot.h>
#include <string.h>

#define OPCODE          0x9C01
#define VERSION         8
#define RC_OK           0x2001
#define RC_ERROR        0x2002
#define MAX_CHUNK       (1024 * 1024)
#define TMP_FILE        "ML/USBCTL.TMP"

enum { CMD_STATUS = 1, CMD_PATH, CMD_STAT, CMD_READ, CMD_WRITE, CMD_COMMIT, CMD_DIR, CMD_JOB, CMD_TEXT, CMD_PEEK };
enum { JOB_NONE, JOB_MENU_SET, JOB_MENU_GET, JOB_REC, JOB_STOP, JOB_BUTTON, JOB_RESTART, JOB_VIDEO_SYSTEM, JOB_CANON_LOG, JOB_ISO_MIN, JOB_COPY_CRM };

struct ptp_msg { uint32_t id, session, transaction, count, param[5]; };

struct ptp_context
{
    void *handle;
    void *send_data;
    int (*recv_data)(void *handle, void *buf, uint32_t len, void *done, void *priv);
    int (*send_resp)(void *handle, struct ptp_msg *msg);
    uint32_t (*get_data_size)(void *handle);
};

typedef int (*handler_t)(void *priv, struct ptp_context *ctx, uint32_t opcode, uint32_t session,
                         uint32_t transaction, uint32_t p1, uint32_t p2, uint32_t p3);

#define PTP_REGISTRY    (*(volatile uint32_t *) 0x17E18)
static int (*const ptp_add_operation)(uint32_t opcode, handler_t handler, int notify) = (void *) 0xE03D3991;
static int (*const ptp_send)(struct ptp_context *ctx, uint64_t address, uint32_t part, uint32_t total,
                             uint32_t total_high, uint32_t done, struct ptp_msg *msg) = (void *) 0xE07A4FD9;

static char arg[256];           /* a path, or the arguments of a job, one per line */
static char result[512];
static volatile int job;
static volatile int jobs_done;
static FILE *upload;
static uint32_t uploaded;

static uint32_t crc32_add(uint32_t crc, const uint8_t *p, int n)
{
    while (n--)
    {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
    }
    return crc;
}

static void upload_close(void)
{
    if (upload) FIO_CloseFile(upload);
    upload = 0;
}

static int upload_write(const void *buf, uint32_t size, uint32_t offset)
{
    if (offset == 0)
    {
        upload_close();
        FIO_RemoveFile(TMP_FILE);
        upload = FIO_CreateFile(TMP_FILE);
        uploaded = 0;
    }
    if (!upload || offset != uploaded) return 0;
    if (FIO_WriteFile(upload, buf, size) != (int) size) return 0;
    uploaded += size;
    return 1;
}

/* 0: the file on the card is the one that was sent, and is in place */
static int upload_commit(uint32_t size, uint32_t crc)
{
    char backup[sizeof(arg) + 4];
    uint32_t sum = ~0u, left = 0;

    upload_close();
    if (strncmp(arg, "ML/", 3) || strstr(arg, "..") || strlen(arg) > 80) return 1;
    if (FIO_GetFileSize(TMP_FILE, &left) != 0 || left != size || !size) return 2;

    FILE *f = FIO_OpenFile(TMP_FILE, O_RDONLY | O_SYNC);
    uint8_t *buf = fio_malloc(64 * 1024);
    while (f && buf && left)
    {
        int n = FIO_ReadFile(f, buf, MIN(left, 64 * 1024));
        if (n <= 0) break;
        sum = crc32_add(sum, buf, n);
        left -= n;
    }
    if (f) FIO_CloseFile(f);
    if (buf) fio_free(buf);
    if (left || ~sum != crc) return 3;

    snprintf(backup, sizeof(backup), "%s.BAK", arg);
    if (is_file(arg))
    {
        FIO_RemoveFile(backup);
        if (FIO_RenameFile(arg, backup) != 0) return 4;
    }
    if (FIO_RenameFile(TMP_FILE, arg) != 0)
    {
        FIO_RenameFile(backup, arg);
        return 5;
    }
    return 0;
}

static int list_dir(char *out, int size)
{
    int n = 0;
    struct fio_file *file = alloc_fio_file();
    if (!file) return 0;

    struct fio_dirent *dir = FIO_FindFirstEx(arg, file);
    if (!IS_ERROR(dir))
    {
        do
        {
            struct file_info info = convert_fio_file_info(file);
            if (n > size - 180) break;
            n += snprintf(out + n, size - n, "%s%s %d\n", info.name,
                          (info.mode & ATTR_DIRECTORY) ? "/" : "", info.size);
        }
        while (FIO_FindNextEx(dir, file) == 0);
        FIO_FindClose(dir);
    }
    free(file);
    return n + 1;
}

static int read_part(void *buf, uint32_t offset, uint32_t size)
{
    int n = -1;
    FILE *f = FIO_OpenFile(arg, O_RDONLY | O_SYNC);
    if (!f) return -1;
    if (FIO_SeekSkipFile(f, offset, SEEK_SET) == (int64_t) offset) n = FIO_ReadFile(f, buf, size);
    FIO_CloseFile(f);
    return n;
}

/* RAM below 1 GB, and the DMA channel registers: reading those has no side effects */
static int peek(uint32_t *out, uint32_t address, uint32_t size)
{
    int ram = address < 0x40000000 && size <= 0x40000000 - address;
    int dma = address >= 0xD2410000 && address < 0xD2432000 && size <= 0xD2432000 - address;
    if ((address & 3) || (size & 3) || !(ram || dma)) return 0;
    for (uint32_t i = 0; i < size / 4; i++) out[i] = ((volatile uint32_t *) address)[i];
    return size;
}

static int usb_handler(void *priv, struct ptp_context *ctx, uint32_t opcode, uint32_t session,
                       uint32_t transaction, uint32_t cmd, uint32_t p2, uint32_t p3)
{
    struct ptp_msg msg = { .id = RC_ERROR, .session = session, .transaction = transaction };
    char *buf = 0;
    int size = 0;

    switch (cmd)
    {
        case CMD_STATUS:
            msg.id = RC_OK;
            msg.count = 5;
            msg.param[0] = VERSION;
            msg.param[1] = (lv ? 1 : 0) | (is_movie_mode() ? 2 : 0) | (raw_lv_is_enabled() ? 4 : 0);
            msg.param[2] = video_mode_fps;
            msg.param[3] = jobs_done;
            msg.param[4] = get_ms_clock();
            break;

        case CMD_PATH:
        case CMD_WRITE:
        {
            uint32_t len = ctx->get_data_size(ctx->handle);
            if (!len || len > MAX_CHUNK) break;
            buf = fio_malloc(len);
            if (!buf) break;
            ctx->recv_data(ctx->handle, buf, len, 0, 0);
            if (cmd == CMD_WRITE)
            {
                if (upload_write(buf, len, p2)) msg.id = RC_OK;
            }
            else if (len <= sizeof(arg) && !job)
            {
                memcpy(arg, buf, len);
                arg[len - 1] = 0;
                msg.id = RC_OK;
            }
            break;
        }

        case CMD_STAT:
            msg.count = 1;
            if (FIO_GetFileSize(arg, &msg.param[0]) == 0) msg.id = RC_OK;
            break;

        case CMD_READ:
            if (!p3 || p3 > MAX_CHUNK) break;
            buf = fio_malloc(p3);
            if (buf) size = read_part(buf, p2, p3);
            break;

        case CMD_PEEK:
            if (!p3 || p3 > 64 * 1024) break;
            buf = fio_malloc(p3);
            if (buf) size = peek((uint32_t *) buf, p2, p3);
            break;

        case CMD_DIR:
            buf = fio_malloc(32 * 1024);
            if (buf) size = list_dir(buf, 32 * 1024);
            break;

        case CMD_TEXT:
            buf = fio_malloc(sizeof(result));
            if (!buf) break;
            memcpy(buf, result, sizeof(result));
            size = sizeof(result);
            break;

        case CMD_COMMIT:
            msg.count = 1;
            msg.param[0] = upload_commit(p2, p3);
            if (!msg.param[0]) msg.id = RC_OK;
            break;

        case CMD_JOB:
            if (job) break;
            job = p2;
            msg.id = RC_OK;
            break;
    }

    if (size > 0 && ptp_send(ctx, (uint32_t) buf, size, size, 0, 0, 0) == 0)
    {
        msg.id = RC_OK;
        msg.count = 1;
        msg.param[0] = size;
    }
    if (buf) fio_free(buf);

    return ctx->send_resp(ctx->handle, &msg) ? 1 : 0;
}

static char *next_line(char *s)
{
    while (*s && *s != '\n') s++;
    if (*s) *s++ = 0;
    return s;
}

#define R8_VIDEO_SYSTEM 0x02040001
#define R8_CANON_LOG    0x8004004D
#define R8_ISO_RANGE    0x80040033  /* s16 at 6: movie max, 8: movie min, 10: 4K max, 12: 4K min (0xE0703214..0xE07032EE) */
static int (*const canon_prop_get_value)(uint32_t property, void **data, uint32_t *len) = (void *) 0xE085B5FB;

/* a 4-byte setting, -1 = not what is expected */
static int read_setting(uint32_t property, int max)
{
    int *data = 0;
    uint32_t len = 0;
    if ((canon_prop_get_value(property, (void **) &data, &len) & 1) || !data || len != 4) return -1;
    return *data >= 0 && *data <= max ? *data : -1;
}

/* 0 = NTSC, 1 = PAL */
static int r8_video_system(void)
{
    return read_setting(R8_VIDEO_SYSTEM, 1);
}

/* ISO 100 to 25600 in the unit of PROP_ISO: 0x300 for a stop, ISO 100 = 0xF00 (lens_raw_to_dx in lens.c) */
static int iso_ok(int dx)
{
    return dx >= 0xF00 && dx <= 0xF00 + 8 * 0x300;
}

/* "MVI_1234.CRM" or "M31-0123.CRM": letters and digits where the pattern has them */
static int name_fits(const char *name, const char *pattern)
{
    for (; *pattern; name++, pattern++)
    {
        if (*pattern == '#' ? *name < '0' || *name > '9' : *name != *pattern) return 0;
    }
    return !*name;
}

/* Canon only lists names of the form ABCD1234, not ML's M31-0123. Copies a short clip within its folder, never over
 * a file. No renaming: FIO_RenameFile() is copy and erase on the R8. */
static const char *copy_crm(const char *old, const char *name)
{
    static char new[128];
    const char *base = strrchr(old, '/');
    uint32_t size = 0, copied = 0;

    if (!base || !strstr(old, ":/DCIM/") || strstr(old, "..")) return "not in DCIM";
    int folder = base + 1 - old;
    if (!name_fits(base + 1, "M##-####.CRM") || !name_fits(name, "MVI_####.CRM")) return "bad name";
    if (RECORDING || raw_lv_is_enabled() || folder + strlen(name) >= sizeof(new)) return "not now";
    memcpy(new, old, folder);
    strcpy(new + folder, name);
    if (FIO_GetFileSize(old, &size) != 0 || !size || size > 300u * 1024 * 1024) return "missing or over 300 MB";
    if (FIO_GetFileSize(new, &copied) == 0) return "new name is taken";
    if (FIO_CopyFile(old, new) != 0) return "copy failed";
    return FIO_GetFileSize(new, &copied) == 0 && copied == size ? "copied" : "copy has the wrong size";
}

static void run_job(void)
{
    char *entry = next_line(arg);
    char *value = next_line(entry);

    switch (job)
    {
        case JOB_MENU_SET:
        {
            int ok = menu_set_value_from_script(arg, entry, atoi(value));
            int now = ok < 0 ? 0 : menu_get_value_from_script(arg, entry);
            snprintf(result, sizeof(result), "%s: %d (result %d)", entry, now, ok < 0 ? -1 : ok);
            break;
        }
        case JOB_MENU_GET:
        {
            int now = menu_get_value_from_script(arg, entry);
            struct menu_display_info info;
            char *text = now == INT_MIN ? 0 : menu_get_str_value_from_script(arg, entry, &info);
            snprintf(result, sizeof(result), "%s: %d '%s'", entry, now == INT_MIN ? -1 : now, text ? text : "?");
            break;
        }
        case JOB_REC:
            movie_start();
            snprintf(result, sizeof(result), "REC pressed");
            break;
        case JOB_STOP:
            movie_end();
            snprintf(result, sizeof(result), "stop pressed");
            break;
        case JOB_BUTTON:
            fake_simple_button(atoi(arg));
            snprintf(result, sizeof(result), "button %d", atoi(arg));
            break;
        case JOB_RESTART:
        {
            /* The same request as Canon's 0xE082732A: 4 bytes, value 0. Unfiltered, because the core's list of
             * allowed properties doesn't have it. USB still answers after the image pipeline has crashed. */
            int zero = 0;
            snprintf(result, sizeof(result), "restarting");
            prop_request_change_unfiltered(PROP_REBOOT, &zero, 4);
            break;
        }
        case JOB_VIDEO_SYSTEM:
        {
            /* Canon menu "Video system": parameter 0x231 is property 0x02040001 (ROM table 0xE1173960), 0 = NTSC,
             * 1 = PAL (0xE0A9A304). ML's PROP_VIDEO_SYSTEM, 0x02040003, is something else on the R8. */
            int want = arg[0] == '1' ? 1 : arg[0] == '0' ? 0 : -1;
            int now = r8_video_system();
            if (want >= 0 && now >= 0 && want != now && !RECORDING)
            {
                prop_request_change_unfiltered(R8_VIDEO_SYSTEM, &want, 4);
                msleep(1500);
                now = r8_video_system();
            }
            snprintf(result, sizeof(result), "video system %d (0 = NTSC, 1 = PAL), %dp", now, video_mode_fps);
            break;
        }
        case JOB_CANON_LOG:
        {
            /* As Canon's AutoTest_Set_CanonLog (0xE06FDB30) does it: 0 = off, 3 = Canon Log 3. Not checked there: HDR PQ. */
            int want = arg[0] == '0' ? 0 : arg[0] == '3' ? 3 : -1;
            int now = read_setting(R8_CANON_LOG, 3);
            if (want >= 0 && now >= 0 && want != now && !RECORDING && !raw_lv_is_enabled())
            {
                prop_request_change_unfiltered(R8_CANON_LOG, &want, 4);
                msleep(1500);
                now = read_setting(R8_CANON_LOG, 3);
            }
            snprintf(result, sizeof(result), "Canon Log %d (0 = off, 3 = Log 3)", now);
            break;
        }
        case JOB_ISO_MIN:
        {
            /* the lowest ISO that can be chosen for movies: FHD, then 4K. Anything else only shows the setting. */
            int16_t *data = 0, copy[32];
            uint32_t len = 0;
            int fhd = atoi(arg), uhd = atoi(entry), n = 0;
            if ((canon_prop_get_value(R8_ISO_RANGE, (void **) &data, &len) & 1) || !data || len < 14 || len > sizeof(copy))
            {
                snprintf(result, sizeof(result), "ISO range: unexpected, %d bytes", len);
                break;
            }
            memcpy(copy, data, len);
            if (iso_ok(copy[4]) && iso_ok(copy[6]) && iso_ok(fhd) && iso_ok(uhd) && fhd <= copy[3] && uhd <= copy[5] &&
                !RECORDING && !raw_lv_is_enabled())
            {
                copy[4] = fhd;
                copy[6] = uhd;
                prop_request_change_unfiltered(R8_ISO_RANGE, copy, len);
                msleep(1500);
                if ((canon_prop_get_value(R8_ISO_RANGE, (void **) &data, &len) & 1) || !data || len > sizeof(copy)) break;
                memcpy(copy, data, len);
            }
            for (uint32_t i = 0; i < len / 2; i++) n += snprintf(result + n, sizeof(result) - n, "%d ", copy[i]);
            break;
        }
        case JOB_COPY_CRM:
            snprintf(result, sizeof(result), "%s", copy_crm(arg, entry));
            break;
        default:
            snprintf(result, sizeof(result), "unknown job %d", job);
    }
}

static void usbctl_task(void)
{
    /* Canon creates the list during its own startup */
    for (int i = 0; i < 600 && !PTP_REGISTRY; i++) msleep(100);
    if (!PTP_REGISTRY) return;
    msleep(1000);
    if (ptp_add_operation(OPCODE, usb_handler, 0) != 0) return;

    while (1)
    {
        if (job)
        {
            run_job();
            job = JOB_NONE;
            jobs_done++;
        }
        msleep(100);
    }
}

static unsigned int usbctl_init(void)
{
    /* EOS R8 1.5.0 only */
    if (*(volatile uint32_t *) 0xE03D3990 != 0x4615B570 || *(volatile uint32_t *) 0xE07A4FD8 != 0x4FF0E92D)
        return 1;

    task_create("usbctl", 0x1c, 0x4000, usbctl_task, 0);
    return 0;
}

static unsigned int usbctl_deinit(void)
{
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(usbctl_init)
    MODULE_DEINIT(usbctl_deinit)
MODULE_INFO_END()
