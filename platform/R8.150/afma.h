/** AF micro-adjustment (AFMA) mapping for Canon EOS R8 1.5.0 (DIGIC X)
 *
 * Unlike DIGIC 4/5 ports, R8 does not keep the AFMA values in loose RAM globals
 * that Magic Lantern can point at directly. They live in one 17-byte block
 * inside Canon's AFMA context, and Canon ships dedicated accessors for it.
 *
 * Verified from ROM `gang100.bin` (1.5.0):
 *   GUI_SetAFMicroAdjustment   @ 0xE0826776   memcpy(ctx+0x98, in, 17); ctx+0xA8 = 2;
 *                                             prop_request_change(0x80040027, ctx+0x98, 17)
 *   GUI_GetAfMicroAdjustment   @ 0xE08267AE   memcpy(out, ctx+0x98, 17)
 *   GUI_GetAfMicroAdjustmentShift @ 0xE08268AA  out1 = ctx+0x9A, out2 = ctx+0x9B
 *   ctx  = *(uint32_t *)(*(uint32_t *)0x00015130 + 4)        (literal @0xE0826914)
 *   property id = literal @0xE0826918 (0x8004001B) + 12 = 0x80040027
 *
 * Byte map of the 17-byte block (ctx+0x98 .. ctx+0xA8):
 *   [0]  0x98  unknown / reserved
 *   [1]  0x99  AFMA mode            (0 = disabled, 1 = all lenses, 2 = per lens)
 *   [2]  0x9A  per-lens wide value
 *   [3]  0x9B  per-lens tele value
 *   [4]  0x9C  all-lenses value
 *   [5]  0x9D  unknown / reserved
 *   [6..10]    adjustment-shift group A (tag byte + 32-bit big-endian value)
 *   [11..15]   adjustment-shift group B
 *   [16] 0xA8  pending flag, set to 2 by Canon before it pushes the property
 *
 * Fields marked "reserved" are preserved: magiclantern seeds `afma_buf` from the
 * camera through PROP_HANDLER(PROP_AFMA) and always writes the whole 17 bytes back,
 * so unknown fields round-trip unchanged.
 */

#ifndef _afma_h_
#define _afma_h_

/* R8 has separate wide/tele values per lens (two entries per lens). */
#define CONFIG_AFMA_WIDE_TELE

/* MAGIC_LANTERN_MAX is +/-20 in 1/8-stop-ish steps on most bodies. The R8 menu
 * exposes -20..+20 as well, so keep the classic limit. */
#define CONFIG_AFMA_EXTENDED

/* PROP_AFMA (0x80040027) is defined in src/property.h, R8 block. */

/* Mirror of Canon's 17-byte AFMA block. Defined in platform/R8.150/afma-dx.c and
 * refreshed by PROP_HANDLER(PROP_AFMA) in src/afma.c. */
extern uint8_t afma_buf[17];

/* --- Direct Canon entry points (verified by disassembly of gang100.bin) -------
 * GUI_SetAFMicroAdjustment(buf17) @0xE0826776:
 *     memcpy(ctx+0x98, buf, 17); *(u8*)(ctx+0xA8) = 2; GUI_PushAfmParam(...)
 * GUI_GetAfMicroAdjustment(buf17)  @0xE08267AE:
 *     memcpy(buf, ctx+0x98, 17)
 * with ctx = *(u32*)(*(u32*)0x00015130 + 4).
 *
 * Calling these directly means AFMA needs NO property registration and NO
 * prop_request_change(), so it does not depend on CONFIG_PROP_REQUEST_CHANGE
 * and cannot disturb Canon's property table at boot. */
#define R8_GUI_SetAFMicroAdjustment  ((void (*)(const void *))(0xE0826776u | 1u))
#define R8_GUI_GetAfMicroAdjustment  ((void (*)(void *))(0xE08267AEu | 1u))

#define AFMA_MODE           (afma_buf[1])
#define AFMA_PER_LENS_WIDE  (afma_buf[2])
#define AFMA_PER_LENS_TELE  (afma_buf[3])
#define AFMA_ALL_LENSES     (afma_buf[4])

#endif
