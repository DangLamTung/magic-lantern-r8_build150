/** \file
 * Function overrides needed for R8 1.4.0
 */
/*
 * Copyright (C) 2022 Magic Lantern Team
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#include <dryos.h>
#include <property.h>
#include <bmp.h>
#include <config.h>
#include <consts.h>
#include <lens.h>
#include <edmac.h>


extern int uart_printf(const char * fmt, ...);

/*
 * Partition tables stuff. Got inlined in new generations, but this is a pretty standard one.
 * Struct copied from bootflags.c as there's no header to include right now.
 */


struct chs_entry
{
    uint8_t head;
    uint8_t sector; //sector + cyl_msb
    uint8_t cyl_lsb;
}__attribute__((packed));

struct partition
{
    uint8_t  state;
    struct   chs_entry start;
    uint8_t  type;
    struct   chs_entry end;
    uint32_t start_sector;
    uint32_t size;
}__attribute__((aligned,packed));

struct partition_table
{
    uint8_t  state; // 0x80 = bootable
    uint8_t  start_head;
    uint16_t start_cylinder_sector;
    uint8_t  type;
    uint8_t  end_head;
    uint16_t end_cylinder_sector;
    uint32_t sectors_before_partition;
    uint32_t sectors_in_partition;
}__attribute__((packed));

void fsuDecodePartitionTable(void * partIn, struct partition_table * pTable){
    struct partition * part = (struct partition *) partIn;
    pTable->state      = part->state;
    pTable->type       = part->type;
    pTable->start_head = part->start.head;
    pTable->end_head   = part->end.head;
    pTable->sectors_before_partition = part->start_sector;
    pTable->sectors_in_partition     = part->size;

    //tricky bits - TBD
    pTable->start_cylinder_sector = 0;
    pTable->end_cylinder_sector   = 0;

    uart_printf("Bootflag: %02x\n", pTable->state);
    uart_printf("Type: %02x\n", pTable->type);
    uart_printf("Head start: %02x end %02x\n", pTable->start_head, pTable->end_head);
    uart_printf("Sector start: %08x size %08x\n", pTable->sectors_before_partition, pTable->sectors_in_partition);
    uart_printf("CS: Start %04x End %04x\n", pTable->start_cylinder_sector, pTable->end_cylinder_sector);
}

/** GUI **/
//see comments in stub.S
void gui_init_end(void){ }

//Not sure if all args are uint.
extern void gui_enqueue_message(uint32_t, uint32_t, uint32_t, uint32_t);
void GUI_Control(int bgmt_code, int obj, int arg, int unknown){
    gui_enqueue_message(0, bgmt_code, obj, arg);
}

// fake WINSYS_BMP_DIRTY_BIT_NEG
int winsys_bmp_dirty_bit_neg = 0;

void LoadCalendarFromRTC(struct tm *tm)
{
    _LoadCalendarFromRTC(tm, 0, 0, 16);
}

/* Exposure and white balance of the latest live view frame, from the results
 * Canon keeps per frame.  Without a published result the getters return
 * defaults, so check first. */
#define IMG_RESULT_AE_FRAME 0x11
#define IMG_RESULT_WB_GAIN  0x16
extern int img_result_can_read(int kind);
extern const int16_t *img_result_ae_frame(uint32_t frame);
extern const uint32_t *img_result_wb_gain(uint32_t frame);

int lens_get_live_iso(void)
{
    if (!lv || !img_result_can_read(IMG_RESULT_AE_FRAME)) return 0;
    const int16_t *ae = img_result_ae_frame(0);
    if (!ae) return 0;

    /* +0x14: Sv in 1/768 stop; Canon prints 3.125 * 2^(Sv/768) (0xe0463ad0) */
    int sv = ae[0x14 / 2];
    if (sv < 4 * 768 || sv > 18 * 768) return 0;        /* ISO 50 .. 819200 */
    return (int) roundf(3.125f * powf(2.0f, sv / 768.0f));
}

int lens_get_live_wb_gains(uint32_t *r, uint32_t *g, uint32_t *b)
{
    if (!lv || !img_result_can_read(IMG_RESULT_WB_GAIN)) return 0;
    const uint32_t *gain = img_result_wb_gain(0);
    if (!gain) return 0;

    uint32_t rggb[4];
    memcpy(rggb, gain, sizeof(rggb));
    for (int i = 0; i < 4; i++)
    {
        if (rggb[i] < 256 || rggb[i] > 16384) return 0; /* 1024 = 1.0 */
    }
    *r = rggb[0];
    *g = (rggb[1] + rggb[2]) / 2;
    *b = rggb[3];
    return 1;
}

/* Card and bus mode, as Canon's SD driver set it up (slot 0). Reads RAM only.
 * 0x1D4A8: driver ready, +0x10: UHS mode; 0x128EDC: +0xC manufacturer, +0xD name,
 * +0x1C / +0x20: UHS-II write / read duplex mode (filled in 0xe01a3012). */
int sd_card_mode_str(char *buf, int size)
{
    static const char * const duplex[] = { "full duplex", "half duplex" };
    const uint8_t *card = (const uint8_t *) 0x128EDC;
    uint32_t ready = MEM(0x1D4A8), uhs = MEM(0x1D4B8);
    uint32_t wr = MEM(0x128EF8), rd = MEM(0x128EFC);

    if (ready != 1) return snprintf(buf, size, "card: not ready");

    char name[6];
    for (int i = 0; i < 5; i++)
    {
        uint8_t c = card[0xD + i];
        name[i] = (c >= 32 && c < 127) ? c : '?';
    }
    name[5] = 0;

    if (uhs == 2 && wr < 2 && rd < 2)
        return snprintf(buf, size, "card: %s, maker %d, UHS-II, write %s, read %s", name, card[0xC], duplex[wr], duplex[rd]);
    return snprintf(buf, size, "card: %s, maker %d, UHS mode %d", name, card[0xC], uhs);
}

int get_task_info_by_id(int unknown_flag, int task_id, void *task_attr)
{
    // task_id is something like two u16s concatenated.  The flag argument,
    // present on D45 but not on D678 allows controlling if the task info request
    // uses the whole thing, or only the low half.
    //
    // ML calls with this set to 1, meaning task_id is used as is,
    // if 0, the high half is masked out first.
    //
    // D678 doesn't have the 1 option, we use the low half as index
    // to find the full value.
    /* task_id is an index into the task array; task_max is Canon's own limit
     * (DATA_PTR 0x4484). The old code indexed without any check, so a stale or
     * bogus id read far outside the array and then dereferenced it. */
    extern uint32_t task_max;
    uint32_t idx = (uint32_t)(task_id & 0xffff);
    if (!first_task || idx == 0 || idx >= task_max)
        return -1;
    struct task *task = first_task + idx;
    return _get_task_info_by_id(task->taskId, task_attr);
}

/** File I/O **/

/**
 * _FIO_GetFileSize returns now 64bit size in form of struct.
 * This probably should be integrated into fio-ml for CONFIG_DIGIC_VIII
 */
extern int _FIO_GetFileSize64(const char *, void *);
int _FIO_GetFileSize(const char * filename, uint32_t * size){
    uint32_t size64[2] = { 0, 0 };
    int code = _FIO_GetFileSize64(filename, &size64);
    /* Only publish a size when the call actually succeeded: the 64-bit getter
     * does not touch the output on failure, so the old code wrote stack garbage
     * into *size whenever the file was missing. */
    if (code == 0)
        *size = size64[0]; //return "lower" part
    return code;
}

/* ---------------------------------------------------------------------------
 * EDMAC API: NOT PORTED TO DIGIC X.
 *
 * R8 uses the Engine::MemoryToMemory path instead (src/edmac-memcpy-dx.c,
 * CONFIG_EDMAC_MEMCPY_DX); the classic DIGIC 4/5 EDMAC API below is only reached
 * by legacy modules (silent, raw_twk, lv_rec, selftest).
 *
 * These used to be silent no-ops, which meant a module could set up a DMA
 * transfer, "succeed", and move no data at all. silent.mo's lossless DNG path
 * was the first victim. Keeping them silent is worse than failing to link, but
 * the core build needs the symbols because the classic EDMAC .o is still on the
 * object list, so instead every call now prints ONE warning line naming the
 * function: the failure becomes visible on the console instead of invisible.
 *
 * If a module is ever ported properly, implement it via edmac-memcpy-dx.c and
 * delete the corresponding entry here.
 * ------------------------------------------------------------------------- */

static void edmac_not_portable(const char *fn)
{
    static uint32_t seen = 0;          /* one line per function, ever */

    /* bit per function: cheap dedup without a table */
    const char *p = fn;
    uint32_t bit = 1u;
    while (*p) { bit = (bit * 31u + (uint8_t)*p) & 0x1FFFFFFFu; p++; }
    if (seen & bit) return;
    seen |= bit;

    printf("EDMAC API NOT PORTED on DIGIC X: %s() did nothing\n", fn);
}

void SetEDmac(unsigned int channel, void *address, struct edmac_info *ptr, int flags)
{
    edmac_not_portable("SetEDmac");
}

void ConnectWriteEDmac(unsigned int channel, unsigned int where)
{
    edmac_not_portable("ConnectWriteEDmac");
}

void ConnectReadEDmac(unsigned int channel, unsigned int where)
{
    edmac_not_portable("ConnectReadEDmac");
}

void StartEDmac(unsigned int channel, int flags)
{
    edmac_not_portable("StartEDmac");
}

void AbortEDmac(unsigned int channel)
{
    edmac_not_portable("AbortEDmac");
}

void RegisterEDmacCompleteCBR(int channel, void (*cbr)(void*), void* cbr_ctx)
{
    edmac_not_portable("RegisterEDmacCompleteCBR");
}

void UnregisterEDmacCompleteCBR(int channel)
{
    edmac_not_portable("UnregisterEDmacCompleteCBR");
}

void RegisterEDmacAbortCBR(int channel, void (*cbr)(void*), void* cbr_ctx)
{
    edmac_not_portable("RegisterEDmacAbortCBR");
}

void UnregisterEDmacAbortCBR(int channel)
{
    edmac_not_portable("UnregisterEDmacAbortCBR");
}

void RegisterEDmacPopCBR(int channel, void (*cbr)(void*), void* cbr_ctx)
{
    edmac_not_portable("RegisterEDmacPopCBR");
}

void UnregisterEDmacPopCBR(int channel)
{
    edmac_not_portable("UnregisterEDmacPopCBR");
}

/* No ENGIO shadow memory on DIGIC X: MMIO is read and written directly.
 * Only the 0xDxxxxxxx range: anything else comes from legacy code (older
 * models' 0xC0Fxxxxx registers) and is most likely wrong here. */
void _EngDrvOut(uint32_t reg, uint32_t value)
{
    if (reg >> 28 == 0xD)
    {
        MEM(reg) = value;
    }
}

uint32_t shamem_read(uint32_t addr)
{
    return addr >> 28 == 0xD ? MEM(addr) : 0;
}

void _engio_write(uint32_t* reg_list)
{
    return;
}

unsigned int UnLockEngineResources(struct LockEntry *lockEntry)
{
    return 0;
}

// SRM doesnt, work, substitute those two.
struct memSuite * srm_malloc_suite(int num_requested_buffers)
{
    return 0; // always fail
}

void srm_free_suite(struct memSuite * suite)
{
    return;
}

// ErrCardForLVApp_handler DNE on R... maybe because it is always LV?
// We need only address of that handler so this should do.
void ErrCardForLVApp_handler()
{
    return;
}

struct LockEntry *CreateResLockEntry(uint32_t *resIds, uint32_t resIdCount)
{
    return 0;
}