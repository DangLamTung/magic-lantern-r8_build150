/* Shared low-level memory, barrier, and pointer sanity helpers for R8 1.5.0 modules.
 * Header-only, ARMv5TE-safe (no ARMv7 dmb/dsb mnemonics).
 */
#ifndef _R8_COMMON_MEM_H_
#define _R8_COMMON_MEM_H_

#include <stdint.h>

static inline void r8_dmb(void)
{
#if defined(__arm__) && !defined(R8_HOST_TEST)
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" : : "r"(zero) : "memory");
#elif defined(__GNUC__)
    __sync_synchronize();
#endif
}

static inline void r8_dsb(void)
{
#if defined(__arm__) && !defined(R8_HOST_TEST)
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(zero) : "memory");
#elif defined(__GNUC__)
    __sync_synchronize();
#endif
}

/* Safe 32-bit read supporting both 4-byte and 2-byte aligned addresses.
 * Avoids unaligned 32-bit LDR faults on ARMv5TE / Thumb-2 literal boundaries.
 */
static inline uint32_t r8_rd32(uintptr_t a)
{
    if ((a & 3u) == 0u) {
        return *(const volatile uint32_t *)a;
    }
    if ((a & 1u) == 0u) {
        uint32_t lo = *(const volatile uint16_t *)a;
        uint32_t hi = *(const volatile uint16_t *)(a + 2u);
        return lo | (hi << 16);
    }
    const volatile uint8_t *p = (const volatile uint8_t *)a;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t r8_rd16(uintptr_t a)
{
    if ((a & 1u) == 0u) {
        return *(const volatile uint16_t *)a;
    }
    const volatile uint8_t *p = (const volatile uint8_t *)a;
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

/* Conservative Canon EOS R8 1.5.0 RAM / ROM pointer validation. */
static inline int r8_plausible_ram_ptr(uint32_t p)
{
    return (p >= 0x00008000u && p < 0x20000000u && (p & 3u) == 0u);
}

static inline int r8_plausible_rom_ptr(uint32_t p)
{
    return (p >= 0xE0000000u && p < 0xE4000000u);
}

static inline int r8_plausible_ram_range(uint32_t p, uint32_t len)
{
    if (!r8_plausible_ram_ptr(p)) return 0;
    if (len > 0x20000000u - p) return 0;
    return 1;
}

static inline int r8_plausible_rom_range(uint32_t p, uint32_t len)
{
    if (!r8_plausible_rom_ptr(p)) return 0;
    if (len > 0xE4000000u - p) return 0;
    return 1;
}

#endif /* _R8_COMMON_MEM_H_ */
