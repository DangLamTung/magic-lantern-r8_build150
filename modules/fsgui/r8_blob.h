/*
 * r8_blob - build the 83,036-byte Canon EOS R8 1.5.0 PROP_PC_FLAVOR1_PARAM blob
 *           (User Def 1 Picture Style) out of a 17^3 RGB cube.
 *
 * This is the C twin of scripts/r8_bin_builder.py, written so the camera can do
 * the conversion itself: the Colour Creator dials a look, the engine bakes it to
 * 17^3, and this turns that into the blob fsgui already knows how to install.
 *
 * The format facts come from the R8 ROM (see scripts/r8_bin_builder.py for the
 * full derivation):
 *   u32[0] = 83,036                     base style id at +4 (0x86/0x87 rejected)
 *   name   32 B at +6                   sliders 4 x i32 at +0x28
 *   u16[0x48]=0x4C u16[0x4A]=0xFC       LUT flag u16[0x148] = 1
 *   four 19,652 B node tables at 0x014C / 0x4E10 / 0x9AD4 / 0xE798, each XOR
 *   encrypted with a different keystream offset (T3==T1, T4==T2), then a
 *   4,096 B half-scale 8-octant table at 0x1345C.
 *   node word = Cr[9:0] | Cb[19:10] | Y[29:20], idx = b*289 + g*17 + r
 *
 * The 252-byte tone block and the two header gaps cannot be reconstructed from
 * ROM, so they are inherited from a template blob (any film .BIN on the card).
 */
#ifndef R8_BLOB_H
#define R8_BLOB_H

#include <stdint.h>

#define R8_BLOB_SIZE   83036u
#define R8_BLOB_CUBE_N 17

/* Keystream sources. The camera reads them straight out of ROM; a host test
 * points them at the dump. Called once, before the first build. */
void r8_blob_keys_from_rom(void);
void r8_blob_keys_set(const uint8_t *k1 /*512 B*/, const uint8_t *k2 /*513 B*/);

/* Build `out` (R8_BLOB_SIZE bytes) from a template blob (`tpl`, same size) and a
 * 17^3 RGB cube, red fastest then green then blue, 3 bytes per node.
 * Returns 0 on success, negative on bad arguments. */
int r8_blob_build(uint8_t *out, const uint8_t *tpl, const char *name,
                  const uint8_t *cube);

/* Verify a built blob (keystream pinned, node bits, T3==T1, black/white). The
 * builder refuses to return a blob that fails this; exposed so a caller that
 * loaded one from the card can check it too. Returns 0 when OK. */
int r8_blob_validate(const uint8_t *blob);

#endif /* R8_BLOB_H */
