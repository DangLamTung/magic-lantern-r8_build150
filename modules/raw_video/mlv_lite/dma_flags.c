/** Canon's DMA completion flags, safe for both CPU cores, see dma_flags.h. */

#include <dryos.h>
#include <stdio.h>
#include <string.h>
#include <patch.h>
#include "mlv_r8_internal.h"
#include "core_lock.h"
#include "dma_flags.h"

#define TAKE_FN         0xE085126Cu     /* int take(void) */
#define RESET_FN        0xE0851260u     /* void reset(int word) */
#define TAKEN           0x0016AE80u     /* uint32_t[64], 1 = taken */
#define WORDS           64

extern WEAK_FUNC(ret_0) int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);

static uint32_t old8[2] = { 0x2400B510u, 0xF956F7F4u };
static uint32_t new8[2] = { 0xF000F8DFu, 0 };       /* ldr.w pc, [pc, #0] and the address */
static struct patch hook = {
    .addr = (uint8_t *) TAKE_FN, .size = 8, .is_instruction = 1, .keep_rom_memtype = 1,
    .description = "mlv_lite: DMA flags for two CPU cores",
};
static int patched;
static volatile uint32_t taken_by[2], clashes, highest;

static int this_core(void)
{
    uint32_t id;
    asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(id));
    return id & 1;
}

static int take_word(void)
{
    uint32_t old_int = cli();
    volatile uint32_t *taken = (volatile uint32_t *) TAKEN;
    int core = this_core();
    for (;;)
    {
        for (uint32_t i = 0; i < WORDS; i++)
        {
            if (taken[i]) continue;
            if (!core_try_take(&taken[i]))
            {
                clashes++;
                continue;
            }
            taken_by[core]++;
            if (i > highest) highest = i;
            sei(old_int);
            ((void (*)(int)) (RESET_FN | 1))(i);
            return i;
        }
    }
}

int dma_flags_patch(int on)
{
    if (on == patched) return 0;
    if (!on)
    {
        unpatch_memory(TAKE_FN);
        patched = 0;
        return 0;
    }
    const volatile uint32_t *code = (const volatile uint32_t *) TAKE_FN;
    if (code[0] != old8[0] || code[1] != old8[1]) return -1;
    new8[1] = (uint32_t)(uintptr_t) &take_word;
    hook.old_values = (uint8_t *) old8;
    hook.new_values = (uint8_t *) new8;
    if (mmu_reserve_pages_for_patches(&hook, 1) || apply_patches(&hook, 1)) return -1;
    patched = 1;
    return 0;
}

void dma_flags_count(void)
{
    taken_by[0] = taken_by[1] = clashes = highest = 0;
    slots_lock.waited = crx_sync_lock.waited = 0;
}

int dma_flags_report(char *buf, int size)
{
    return snprintf(buf, size, "DMA flags: patch %s, taken on core 0 %d, core 1 %d, both at once %d, highest %d; "
                    "waited for the other core: slots %d, RAW buffers %d; locks %s\n",
                    patched ? "on" : "OFF", taken_by[0], taken_by[1], clashes, highest,
                    slots_lock.waited, crx_sync_lock.waited, core_lock_on ? "on" : "OFF");
}
