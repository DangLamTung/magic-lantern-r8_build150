/** R8 1.5.0: video files the way Canon writes them, and the state of the SD card.
 *
 * Canon has two functions that create a file (Storage.c):
 *   Create    0xE08526B0   everything else, and Magic Lantern's FIO_CreateFile
 *   CreateSC  0xE08528D8   movies: MP4 (0xE06B2E48, 0xE06C2FA0) and CRM (0xE0692B04)
 * Both open the file the same way (0xE014062E). CreateSC then puts the exFAT driver in the
 * card's speed class mode (0xE045C5A4 -> efat_sc_xcmode for SDXC, efat_sc_vscmode for V30 and up,
 * efat_sc_mode for SDHC): clusters come from allocation units (AU) that are completely free,
 * and the card is told that a video follows. A plain file gets the free clusters wherever they
 * are, also in AUs that hold other files; there the card has to move the old data.
 *
 * CloseSC 0xE0853B8A(fd, storage id) closes the file and ends the mode. Canon writes the header
 * after that (crxwFinalizeMovieFile_Phase1, 0xE0691740), so r8_card_end_of_data does the same.
 *
 * If Canon has no speed class for the card (SC_TYPE 5), CreateSC makes a plain file.
 *
 * The clock is chosen when the card is started: for SDR104 195 MHz, and after a failed tuning
 * 156, 130 and 111; for SDR50 97.5, then 65 (0xE01A27D0). At 4 bits per clock 97.5 MHz is
 * 48.75 MB/s at most, so a slow clip may be the bus and not the memory of the card.
 */

#include "dryos.h"
#include "fio-ml.h"
#include "r8_card.h"

#define FN_CREATE_SC    0xE08528D8u     /* (path) -> fd, -1: error */
#define FN_CLOSE_SC     0xE0853B8Au     /* (fd, 0 = A:, 1 = B:, 2 = C:) */

/* per drive, 3 of them (0xE045B85A) */
#define SC_AU_BYTES     0xF4DEC
#define SC_RU_BYTES     (0xF4DEC + 0xC)
#define SC_TYPE         0x6A90

/* per SD slot, 2 of them */
#define SD_READY        0x1D4A8                 /* 1 = in use */
#define SD_BUS          (0x1D4A8 + 0x10)        /* SdSDGetUHSMode, 0xE0205CD6 */
#define SD_ACCESS_MODE  (0x184A34 + 0x4C)       /* 88 bytes per slot; SdCARDGetSpeed, 0xE02312E6 */
#define SD_CLOCK        0x3DAE8                 /* same, 0xE06D5FE2 */

static uint32_t word(uint32_t base, int i)
{
    return *(volatile uint32_t *)(base + 4 * i);
}

FILE * r8_card_create(const char * filename)
{
    if (!filename || !filename[0])
        return 0;

    char path[FIO_MAX_PATH_LENGTH];
    if (filename[1] == ':') snprintf(path, sizeof(path), "%s", filename);
    else snprintf(path, sizeof(path), "%s:/%s", get_shooting_card()->drive_letter, filename);

    if ((unsigned)(path[0] - 'A') >= 3)
        return 0;

    FIO_RemoveFile(path);

    int fd = ((int (*)(const char *)) (FN_CREATE_SC | 1))(path);
    return (fd >= 3) ? (FILE *) fd : 0;
}

void r8_card_close(FILE * f)
{
    if (!f || (int) f < 3)
        return;

    int drive = get_shooting_card()->drive_letter[0] - 'A';
    if (drive < 0 || drive >= 3)
    {
        FIO_CloseFile(f);
        return;
    }

    ((int (*)(int, int)) (FN_CLOSE_SC | 1))((int) f, drive);
}

FILE * r8_card_end_of_data(FILE * f, const char * filename)
{
    r8_card_close(f);
    return FIO_OpenFile(filename, O_RDWR | O_SYNC);
}

int r8_card_text(char * buf, int size)
{
    /* MHz, names from the ROM: 0xE134BE24 */
    static const char * const clock[] = {
        "0.2", "24.4", "48.8", "65.0", "97.5", "111.4", "130.0", "156.0", "195.0", "0.2 (3.3 V)", "24.4 (3.3 V)", "48.8 (3.3 V)"
    };
    static const char * const type[] = { "SDHC", "SDXC", "VSC", "VPG130", "VPG400", "none" };
    if (!buf || size <= 1)
        return 0;

    int drive = get_shooting_card()->drive_letter[0] - 'A';
    int len = 0;
    int n = snprintf(buf, size, "card %s:", get_shooting_card()->drive_letter);
    if (n < 0) return 0;
    len += n;
    if (len >= size) return size - 1;

    for (int i = 0; i < 2; i++)
    {
        if (word(SD_READY, i) != 1) continue;
        uint32_t c = word(SD_CLOCK, i);
        n = snprintf(buf + len, size - len, " SD%d bus %d mode %d %s MHz;", i, word(SD_BUS, i),
                     *(volatile uint32_t *)(SD_ACCESS_MODE + 88 * i), c < COUNT(clock) ? clock[c] : "?");
        if (n < 0) break;
        len += n;
        if (len >= size) return size - 1;
    }
    if (drive >= 0 && drive < 3)
    {
        uint32_t t = word(SC_TYPE, drive);
        n = snprintf(buf + len, size - len, " class %s AU %d KB RU %d KB", t < COUNT(type) ? type[t] : "?",
                     word(SC_AU_BYTES, drive) / 1024, word(SC_RU_BYTES, drive) / 1024);
        if (n > 0)
        {
            len += n;
            if (len >= size) return size - 1;
        }
    }
    return len;
}
