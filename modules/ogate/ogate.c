/** Open Gate prototype for Canon EOS R8 1.5.0 — ONE 4-byte instruction.
 *
 * Prima::ShootVsizeSetting.c has a pure lookup at 0xE0C9C0EA: (mode, subarg) ->
 * vertical-size constant. For mode 2 with subarg 6 it returns 4096, and that is
 * the only place the 4K-width value appears:
 *
 *   e0c9c108  cmp  r1, #6
 *   e0c9c10a  beq.n 0xE0C9C110
 *   e0c9c10c  mov  r4, r2          ; 3111
 *   e0c9c10e  b    0xE0C9C132
 *   e0c9c110  mov.w r4, #4096      ; <-- this instruction, 4 bytes: 4F F4 80 54
 *
 * This module rewrites only those 4 bytes (imm8 of the MOVW), through the
 * multi-page MMU pool, and prints the lookup result before and after so the
 * effect is measurable on the camera. Nothing else is touched.
 *
 * Deliberately tiny blast radius: earlier attempts that patched the whole
 * 6000x3368 JPEG size set (18 words across two ROM pages) hung the camera in
 * ImgScheStateShootNormal.c:1350, because the DIGIC X coupled tables
 * (sensor blob / MemoryNavigator / SAP / develop / encoder) disagreed.
 */

#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <patch.h>
#include <property.h>
#include <propvalues.h>
#include <stdio.h>
#include <string.h>
#include <fio-ml.h>

/* src/patch_mmu.h is not visible to module builds, declare what we need. */
extern int mmu_reserve_pages_for_patches(const struct patch *patches, uint32_t count);
extern uint32_t mmu_patch_max_irqoff_us;

#define OG_INSN_ADDR   0xE0C9C110u   /* mov.w r4, #4096 */
#define OG_INSN_OLD    0x5480F44Fu   /* little-endian u32 of "4F F4 80 54" */
#define OG_LOOKUP      0xE0C9C0EAu   /* int vsize(int mode, int subarg) */

static CONFIG_INT("ogate.value", og_value, 5440);
/* 3840 wide at the sensor's native 3:2 => 2560 tall. 2736 was an earlier
 * experiment value; 2560 is the actual open gate target (matches R6's 3840x2560). */
static CONFIG_INT("ogate.th", og_th, 2560);
/* Which 3840x2160 record to rewrite: -1 = all seven (the original shotgun, kept
 * as default), or a single index 7..13. Each record carries a different video
 * code (97/96/95/94/193/93/316), so one run per record isolates which code the
 * current 4K mode really uses - without touching the other six. */
static CONFIG_INT("ogate.rec", og_rec, -1);
/* 0 = keep the scaler input window stock (3375 rows, full-frame stretch).
 * 1 = widen it to 4000 rows (only useful once the sensor reads 4000 rows). */
static CONFIG_INT("ogate.inh", og_inh, 0);
/* Video Aspect Ratio preset for 3840-wide movie recording:
 *   0 = 3:2 Open Gate (3840x2560)
 *   1 = 1.90:1 DCI (3840x2024)
 *   2 = 2.00:1 Univisium (3840x1920)
 *   3 = 2.39:1 CinemaScope (3840x1608)
 *   4 = 2.70:1 XPan Video (3840x1424) */
static CONFIG_INT("ogate.video_ar", og_video_ar, 0);
/* NOT a config: the patches only live in the remapped RAM page, so it is gone
 * after a reboot and must never be loaded as "already applied". */
static int og_applied;

static char ogate_msg[64] = "idle";

/* ceil(a/b) helper inside Prima::ShootVsizeSetting.c */
static int ogate_ceil_div(int a, int b)
{
    int (*fn)(int, int) = (int (*)(int, int))(0xE0C9BD7C | 1u);
    return fn(a, b);
}

static void ogate_log(const char *s);

/* Keep every log block self-labelled, like ogprobe does: without this the log
 * cannot say which shooting mode a measurement belongs to. */
static void ogate_mode_line(void)
{
    char b[160];
    snprintf(b, sizeof(b), "mode: movie=%d shooting=%d video res=%d fps=%d crop=%d lv=%d\n",
             is_movie_mode() ? 1 : 0, shooting_mode,
             video_mode_resolution, video_mode_fps, video_mode_crop, lv_dispsize);
    ogate_log(b);
}

static int ogate_vsize(int mode, int subarg)
{
    int (*fn)(int, int) = (int (*)(int, int))(OG_LOOKUP | 1u);
    return fn(mode, subarg);
}

extern void dcache_clean(uint32_t addr, uint32_t size);
extern void dcache_clean_multicore(uint32_t addr, uint32_t size);

static void ogate_clean_ram_range(uint32_t addr, uint32_t size)
{
    /* Uncached DRAM aliases (0x4xxxxxxx) bypass D-cache; clean cached RAM. */
    if ((addr & 0x40000000u) == 0 && size != 0u)
    {
        dcache_clean(addr, size);
        dcache_clean_multicore(addr, size);
    }
}

static void ogate_clean_ram_u32(uint32_t addr)
{
    ogate_clean_ram_range(addr, 4u);
}

/* Encode "movw Rd, #imm" -> little-endian u32. */
static uint32_t ogate_encode_movw(uint32_t rd, uint32_t imm)
{
    uint32_t imm4 = (imm >> 12) & 0xFu;
    uint32_t i    = (imm >> 11) & 0x1u;
    uint32_t imm3 = (imm >> 8) & 0x7u;
    uint32_t imm8 = imm & 0xFFu;
    uint16_t hw1  = (uint16_t)(0xF240u | (i << 10) | imm4);
    uint16_t hw2  = (uint16_t)((imm3 << 12) | (rd << 8) | imm8);
    return ((uint32_t)hw2 << 16) | hw1;
}

static char ogate_buf[16384];

static void ogate_log(const char *s)
{
    size_t used = strlen(ogate_buf);
    FILE *f;
    if (used + strlen(s) + 1 >= sizeof(ogate_buf))
    {
        /* Never silently drop the rest of the run (this hid the aspect lines in
         * round 114): roll the buffer over and leave a visible marker. */
        static const char mark[] = "log truncated, continuing\n";
        size_t m = sizeof(mark) - 1;
        memcpy(ogate_buf, mark, m);
        ogate_buf[m] = '\0';
        used = m;
    }
    memcpy(ogate_buf + used, s, strlen(s) + 1);
    f = FIO_CreateFile("ML/LOGS/OGATE.LOG");
    if (!f) return;
    FIO_WriteFile(f, ogate_buf, (int)strlen(ogate_buf));
    FIO_CloseFile(f);
}


/* ---- Canon Aspect API test (rounds 101-107) ---------------------------
 * R8 firmware ships the setter itself:
 *   int lv_set_multi_aspect(int *aspect)   @ 0xE07231EC
 *     asm: ldr r0,[r0]; cmp r0,#16; bcs return 0;
 *          r0 = *(0xE0723514) = 0x80040054 (PROP_IMAGE_ASPECT_RATIO)
 *          r1 = &value; r2 = 4; bl property_write(0xE085AFDE)
 * Reading the live property back proves whether the Canon path accepted it.
 * Low risk: it goes through PropMgr exactly like the camera's own menu does.
 * The 16:9 slot is 7 (canon-r5-mod uses the same property and slot).
 */
#define OG_FN_LV_SET_MULTI_ASPECT 0xE07231ECu
#define OG_PROP_IMAGE_ASPECT      0x80040054u
#define OG_FN_PROP_GET            0xE085B5FAu   /* (prop, &ptr, &len) -> rc */

static CONFIG_INT("ogate.aspect", og_aspect, 7);
/* Live View 3:2 full-screen display window (.data RAM, 0 ROM slots).
 * Expands the 16:9 letterbox display rows (0x00022B84 LCD, 0x00022D64 EVF1,
 * 0x00022F44 EVF2) to full 3:2 (900x600 / 1024x682) when Open Gate is ON. */
static CONFIG_INT("ogate.lvfull", og_lvfull, 1);
/* Optional H.264 level bump (patch #6, experimental, default OFF).
 * 3840x2560 is 38400 macroblocks/frame, above MaxFS 36864 of level 5.1/5.2, so
 * the standard requires level >= 6.0 (MaxFS 139264). Set ogate.lvl to the target
 * level idc (e.g. 61) to raise every level-51/52 encoder record to it. */
static CONFIG_INT("ogate.lvl", og_lvl, 0);
/* Direction A (R6 OG_LVCAP style): how 4K 24/25/30p (row 13) gets its 3:2 readout.
 *   0 = remap 0xE1393CD0 row13 slot 6->0 + daf_mode 4->2 without timing bump
 *   1 = same + timing T0/T4 bump (required default: slot 0 + daf_mode=2 sets
 *       D2413064 = 1235 > stock T_2 = 1174, so T_2/T_5 = 1330/12840 is mandatory)
 *   2 = legacy: edit Slot #6 CMOS/DIGIC RAM blobs (sblob) */
static CONFIG_INT("ogate.slot_mode", og_slot_mode, 1);

static int ogate_prop_get(uint32_t prop, void **ptr, uint32_t *len)
{
    typedef int (*t)(uint32_t, void **, uint32_t *);
    return ((t)(OG_FN_PROP_GET | 1u))(prop, ptr, len);
}

/* Returns the live aspect value, or -1 when the property is absent. */
static int ogate_aspect_read(void)
{
    void *ptr = 0;
    uint32_t len = 0;
    int rc = ogate_prop_get(OG_PROP_IMAGE_ASPECT, &ptr, &len);
    if (rc != 0 || !ptr || len < 4) return -1;
    return (int)(*(volatile uint32_t *)((uint32_t)ptr & ~0x40000000u));
}

static void ogate_aspect_test(void *priv, int delta)
{
    char b[200];
    int before = ogate_aspect_read();
    int want = og_aspect;
    int after;
    typedef int (*set_t)(int *);
    int vr;

    (void)priv; (void)delta;
    if (want < 0 || want > 15)
    {
        snprintf(ogate_msg, sizeof(ogate_msg), "aspect %d out of 0..15", want);
        return;
    }
    vr = ((set_t)(OG_FN_LV_SET_MULTI_ASPECT | 1u))(&want);
    after = ogate_aspect_read();
    snprintf(b, sizeof(b),
             "aspect: before=%d want=%d returned=%d after=%d\n",
             before, want, vr, after);
    ogate_log(b);
    snprintf(ogate_msg, sizeof(ogate_msg), "aspect %d -> %d", before, after);
}



/* ---- Layer 6: playback size index (round 121) -------------------------
 * R8's MVP_GetMovieSize is at 0xE0B195BA (reached from FA_MVP_GetMovieSize
 * 0xE013F094 by a tail call). It classifies the clip from the player object:
 *
 *   e0b195c4  ldr.w r1,[r0,#0xA90]   ; width
 *   e0b195c8  cmp.w r1,#3840
 *   e0b195cc  beq   3840_case
 *   e0b195ce  cmp.w r1,#1920
 *   e0b195d2  beq   1920_case
 *   3840_case:
 *   e0b195d6  ldr.w r1,[r0,#0xA94]   ; height
 *   e0b195da  cmp.w r1,#2160         ; ONLY 2160 is accepted
 *   e0b195de  bne   done             ; <-- this is what we neutralise
 *   e0b195e0  movs  r4,#1            ; UHD index
 *
 * canon-r5-mod does the same thing on R6 ("playback size index maps 3840 x any
 * height to the UHD index", og_pb_words 0xE04EFB84/B98). Patching the 4 bytes at
 * 0xE0B195DC turns `bne` (0xD1xx) into `b` (0xE0xx) while keeping the cmp.w low
 * half, so a 3840-wide clip of ANY height - e.g. the open gate 3840x2560 - is
 * classified as UHD instead of failing the height check.
 * The 1920 branch is already harmless: its `bne` has offset 0 (no-op).
 */
#define OG_PB_SIZEIDX_ADDR 0xE0B195DCu
#define OG_PB_SIZEIDX_OLD  0xD1076F07u   /* cmp.w low half + bne.n +7 (skip the accept) */
/* The stock branch SKIPS the acceptance: `bne` jumps to 0xE0B195F0 where r4 is
 * still -1 (reject). Round 121 turned it into `b.n` (0xE007...), which jumps there
 * UNCONDITIONALLY and so rejected even a stock 3840x2160 clip. The fix is a NOP:
 * the `cmp.w` stays for reference and `movs r4,#1` always runs, so 3840 x ANY
 * height is accepted. Verified with objdump:
 *   e0b195da  f5b1 6f07  cmp.w r1,#2160
 *   e0b195de  d107       bne.n 0xe0b195f0   <-- stock: skip accept
 *   e0b195e0  2401       movs  r4,#1        <-- acceptance
 *   e0b195e2  e005       b.n   0xe0b195f0
 * New word keeps the cmp.w low half 0x6F07 and makes 0xDE = 0xBF00 (nop). */
#define OG_PB_SIZEIDX_NEW  0xBF006F07u   /* cmp.w low half + nop */
/* MovieDS::MovPlayer.c @ 0xE0B15C98 (same 0xE0B10000 page -> 0 extra MMU pages):
 * After bl mvpCheckCompatiTable, force the OK branch (beq -> b.n 0xe0b15caa) so
 * non-2160 heights (2560/1608/1424) and >120 Mbps bitrates pass compatibility check. */
#define OG_PB_COMPATI_OK_ADDR  0xE0B15C98u
#define OG_PB_COMPATI_OK_OLD   0xD00607C0u   /* lsls r0,r0,#31; beq.n +6 */
#define OG_PB_COMPATI_OK_NEW   0xE00607C0u   /* lsls r0,r0,#31; b.n   +6 */
/* MovieDS::MovPlayer.c:5203 MVP_GetMovieSizeIndex (same 0xE0B10000 page -> 0 extra MMU pages):
 *   0xE0B19EB6: cmp r1,r2 (2160); beq 0xe0b19eca; else ASSERT(5203) -> CRASH73.LOG!
 *   Turn beq into unconditional b.n 0xe0b19eca (movs r4,#3) so 3840 x ANY passes. */
#define OG_PB_SZIDX2_ADDR      0xE0B19EB6u
#define OG_PB_SZIDX2_OLD       0xD0074291u   /* cmp r1,r2; beq.n +7 */
#define OG_PB_SZIDX2_NEW       0xE0074291u   /* cmp r1,r2; b.n   +7 */

static int og_pbidx_applied;

static void ogate_sizeindex_apply(void *priv, int delta)
{
    struct patch p[3];
    char b[200];
    int rc, rc_res;
    uint32_t h  = *(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
    uint32_t ck = *(volatile uint32_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR;
    uint32_t s2 = *(volatile uint32_t *)(uintptr_t)OG_PB_SZIDX2_ADDR;

    (void)priv; (void)delta;
    if (og_pbidx_applied) { NotifyBox(2500, "OG: size index already patched"); return; }
    ogate_mode_line();

    if (h != OG_PB_SIZEIDX_OLD || ck != OG_PB_COMPATI_OK_OLD || s2 != OG_PB_SZIDX2_OLD)
    {
        snprintf(b, sizeof(b), "pbidx: stock mismatch @5DC=0x%08X @C98=0x%08X @EB6=0x%08X\n",
                 (unsigned)h, (unsigned)ck, (unsigned)s2);
        ogate_log(b);
        NotifyBox(4000, "OG pbidx: word not stock");
        return;
    }
    memset(p, 0, sizeof(p));
    p[0].addr            = (uint8_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
    p[0].old_value       = OG_PB_SIZEIDX_OLD;
    p[0].new_value       = OG_PB_SIZEIDX_NEW;
    p[0].size            = 4;
    p[0].is_instruction  = 1;
    p[0].keep_rom_memtype = 1;
    p[0].description     = "ogate playback size index any height";

    p[1].addr            = (uint8_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR;
    p[1].old_value       = OG_PB_COMPATI_OK_OLD;
    p[1].new_value       = OG_PB_COMPATI_OK_NEW;
    p[1].size            = 4;
    p[1].is_instruction  = 1;
    p[1].keep_rom_memtype = 1;
    p[1].description     = "ogate playback compati bypass";

    p[2].addr            = (uint8_t *)(uintptr_t)OG_PB_SZIDX2_ADDR;
    p[2].old_value       = OG_PB_SZIDX2_OLD;
    p[2].new_value       = OG_PB_SZIDX2_NEW;
    p[2].size            = 4;
    p[2].is_instruction  = 1;
    p[2].keep_rom_memtype = 1;
    p[2].description     = "ogate playback sizeindex2 skip assert";

    rc_res = mmu_reserve_pages_for_patches(p, 3);
    rc     = apply_patches(p, 3);
    snprintf(b, sizeof(b), "pbidx apply rc_res=%d rc=%d now=0x%08X ck=0x%08X s2=0x%08X\n",
             rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_COMPATI_OK_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SZIDX2_ADDR);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_pbidx_applied = 1;
        NotifyBox(4000, "OG pbidx: 3840 x any -> UHD");
    }
    else
    {
        NotifyBox(3500, "OG pbidx failed rc=0x%x", (unsigned)rc);
    }
}


/* ---- M5: encoder size classifier (round 130) -------------------------
 * 0xE05ADA50 maps an encoder width to the matching height:
 *   cmp #1920 ; mov r1,#1080 ; ... lsls r1,#1 (=2160) ; cmp #3840 -> 0xE05ADABC
 * and the 3840 branch is:
 *   e05adabc 428e      cmp  r6, r1        ; r6 = height, r1 = 2160
 *   e05adabe d10e      bne  0xe05adade    ; <-- anything but 2160 is REJECTED
 *   e05adac0 2003      movs r0, #3       ; size index 3 (UHD)
 * R6's equivalent (0xE03B85AC, stock 0x2703D10D {bne,movs r7,#3}) was patched the
 * same way. Turning `bne` into `nop` makes 3840 x ANY height take index 3, which
 * is what a 3840x2560 open gate clip needs.
 */
#define OG_ENC_CLASS_ADDR  0xE05ADABCu
#define OG_ENC_CLASS_OLD   0xD10E428Eu   /* cmp r6,r1 ; bne (reject) */
#define OG_ENC_CLASS_NEW   0xBF00428Eu   /* cmp r6,r1 ; nop  (accept any height) */

static int og_enccls_applied;

static void ogate_encsize_apply(void *priv, int delta)
{
    struct patch p;
    char b[200];
    int rc, rc_res;
    uint32_t h = *(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR;

    (void)priv; (void)delta;
    if (og_enccls_applied) { NotifyBox(2500, "OG: enc class already patched"); return; }
    ogate_mode_line();

    if (h != OG_ENC_CLASS_OLD)
    {
        snprintf(b, sizeof(b), "enccls: @0x%08X is 0x%08X not 0x%08X - refused\n",
                 OG_ENC_CLASS_ADDR, (unsigned)h, (unsigned)OG_ENC_CLASS_OLD);
        ogate_log(b);
        NotifyBox(4000, "OG enccls: word not stock");
        return;
    }
    memset(&p, 0, sizeof(p));
    p.addr            = (uint8_t *)(uintptr_t)OG_ENC_CLASS_ADDR;
    p.old_value       = OG_ENC_CLASS_OLD;
    p.new_value       = OG_ENC_CLASS_NEW;
    p.size            = 4;
    p.is_instruction  = 1;
    p.keep_rom_memtype = 1;
    p.description     = "ogate encoder size class 3840 x any";

    rc_res = mmu_reserve_pages_for_patches(&p, 1);
    rc     = apply_patches(&p, 1);
    snprintf(b, sizeof(b), "enccls apply rc_res=%d rc=%d now=0x%08X\n",
             rc_res, rc, (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_enccls_applied = 1;
        NotifyBox(4000, "OG enccls: 3840 x any -> UHD");
    }
    else
    {
        NotifyBox(3500, "OG enccls failed rc=0x%x", (unsigned)rc);
    }
}


/* ---- R1/MS: OutImageSize height (round 146) ----------------------------
 * 0xE1F64724 is Canon's per-mode OutImageSize table, 16-byte records {W,H,0,0},
 * indexed by COL[mode] (table 0xE138DFE4). Proven in round 144: the reader at
 * 0xE03900AC logs "OutImageSize[%d:%d:%d]" and defaults to movw r1,#6192 /
 * movw r0,#4120 - i.e. 4120 IS the full-sensor output height (4000 image + OB).
 *
 *   col  6 (mode 55/56) : rec 0xE1F64784  W=6192  H=3496  (16:9 readout)
 *   col 13 (mode 54)    : rec 0xE1F647F4  W=6192  H=3496  (16:9 readout)
 *   col 12 (mode 58)    : rec 0xE1F647E4  W=6192  H=4120  (full height, stock ref)
 *
 * Raising H to 4120 is the smallest possible Open Gate lever: two data words,
 * no code and no mode->col table touched. Stock-checked and revertible.
 */
#define OG_IMGH_COL6_ADDR  0xE1F64788u
#define OG_IMGH_COL13_ADDR 0xE1F647F8u
#define OG_IMGH_STOCK      3496u
#define OG_IMGH_FULL       4120u

static int og_imgh_applied;

static void ogate_imgsize_apply(void *priv, int delta)
{
    struct patch p[2];
    char b[220];
    uint32_t h6, h13;
    int rc, rc_res, n = 0;

    (void)priv; (void)delta;
    if (og_imgh_applied) { NotifyBox(2500, "OG: image size already patched"); return; }
    ogate_mode_line();

    h6  = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
    h13 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
    snprintf(b, sizeof(b), "imgsize stock: col6=0x%08X col13=0x%08X (want 0x%08X)\n",
             (unsigned)h6, (unsigned)h13, (unsigned)OG_IMGH_STOCK);
    ogate_log(b);

    memset(p, 0, sizeof(p));
    if (h6 == OG_IMGH_STOCK)
    {
        p[n].addr = (uint8_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
        p[n].old_value = OG_IMGH_STOCK;
        p[n].new_value = OG_IMGH_FULL;
        p[n].size = 4;
        p[n].is_instruction = 0;
        p[n].keep_rom_memtype = 1;
        p[n].description = "ogate OutImageSize col6 full height";
        n++;
    }
    if (h13 == OG_IMGH_STOCK)
    {
        p[n].addr = (uint8_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
        p[n].old_value = OG_IMGH_STOCK;
        p[n].new_value = OG_IMGH_FULL;
        p[n].size = 4;
        p[n].is_instruction = 0;
        p[n].keep_rom_memtype = 1;
        p[n].description = "ogate OutImageSize col13 full height";
        n++;
    }
    if (n == 0)
    {
        ogate_log("imgsize: no word was stock - refused\n");
        NotifyBox(4000, "OG imgsize: words not stock");
        return;
    }

    rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
    rc     = apply_patches(p, (unsigned)n);
    snprintf(b, sizeof(b), "imgsize apply n=%d rc_res=%d rc=%d now: 0x%08X 0x%08X\n",
             n, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_imgh_applied = 1;
        NotifyBox(4000, "OG imgsize: %d word(s) -> %d", n, (int)OG_IMGH_FULL);
    }
    else
    {
        NotifyBox(3500, "OG imgsize failed rc=0x%x", (unsigned)rc);
    }
}


/* ---- R149/R150: sensor readout window (round 151) ---------------------
 * 0xE1034920 is Canon's per-mode sensor readout window table, 64-byte blocks.
 * Each of the three words at +0x30/+0x34/+0x38 decodes as {u16 W, u16 H}
 * (verified over 16 blocks: every one yields a sane aspect ratio, W<=6000,
 * H<=4000). Block 2 (0xE10349A0) is the 16:9 movie window and block 0 is the
 * full 3:2 window with the SAME width:
 *
 *   blk0 @0xE1034920: w1=(5832,4000) w2=(5400,4000)   <- 3:2 full, already exists
 *   blk2 @0xE10349A0: w1=(5832,3368) w2=(5400,3368)   <- 16:9 movie
 *
 * Everything else in blk0 and blk2 is identical, so raising blk2's two heights
 * from 3368 to 4000 turns the movie window into the full 3:2 window. Width is
 * untouched. Stock-checked, revertible, RAM-only (no flash write).
 */
#define OG_SENWIN_W1_ADDR 0xE10349D0u
#define OG_SENWIN_W2_ADDR 0xE10349D4u
#define OG_SENWIN_W1_OLD  0x0D2816C8u   /* {5832,3368} */
#define OG_SENWIN_W1_NEW  0x0FA016C8u   /* {5832,4000} */
#define OG_SENWIN_W2_OLD  0x0D281518u   /* {5400,3368} */
#define OG_SENWIN_W2_NEW  0x0FA01518u   /* {5400,4000} */

static int og_senwin_applied;
/* Set once the live RAM values are managed (patch #9/#10); drives the 1 Hz re-apply. */
static int og_live_armed;

static void ogate_senwin_apply(void *priv, int delta)
{
    struct patch p[2];
    char b[220];
    uint32_t w1, w2;
    int rc, rc_res, n = 0;

    (void)priv; (void)delta;
    if (og_senwin_applied) { NotifyBox(2500, "OG: sensor window already patched"); return; }
    ogate_mode_line();

    w1 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
    w2 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
    snprintf(b, sizeof(b), "senwin stock: w1=0x%08X w2=0x%08X (want 0x%08X/0x%08X)\n",
             (unsigned)w1, (unsigned)w2,
             (unsigned)OG_SENWIN_W1_OLD, (unsigned)OG_SENWIN_W2_OLD);
    ogate_log(b);

    memset(p, 0, sizeof(p));
    if (w1 == OG_SENWIN_W1_OLD)
    {
        p[n].addr = (uint8_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
        p[n].old_value = OG_SENWIN_W1_OLD;
        p[n].new_value = OG_SENWIN_W1_NEW;
        p[n].size = 4;
        p[n].keep_rom_memtype = 1;
        p[n].description = "ogate sensor window w1 3368->4000";
        n++;
    }
    if (w2 == OG_SENWIN_W2_OLD)
    {
        p[n].addr = (uint8_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
        p[n].old_value = OG_SENWIN_W2_OLD;
        p[n].new_value = OG_SENWIN_W2_NEW;
        p[n].size = 4;
        p[n].keep_rom_memtype = 1;
        p[n].description = "ogate sensor window w2 3368->4000";
        n++;
    }
    if (n == 0)
    {
        ogate_log("senwin: no word was stock - refused\n");
        NotifyBox(4000, "OG senwin: words not stock");
        return;
    }

    rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
    rc     = apply_patches(p, (unsigned)n);
    snprintf(b, sizeof(b), "senwin apply n=%d rc_res=%d rc=%d now: 0x%08X 0x%08X\n",
             n, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_senwin_applied = 1;
        NotifyBox(4000, "OG senwin: %d word(s) -> 4000 rows", n);
    }
    else
    {
        NotifyBox(3500, "OG senwin failed rc=0x%x", (unsigned)rc);
    }
}

static void ogate_apply(void *priv, int delta)
{
    struct patch p;
    char b[256];
    int before, after, rc, rc_res;
    uint32_t enc = ogate_encode_movw(4u, (uint32_t)og_value);
    (void)priv;
    (void)delta;

    if (og_applied)
    {
        NotifyBox(2500, "OG: already applied (reboot to clear)");
        return;
    }
    if (enc == 0 || (enc & 0xFFFF) != (0xF240u | (((og_value >> 11) & 1) << 10) | ((og_value >> 12) & 0xF)))
    {
        NotifyBox(3000, "OG: value 0x%x not encodable", og_value);
        return;
    }

    ogate_mode_line();
    before = ogate_vsize(2, 6);

    memset(&p, 0, sizeof(p));
    p.addr          = (uint8_t *)(uintptr_t)OG_INSN_ADDR;
    p.old_value     = OG_INSN_OLD;
    p.new_value     = enc;
    p.size          = 4;
    p.is_instruction = 1;
    p.keep_rom_memtype = 1;
    p.description   = "ogate vsize constant";

    rc_res = mmu_reserve_pages_for_patches(&p, 1);
    rc     = apply_patches(&p, 1);
    after  = ogate_vsize(2, 6);

    snprintf(b, sizeof(b),
             "apply rc_res=%d rc=%d old_insn=0x%08X new_insn=0x%08X target=%d vsize %d -> %d irqoff=%dus\n",
             rc_res, rc, (unsigned)OG_INSN_OLD, (unsigned)enc, og_value,
             before, after, (int)mmu_patch_max_irqoff_us);
    ogate_log(b);

    if (rc == E_PATCH_OK)
    {
        og_applied = 1;
        snprintf(ogate_msg, sizeof(ogate_msg), "on (%d -> %d)", before, after);
        NotifyBox(4000, "OG vsize: %d -> %d\n(reboot to clear)", before, after);
    }
    else
    {
        snprintf(ogate_msg, sizeof(ogate_msg), "fail rc=%d", rc);
        NotifyBox(3500, "OG patch failed rc=0x%x", (unsigned)rc);
    }
}

/* ------------------------------------------------------------------ *
 * Second, independent experiment: the movie recording-size table.
 *
 * 0xE1F80BAC holds 41 records of 20 bytes  {width, height, code, idx, idx}.
 * Records 7..13 are the 3840x2160 (4K UHD) family; records 0..6 are 4096x2160.
 * This rewrites the HEIGHT of the 3840x2160 records so one hardware run can
 * answer "does the encoder read its frame height from this table?". The table
 * is inside page 0xE1F80000, already in the MMU remap set.
 * ------------------------------------------------------------------ */
/* R171: the four scaler records that map 6000 wide -> 3840 wide.
 * Shape: { outW, inW, outH, inH-1 } = { 3840, 6000, 2160, 3374 }.
 * 6000 x 3375 -> 3840 x 2160. No static pointer exists to them (the cluster is
 * reached through a dynamic base), so they are REPORTED ONLY until a hardware
 * run proves they are the live source. */
#define OG_SCALER_R0  0xE22CAB9Cu
#define OG_SCALER_R1  0xE22CAC0Cu
#define OG_SCALER_R2  0xE22DA668u
#define OG_SCALER_R3  0xE22DA738u

struct og_ae_cell { uint32_t addr, stock, val; };
static int ogate_apply_cells(const struct og_ae_cell *cells, int count,
                             const char *desc, uint32_t *out_addrs,
                             int *out_n, int *rc_res_out, int is_insn);
static void ogate_unpatch_addrs(const uint32_t *addrs, int n);

#define OG_TBL_BASE   0xE1F80BACu
#define OG_TBL_STRIDE 20u
#define OG_TBL_FIRST  7          /* first 3840x2160 record */
#define OG_TBL_COUNT  7          /* 7 of them */

static uint32_t og_tbl_paddrs[OG_TBL_COUNT];
static int og_tbl_np;
static int og_tbl_applied;

static void ogate_table_apply(void *priv, int delta)
{
    struct og_ae_cell cells[OG_TBL_COUNT];
    char b[256];
    int i, rc, rc_res = 0, row_count = 0;
    (void)priv;
    (void)delta;

    if (og_tbl_applied)
    {
        NotifyBox(2500, "OG: table already patched");
        return;
    }

    ogate_mode_line();
    /* The menu clamps og_th to 480..4320, but a hand-written OGATE.CFG (or a file
     * from an older build) is not clamped: writing an absurd height into the
     * 3840x2160 records would corrupt the size table. Clamp before use. */
    if (og_th < 480 || og_th > 4320)
    {
        int clamped = og_th < 480 ? 480 : 4320;
        snprintf(b, sizeof(b), "table: ogate.th=%d out of 480..4320, clamped to %d\n",
                 og_th, clamped);
        ogate_log(b);
        og_th = clamped;
    }
    memset(cells, 0, sizeof(cells));
    /* A hardware run left ogate.rec = 0 in ML/SETTINGS/ogate.cfg, which aborted the
     * whole 4K table patch ("out of range 7..13") even though the user asked for
     * all seven records. Anything outside the record window now means "all". */
    if (og_rec != -1 && (og_rec < (int)OG_TBL_FIRST ||
                         og_rec >= (int)(OG_TBL_FIRST + OG_TBL_COUNT)))
    {
        ogate_log("table: ogate.rec outside 7..13, treating as all (-1)\n");
        og_rec = -1;
    }
    for (i = 0; i < OG_TBL_COUNT; i++)
    {
        uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
        if (og_rec != -1 && (int)(OG_TBL_FIRST + i) != og_rec)
        {
            snprintf(b, sizeof(b), "table: skip rec[%d] (ogate.rec=%d)\n",
                     OG_TBL_FIRST + i, og_rec);
            ogate_log(b);
            continue;
        }
        uint32_t h   = *(volatile uint32_t *)(rec + 4);
        /* Never write a record whose height is not the stock 2160: a second
         * apply, a different firmware or a half-reverted table must not be
         * silently overwritten. Refuse the whole batch instead. */
        if (h != 2160u || *(volatile uint32_t *)(rec + 0) != 3840u)
        {
            snprintf(b, sizeof(b),
                     "table: rec[%d] @0x%08X is %d x %d, expected 3840 x 2160 - refused\n",
                     OG_TBL_FIRST + i, (unsigned)rec,
                     (int)*(volatile uint32_t *)(rec + 0), (int)h);
            ogate_log(b);
            NotifyBox(4000, "OG table: record %d not stock", OG_TBL_FIRST + i);
            return;
        }
        cells[row_count].addr  = rec + 4u;
        cells[row_count].stock = h;
        cells[row_count].val   = (uint32_t)og_th;
        row_count++;
        snprintf(b, sizeof(b), "  rec[%d] @0x%08X: %d -> %d\n",
                 OG_TBL_FIRST + i, (unsigned)(rec + 4), (int)h, og_th);
        ogate_log(b);
    }

    if (row_count == 0)
    {
        ogate_log("table: nothing selected\n");
        return;
    }
    rc = ogate_apply_cells(cells, row_count, "ogate 4K table height",
                           og_tbl_paddrs, &og_tbl_np, &rc_res, 0);

    snprintf(b, sizeof(b), "table apply rc_res=%d rc=%d count=%d target=%d rec=%d\n",
             rc_res, rc, row_count, og_th, og_rec);
    ogate_log(b);

    if (rc == E_PATCH_OK)
    {
        og_tbl_applied = 1;
        NotifyBox(4000, "OG table: %d rec -> %d\n(reboot to clear)", row_count, og_th);
    }
    else
    {
        NotifyBox(3500, "OG table patch failed rc=0x%x", (unsigned)rc);
    }
}

static void ogate_table_report(void *priv, int delta)
{
    char b[256];
    int i;
    (void)priv;
    (void)delta;
    ogate_mode_line();
    ogate_log("table report:\n");
    for (i = 0; i < 8; i++)
    {
        uint32_t rec = OG_TBL_BASE + (uint32_t)i * OG_TBL_STRIDE;
        snprintf(b, sizeof(b), "  rec[%d] %d x %d\n", i,
                 (int)*(volatile uint32_t *)(rec + 0),
                 (int)*(volatile uint32_t *)(rec + 4));
        ogate_log(b);
    }
    NotifyBox(3000, "OG table logged");
}

static void ogate_report(void *priv, int delta)
{
    static const int modes[6] = { 0, 2, 3, 5, 6, 7 };
    char b[256];
    int mi;
    (void)priv;
    (void)delta;

    ogate_mode_line();
    snprintf(b, sizeof(b), "report applied=%d irqoff=%dus\n", og_applied,
             (int)mmu_patch_max_irqoff_us);
    ogate_log(b);
    for (mi = 0; mi < 6; mi++)
    {
        int a = ogate_vsize(modes[mi], 6);
        int t = ogate_ceil_div(200000, a);
        snprintf(b, sizeof(b), "  mode %d subarg 6: A=%d  ceil(200000/A)=%d\n",
                 modes[mi], a, t);
        ogate_log(b);
    }
    NotifyBox(4500, "m2s6 A=%d X=%d", ogate_vsize(2, 6), ogate_ceil_div(200000, ogate_vsize(2, 6)));
}

static void ogate_report(void *priv, int delta);
static void ogate_revert(void *priv, int delta);
static void ogate_revert_impl(int force_ram);
static void ogate_table_apply(void *priv, int delta);
static void ogate_table_report(void *priv, int delta);
static void ogate_verify(void *priv, int delta);
static void ogate_enclevel_apply(void *priv, int delta);
static void ogate_encsize2_apply(void *priv, int delta);
static void ogate_orcaparam_apply(void *priv, int delta);
static void ogate_devpath_apply(void *priv, int delta);
static void ogate_orcactrl_apply(void *priv, int delta);
static void ogate_sensor_blob_apply(void *priv, int delta);
static int  ogate_rawpipe_apply(int with_timing);
static void ogate_slot0_apply(void *priv, int delta);
static void ogate_slot_remap_apply(void *priv, int delta);
static void ogate_ae_grid_apply(void *priv, int delta);
static void ogate_canvas_apply(void *priv, int delta);
static void ogate_postdev_apply(void *priv, int delta);
static void ogate_encpool_apply(void *priv, int delta);
static void ogate_timing_apply(void *priv, int delta);
static void ogate_sap_all_apply(void *priv, int delta);
static void ogate_mvraw_apply(void *priv, int delta);
static void ogate_sapinout_apply(void *priv, int delta);
static void ogate_obinteg_apply(void *priv, int delta);
static void ogate_shditg_apply(void *priv, int delta);
static void ogate_cshd_apply(void *priv, int delta);
static void ogate_mnav_apply(void *priv, int delta);
static int ogate_safe_point(void);
static void ogate_finish_deferred_revert(void);
static void ogate_live_apply(void *priv, int delta);
static void ogate_encsize_live_apply(void *priv, int delta);
static void ogate_enable_all(void *priv, int delta);
static void ogate_sblob_rollback(int did_imgh, int did_ae, int did_timing,
                                 int did_sapall, int did_mvraw, int did_sapio,
                                 int did_obi, int did_shditg, int did_cshd);

/* ML patch bookkeeping (src/patch.c / patch.h): MAX_PATCHES is 32 total, and
 * apply_patches() refuses the WHOLE batch with E_PATCH_TOO_MANY_PATCHES once the
 * table is full. Report it in the verify log so the budget is visible on camera. */
extern int num_patches;

#define OG_ENC_TBL 0xE2229208u
#define OG_ENC_REC 48u
#define OG_ENC_N   37u
#define OG_ENC_LEVEL_OFS 20u
#define OG_ENC_MAXKBPS_OFS 28u
/* ML allows MAX_PATCHES = 32 total. The five mandatory groups already use 13
 * slots (1 + 1 + 7 + 2 + 2), so this optional group may add at most 19.
 * Only the 4K-style records (MAX_KBPS == 120000) are touched: 15 of them, so
 * 13 + 15 = 28 fits. Patching all 22 level-51/52 records returned
 * E_PATCH_TOO_MANY_PATCHES (4) when combined with the other groups. */
#define OG_ENC_KBPS_4K 120000u

static int og_lvl_applied;
static int og_scaler_applied;
/* Set when ogate_scaler_apply() really patched the inH-1 word, so revert() does
 * not depend on the CURRENT value of ogate.inh. */
static int og_scaler_inh_patched;
static int og_encpool_applied;
static uint8_t *og_dev_copy;
static uint8_t *og_md_copy;

/* Patch #7 (Dot 2 — R6 OG_DEV_* full 2-pipe band/pyramid/DMA/scaler RAM copy):
 * Engine::PprchMvDevelop.c (0xE22C3E80, 32 x 0x57C, rec[19]=0xE22CA6B4) and
 * Engine::PprchMvDevelopMultDirect.c (0xE22D9D50, copy from -0x20 header at
 * 0xE22D9D30, md[0]=0xE22D9D60). Only 2 ROM literal patches (0xE021370C and
 * 0xE02138A8), saving 6 MAX_PATCHES slots vs patching 8 ROM words individually. */
#define OG_DEV_BASE      0xE22C3E80u
#define OG_DEV_STRIDE    0x57Cu
#define OG_DEV_COUNT     32u
#define OG_DEV_SIZE      (OG_DEV_COUNT * OG_DEV_STRIDE)
#define OG_DEV_REC_IDX   19u
#define OG_DEV_LIT       0xE021370Cu

#define OG_MD_COPY_BASE  0xE22D9D30u
#define OG_MD_LIT_STOCK  0xE22D9D50u
#define OG_MD_LIT_OFF    0x20u
#define OG_MD_REC0_OFF   0x30u
#define OG_MD_SIZE       0x1428u
#define OG_MD_LIT        0xE02138A8u

static uint32_t ogate_gcd(uint32_t a, uint32_t b)
{
    while (b != 0u)
    {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1u;
}

static void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH);

static int og_cell32(uint8_t *base, uint32_t off, uint32_t val, int write)
{
    uint32_t *p = (uint32_t *)(void *)(base + off);
    if (write) { *p = val; return 0; }
    return (*p == val) ? 0 : -1;
}

/* Self-checking 73-field vertical develop rule for PprchMvDevelop rec[19]. */
static int og_dev_apply_v(uint8_t *rec, uint32_t b0, uint32_t b1, uint32_t outH, int write)
{
    uint32_t inH = b0 + b1;
    uint32_t p1_0 = b0 / 8u + 4u;
    uint32_t p1_1 = (b1 + 36u) / 8u;
    uint32_t p2_0 = (p1_0 + 4u) / 2u;
    uint32_t p2_1 = (p1_1 + 4u) / 2u;
    uint32_t l3   = inH / 256u;
    uint32_t v488 = (b0 / 128u) * 16u - 1u;
    uint32_t v4E0 = p2_0 - 8u;
    uint32_t v4D0 = v4E0 & ~15u;
    uint32_t ob0  = ((2u * b0 - 1u) * outH + inH) / (2u * inH);
    uint32_t ob1  = outH - ob0;
    uint32_t v52C = inH - outH;
    uint32_t v54C = inH / outH;
    uint32_t v550 = 2u * v52C;
    int32_t P     = (int32_t)((2u * ob0 + 1u) * inH) - (int32_t)((2u * b0 + 1u) * outH);
    int32_t den   = (int32_t)(2u * outH);
    int32_t q     = (P >= 0) ? (P / den) : -(((-P) + den - 1) / den);
    int32_t r     = P - q * den;
    uint32_t v534 = (uint32_t)(3 + q);
    uint32_t v538 = (uint32_t)r;
    uint32_t v554 = ((1u << 27) + outH / 2u) / outH;
    uint32_t lo4fc = *(const uint32_t *)(const void *)(rec + 0x4FCu) & 0xFFFFu;
    struct { uint32_t off; uint32_t val; } rules[73] = {
        { 0x04Cu, b0 }, { 0x050u, b1 },
        { 0x0BCu, (uint32_t)(-(int32_t)(1502u * p1_0 + 22u)) },
        { 0x0C4u, (uint32_t)(-(int32_t)(1502u * p1_1 + 22u)) },
        { 0x0D8u, p1_0 }, { 0x0E0u, p1_1 },
        { 0x0F8u, (uint32_t)(-(int32_t)(752u * p2_0 + 20u)) },
        { 0x100u, (uint32_t)(-(int32_t)(752u * p2_1 + 20u)) },
        { 0x114u, p2_0 }, { 0x11Cu, p2_1 },
        { 0x134u, (uint32_t)(-(int32_t)(48u * (l3 + 1u))) },
        { 0x13Cu, (uint32_t)(-(int32_t)(48u * (l3 + 1u))) },
        { 0x140u, (uint32_t)(-(int32_t)(48u * (l3 + 1u))) },
        { 0x150u, l3 }, { 0x158u, l3 },
        { 0x170u, b0 + 23u }, { 0x178u, b1 + 23u },
        { 0x198u, b0 + 23u }, { 0x1A0u, b1 + 23u },
        { 0x1C8u, b0 + 22u }, { 0x1D8u, b1 + 24u },
        { 0x1E8u, b0 + 21u }, { 0x1F0u, b1 + 21u },
        { 0x208u, b0 + 21u }, { 0x210u, b1 + 21u },
        { 0x238u, b0 + 21u }, { 0x248u, b1 + 21u },
        { 0x258u, p1_0 }, { 0x260u, p1_1 },
        { 0x290u, p1_0 }, { 0x298u, p1_1 },
        { 0x2B0u, p1_0 }, { 0x2B8u, p1_1 },
        { 0x2D0u, p1_0 * 8u + 7u }, { 0x2D8u, p1_1 * 8u + 7u },
        { 0x300u, b0 + 35u }, { 0x310u, b1 + 51u },
        { 0x32Cu, p1_0 }, { 0x334u, p1_1 },
        { 0x35Cu, p1_0 }, { 0x36Cu, p1_1 },
        { 0x37Cu, p2_0 }, { 0x384u, p2_1 },
        { 0x39Cu, p2_0 }, { 0x3A4u, p2_1 },
        { 0x3BCu, p2_0 * 2u + 1u }, { 0x3C4u, p2_1 * 2u + 1u },
        { 0x3ECu, p1_0 + 4u }, { 0x3FCu, p1_1 + 8u },
        { 0x418u, p2_0 }, { 0x420u, p2_1 },
        { 0x448u, p2_0 }, { 0x458u, p2_1 },
        { 0x468u, l3 }, { 0x470u, l3 },
        { 0x488u, v488 }, { 0x490u, v488 },
        { 0x4B8u, p2_0 + 8u }, { 0x4C8u, p2_1 + 8u },
        { 0x4D0u, v4D0 }, { 0x4E0u, v4E0 },
        { 0x4F0u, outH }, { 0x4F4u, inH },
        { 0x4FCu, (ob0 << 16) | lo4fc }, { 0x500u, ob1 },
        { 0x52Cu, v52C }, { 0x534u, v534 }, { 0x538u, v538 },
        { 0x54Cu, v54C }, { 0x550u, v550 }, { 0x554u, v554 },
        { 0x560u, outH }, { 0x564u, inH },
    };
    int i;
    for (i = 0; i < 73; i++)
        if (og_cell32(rec, rules[i].off, rules[i].val, write) != 0)
            return -1 - i;
    return 0;
}

/* Self-checking 63-field vertical develop rule for PprchMvDevelopMultDirect md[0]. */
static int og_md_apply_v(uint8_t *md, uint32_t inH, uint32_t outH, int write)
{
    uint32_t p1   = (inH + 7u) / 8u;
    uint32_t p2   = (inH + 15u) / 16u;
    uint32_t l3   = inH / 256u;
    uint32_t v52C = ((p2 + 15u) / 16u) * 16u - 1u;
    uint32_t v554 = ((1u << 27) + outH / 2u) / outH;
    struct { uint32_t off; uint32_t val; } rules[63] = {
        { 0x03Cu, inH }, { 0x0C8u, p1 }, { 0x104u, p2 }, { 0x140u, l3 },
        { 0x17Cu, p1 },  { 0x1B8u, p2 }, { 0x1F4u, l3 },
        { 0x214u, inH + 5u }, { 0x23Cu, inH + 5u }, { 0x274u, inH + 6u },
        { 0x28Cu, inH + 5u }, { 0x2ACu, inH + 5u }, { 0x2E4u, inH + 5u },
        { 0x2FCu, p1 }, { 0x334u, p1 }, { 0x354u, p1 },
        { 0x374u, inH + 9u }, { 0x3ACu, inH + 19u },
        { 0x3D0u, p1 }, { 0x408u, p1 }, { 0x420u, p2 }, { 0x440u, p2 },
        { 0x460u, p1 + 1u }, { 0x498u, p1 + 4u },
        { 0x4BCu, p2 }, { 0x4F4u, p2 }, { 0x50Cu, l3 },
        { 0x52Cu, v52C }, { 0x564u, p2 + 8u },
        { 0x598u, inH + 5u }, { 0x5C0u, inH + 5u }, { 0x5F8u, inH + 6u },
        { 0x610u, inH + 5u }, { 0x630u, inH + 5u }, { 0x668u, inH + 5u },
        { 0x680u, p1 }, { 0x6B8u, p1 }, { 0x6D8u, p1 },
        { 0x6F8u, inH + 9u }, { 0x730u, inH + 19u },
        { 0x754u, p1 }, { 0x78Cu, p1 }, { 0x7A4u, p2 }, { 0x7C4u, p2 },
        { 0x7E4u, p1 + 1u }, { 0x81Cu, p1 + 4u },
        { 0x840u, p2 }, { 0x878u, p2 }, { 0x890u, l3 },
        { 0x8B0u, v52C }, { 0x8E8u, p2 + 12u },
        { 0x910u, outH }, { 0x914u, inH }, { 0x920u, outH },
        { 0x958u, inH - outH }, { 0x970u, 2u * (inH - outH) }, { 0x974u, v554 },
        { 0x980u, outH }, { 0x9B8u, inH - outH }, { 0x9D0u, 2u * (inH - outH) },
        { 0x9D4u, v554 }, { 0x9E0u, outH }, { 0x9E4u, inH },
    };
    int i;
    for (i = 0; i < 63; i++)
        if (og_cell32(md, rules[i].off, rules[i].val, write) != 0)
            return -1 - i;
    return 0;
}

static void og_dev_edit_copies(uint8_t *rec19, uint8_t *md0, uint32_t th, int full_32)
{
    if (full_32)
    {
        /* Also update rec[20] (Digital IS Standard: 4264x2400 -> 4264x2844, 0 ROM slots). */
        uint8_t *rec20 = rec19 + OG_DEV_STRIDE;
        uint32_t dis_h = ((th * 10u + 4u) / 9u) & ~1u;
        og_dev_apply_v(rec19, 2176u, 1824u, th, 1);
        *(uint32_t *)(void *)(rec20 + 0x528u) = 0u;
        og_dev_apply_v(rec20, 2176u, 1824u, dis_h, 1);
        og_md_apply_v(md0, 4000u, th, 1);
    }
    else
    {
        og_dev_apply_v(rec19, 1840u, 1534u, th, 1);
        og_md_apply_v(md0, 3374u, th, 1);
    }
}

static void ogate_scaler_apply(void *priv, int delta)
{
    struct patch p[2];
    char b[220];
    int rc, rc_res, rc_dev, rc_md;
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint32_t target_inh = 3374u;
    int full_32 = 0, patch_inh = 0;
    uint8_t *rec19, *md0;
    uint32_t dev_dst, md_lit_dst;

    (void)priv;
    (void)delta;
    if (og_scaler_applied) { NotifyBox(2500, "OG: scaler already patched"); return; }
    ogate_mode_line();
    if (th >= 2160u && og_inh != 0)
    {
        target_inh = 4000u;
        full_32 = 1;
        patch_inh = 1;
    }

    if (*(volatile uint32_t *)(uintptr_t)OG_DEV_LIT != OG_DEV_BASE ||
        *(volatile uint32_t *)(uintptr_t)OG_MD_LIT != OG_MD_LIT_STOCK)
    {
        ogate_log("scaler: literal @0xE021370C/38A8 not stock\n");
        NotifyBox(3000, "OG scaler: literal mismatch");
        return;
    }

    if (!og_dev_copy) og_dev_copy = malloc(OG_DEV_SIZE);
    if (!og_md_copy)  og_md_copy  = malloc(OG_MD_SIZE);
    if (!og_dev_copy || !og_md_copy)
    {
        ogate_log("scaler: malloc failed\n");
        NotifyBox(3000, "OG scaler: malloc failed");
        return;
    }
    memcpy(og_dev_copy, (const void *)(uintptr_t)OG_DEV_BASE, OG_DEV_SIZE);
    memcpy(og_md_copy, (const void *)(uintptr_t)OG_MD_COPY_BASE, OG_MD_SIZE);

    rec19 = og_dev_copy + OG_DEV_REC_IDX * OG_DEV_STRIDE;
    md0   = og_md_copy + OG_MD_REC0_OFF;
    rc_dev = og_dev_apply_v(rec19, 1840u, 1534u, 2160u, 0);
    rc_md  = og_md_apply_v(md0, 3374u, 2160u, 0);
    if (rc_dev != 0 || rc_md != 0)
    {
        snprintf(b, sizeof(b), "scaler: stock rule mismatch dev=%d md=%d\n", rc_dev, rc_md);
        ogate_log(b);
        NotifyBox(3000, "OG scaler: rule mismatch");
        return;
    }

    og_dev_edit_copies(rec19, md0, th, full_32);
    dev_dst    = (uint32_t)(uintptr_t)og_dev_copy;
    md_lit_dst = (uint32_t)(uintptr_t)(og_md_copy + OG_MD_LIT_OFF);
    ogate_clean_ram_range(dev_dst, OG_DEV_SIZE);
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_md_copy, OG_MD_SIZE);

    memset(p, 0, sizeof(p));
    p[0].addr = (uint8_t *)(uintptr_t)OG_DEV_LIT;
    p[0].old_value = OG_DEV_BASE;
    p[0].new_value = dev_dst;
    p[0].size = 4;
    p[0].keep_rom_memtype = 1;
    p[0].description = "ogate PprchMvDevelop table";

    p[1].addr = (uint8_t *)(uintptr_t)OG_MD_LIT;
    p[1].old_value = OG_MD_LIT_STOCK;
    p[1].new_value = md_lit_dst;
    p[1].size = 4;
    p[1].keep_rom_memtype = 1;
    p[1].description = "ogate PprchMvDevelopMultDirect table";

    rc_res = mmu_reserve_pages_for_patches(p, 2u);
    rc     = apply_patches(p, 2u);
    snprintf(b, sizeof(b),
             "scaler apply dev=0x%08X md=0x%08X th=%d inh=%d full32=%d rc_res=%d rc=%d\n",
             (unsigned)dev_dst, (unsigned)md_lit_dst, (int)th, (int)target_inh, full_32, rc_res, rc);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_scaler_applied = 1;
        og_scaler_inh_patched = patch_inh;
        NotifyBox(3500, "OG MvDev: %d -> %d (2 slots)", (int)target_inh, (int)th);
    }
    else
    {
        NotifyBox(3500, "OG scaler failed rc=0x%x", (unsigned)rc);
    }
}

/* Upgrade MvDevelop + MultDirect RAM copies to full 3:2 (4000 rows, b0=2176, b1=1824)
 * when Sensor 3:2 activates after Open Gate stage 1 (uses 0 extra patch slots). */
static void ogate_scaler_upgrade_inh(void)
{
    char b[160];
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint8_t *rec19, *md0;

    if (!og_scaler_applied || og_scaler_inh_patched || th < 2160u)
        return;
    if (!og_dev_copy || !og_md_copy)
        return;
    rec19 = og_dev_copy + OG_DEV_REC_IDX * OG_DEV_STRIDE;
    md0   = og_md_copy + OG_MD_REC0_OFF;
    memcpy(rec19, (const void *)(uintptr_t)(OG_DEV_BASE + OG_DEV_REC_IDX * OG_DEV_STRIDE),
           OG_DEV_STRIDE);
    memcpy(md0, (const void *)(uintptr_t)(OG_MD_COPY_BASE + OG_MD_REC0_OFF), 0x9FCu);
    og_dev_edit_copies(rec19, md0, th, 1);
    ogate_clean_ram_range((uint32_t)(uintptr_t)rec19, OG_DEV_STRIDE);
    ogate_clean_ram_range((uint32_t)(uintptr_t)md0, 0x9FCu);
    og_scaler_inh_patched = 1;
    ogate_postdev_refresh_ratio(th, 4000u);
    snprintf(b, sizeof(b), "scaler upgrade 3:2 RAM b=(2176,1824) inH=4000 outH=%d\n", (int)th);
    ogate_log(b);
}

/* Patch #6 (experimental): raise low encoder levels to ogate.lvl.
 * Only records whose LEVEL is 51 or 52 are touched; 61/62 are left alone.
 *
 * R6 completeness fix (round 52): the original filter also required
 * MAXKBPS == 120000, which silently skipped the 4K rows at 230000 (IPB high)
 * and 60000 (IPB Light) - 7 of the 22 low-level rows. R6's og_enc_words bumps
 * EVERY 4K row to level 6.1 (IPB, IPB Light and 24p alike, because the limit
 * being fixed is MaxFS = 38,400 macroblocks, not the bitrate). Keeping the
 * bitrate filter would leave those variants unable to record 3840x2560. */
static void ogate_enclevel_apply(void *priv, int delta)
{
    struct patch p[OG_ENC_N];
    char b[200];
    int i, n = 0, rc, rc_res, target;

    (void)priv;
    (void)delta;
    if (og_lvl_applied) { NotifyBox(2500, "OG: level already bumped"); return; }
    if (og_encpool_applied) { NotifyBox(2500, "OG: encpool already patched levels"); return; }
    if (og_lvl < 51 || og_lvl > 62)
    {
        NotifyBox(3000, "OG lvl: ogate.lvl=%d out of 51..62", og_lvl);
        return;
    }
    target = og_lvl;
    ogate_mode_line();
    memset(p, 0, sizeof(p));
    for (i = 0; i < (int)OG_ENC_N; i++)
    {
        uint32_t rec = OG_ENC_TBL + (uint32_t)i * OG_ENC_REC;
        uint32_t lv = *(volatile uint32_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
        if (lv != 51u && lv != 52u) continue;
        if ((int)lv >= target) continue;
        p[n].addr = (uint8_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
        p[n].old_value = lv;
        p[n].new_value = (uint32_t)target;
        p[n].size = 4;
        p[n].keep_rom_memtype = 1;
        p[n].description = "ogate encoder level bump";
        n++;
    }
    snprintf(b, sizeof(b), "enclevel: target=%d candidates=%d\n", target, n);
    ogate_log(b);
    if (n == 0)
    {
        ogate_log("enclevel: nothing to change\n");
        NotifyBox(3000, "OG lvl: nothing to bump");
        return;
    }
    rc_res = mmu_reserve_pages_for_patches(p, (unsigned)n);
    rc     = apply_patches(p, (unsigned)n);
    snprintf(b, sizeof(b), "enclevel apply n=%d rc_res=%d rc=%d\n", n, rc_res, rc);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_lvl_applied = 1;
        NotifyBox(4000, "OG lvl: %d rec -> level %d", n, target);
    }
    else if (rc == E_PATCH_TOO_MANY_PATCHES)
    {
        ogate_log("enclevel: E_PATCH_TOO_MANY_PATCHES - revert other groups first\n");
        NotifyBox(4000, "OG lvl: too many patches");
    }
    else
    {
        NotifyBox(3500, "OG lvl failed rc=0x%x", (unsigned)rc);
    }
}

/* Patch #8 (V3.5, R6 S1+S2+S3+S4+S5+S6 ported 1:1): EncDrvWrapper.c encoder size.
 * Module: Current/MovieDriverWrapper/Prima/EncDrvWrapper.c (string @0xE05CEEF0).
 *
 *   e05cf098  push {r4,r5,r6,lr}
 *   e05cf09a  mov.w r3,#4320
 *   e05cf09e  asrs  r4,r3,#1        ; r4 = 2160
 *   e05cf0a0  asrs  r5,r3,#2        ; r5 = 1080
 *   e05cf0a6  tbb   [pc,r0]         ; table @0xE05CF0AA, 10 bytes
 *   e05cf0c4  mov.w r0,#4096  \  idx3 (DCI 4K)
 *   e05cf0c8  b.n   0xE05CF0CE |  falls through
 *   e05cf0ca  mov.w r0,#3840  /  idx5 (UHD 3840)  <== the R8 4K movie mode
 *   e05cf0ce  str   r0,[r1]         ; width out
 *   e05cf0d0  str   r4,[r2]         ; height out = 2160
 *   e05cf0d2  pop   {r4,r5,r6,pc}
 *
 * V3.2 shipped only S4/S5/S6 and was BROKEN: it overwrote 0xE05CF0CA, which is
 * exactly where the TBB sends index 5, so the UHD path jumped straight into the
 * middle of the new body and never stored the width. R6 solved this with its
 * S1/S2 words (it also rewrote the TBB entry). We do the same:
 *   S1 @0xE05CF0AC  TBB: index5 0x10 -> 0x0D  (both idx3 and idx5 -> 0xE05CF0C4)
 *   S2 @0xE05CF0C4  mov.w r0,#4096 -> movw r0,#3840
 *   S4 @0xE05CF0C8  b.n + mov.w r0,#3840 -> str r0,[r1] ; movw r0,#<th> (lo)
 *   S5 @0xE05CF0CC  mov.w r0,#3840 (hi) + str r0,[r1] -> movw<hi> ; str r0,[r2]
 *   S6 @0xE05CF0D0  str r4,[r2] ; pop -> pop ; pop (dead)
 * 2560 cannot be a Thumb modified immediate (two non-adjacent bits), hence movw.
 * NOTE: a DCI-4096 request now also returns 3840x<th>; R8 offers no 4096 movie
 * mode, and leaving idx3 on stock code would need 6 more bytes we do not have. */
#define OG_ENCSZ_TBB     0xE05CF0ACu
#define OG_ENCSZ_TBB_OLD 0x10230D23u   /* idx2=23 idx3=0D idx4=23 idx5=10 */
#define OG_ENCSZ_TBB_NEW 0x0D230D23u   /* idx5 10 -> 0D : UHD joins the 0C4 body */
#define OG_ENCSZ_S2      0xE05CF0C4u
#define OG_ENCSZ_S2_OLD  0x5080F44Fu   /* mov.w r0,#4096 */
#define OG_ENCSZ_S4      0xE05CF0C8u
#define OG_ENCSZ_S4_OLD  0xF44FE001u
#define OG_ENCSZ_S5      0xE05CF0CCu
#define OG_ENCSZ_S5_OLD  0x60086070u
#define OG_ENCSZ_S6      0xE05CF0D0u
#define OG_ENCSZ_S6_OLD  0xBD706014u
#define OG_ENCSZ_S6_NEW  0xBD70BD70u

static int og_encsz_applied;
static int og_orcap_applied;
static int og_devpath_applied;
static int og_orcactrl_applied;
static int og_sblob_applied;
static int og_ae_applied;
static int og_canvas_applied;
static int og_postdev_applied;
static int og_timing_applied;
static int og_sapall_applied;
static int og_mvraw_applied;
static int og_sapio_applied;
static int og_obi_applied;
static int og_shditg_applied;
static int og_cshd_applied;
static int og_mnav_applied;
static uint8_t *og_post_copy;
static uint8_t *og_crop_copy;
static uint8_t *og_mvraw_copy;
static uint8_t *og_sapio_copy;
static uint8_t *og_obi_copy;
static uint8_t *og_devpath_copy;
static volatile int og_sblob_pending;
static volatile int og_slot_pending;
static volatile int og_apply_pending;
static volatile int og_defer_revert;
static int og_armed_valid;
static int og_10bit_mode;
static int og_allow_hfr;
static int og_armed_crop;
static int og_armed_res;
static int og_armed_fps;
static volatile int og_mode_changed;
static uint32_t og_mnav_obj;
static int og_applied_th;

static void ogate_arm_mode_snapshot(void)
{
    og_armed_crop = video_mode_crop;
    og_armed_res  = video_mode_resolution;
    og_armed_fps  = video_mode_fps;
    og_mode_changed = 0;
    og_armed_valid  = 1;
}

static void ogate_encsize2_apply(void *priv, int delta)
{
    struct patch p[5];
    char b[220];
    int rc, rc_res;
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint32_t movw;
    uint32_t seq;   /* "str r0,[r1] ; movw r0,#th(lo)" */

    (void)priv;
    (void)delta;
    if (og_encsz_applied) { NotifyBox(2500, "OG: enc size already patched"); return; }
    ogate_mode_line();

    movw = ogate_encode_movw(0, th);
    seq  = 0x6008u | (movw << 16);                               /* S4 */
    memset(p, 0, sizeof(p));

    /* S1: TBB redirect so index 5 (UHD 3840) enters the body at 0xE05CF0C4. */
    p[0].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_TBB;
    p[0].old_value = OG_ENCSZ_TBB_OLD;
    p[0].new_value = OG_ENCSZ_TBB_NEW;
    p[0].size = 4;
    p[0].keep_rom_memtype = 1;
    p[0].description = "ogate enc size S1 (tbb 3840)";

    /* S2: width for the shared body. */
    p[1].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S2;
    p[1].old_value = OG_ENCSZ_S2_OLD;
    p[1].new_value = ogate_encode_movw(0, 3840u);
    p[1].size = 4;
    p[1].keep_rom_memtype = 1;
    p[1].description = "ogate enc size S2 (width 3840)";

    /* S3/S4: store width, then the movw height (low half). */
    p[2].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S4;
    p[2].old_value = OG_ENCSZ_S4_OLD;
    p[2].new_value = seq;
    p[2].size = 4;
    p[2].keep_rom_memtype = 1;
    p[2].description = "ogate enc size S4";

    /* S5: movw height (high half), then store it to [r2]. */
    p[3].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S5;
    p[3].old_value = OG_ENCSZ_S5_OLD;
    p[3].new_value = ((movw >> 16) | 0x60100000u);               /* S5 */
    p[3].size = 4;
    p[3].keep_rom_memtype = 1;
    p[3].description = "ogate enc size S5";

    /* S6: pop, plus a dead trailing pop. */
    p[4].addr = (uint8_t *)(uintptr_t)OG_ENCSZ_S6;
    p[4].old_value = OG_ENCSZ_S6_OLD;
    p[4].new_value = OG_ENCSZ_S6_NEW;
    p[4].size = 4;
    p[4].keep_rom_memtype = 1;
    p[4].description = "ogate enc size S6";

    rc_res = mmu_reserve_pages_for_patches(p, 5);
    rc     = apply_patches(p, 5);
    snprintf(b, sizeof(b),
             "encsize2 apply th=%d rc_res=%d rc=%d s1=0x%08X s2=0x%08X s4=0x%08X s5=0x%08X\n",
             (int)th, rc_res, rc, OG_ENCSZ_TBB_NEW,
             (unsigned)p[1].new_value, (unsigned)seq, (unsigned)p[3].new_value);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_encsz_applied = 1;
        /* Post-apply readback, one line: proves the TBB redirect really landed.
         * Without it the UHD path (size index 5) jumps into the middle of the new
         * body and the width is never stored - the V3.2 bug. */
        snprintf(b, sizeof(b), "encsize2: tbb=0x%08X s2=0x%08X\n",
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S2);
        ogate_log(b);
        NotifyBox(3500, "OG encsize: 3840x%d", (int)th);
    }
    else
    {
        NotifyBox(3500, "OG encsize failed rc=0x%x", (unsigned)rc);
    }
}

/* Patch #9 (V3.3, R6 method): patch the LIVE DRAM copy of the sensor readout
 * window instead of the ROM table. The hardware ogprobe run found the live copy
 * at RAM 0x0033E8xx: needle 0x0D2816C8 (5832x3368, the 16:9 movie window) is
 * present twice, next to 0x0FA016C8 (5832x4000, the full window). Patching the
 * ROM table at 0xE10349D0 did nothing because Canon reads this RAM copy.
 * This is a plain RAM write: it uses ZERO MAX_PATCHES slots and is revertible. */
#define OG_LIVE_LO     0x0033E000u
#define OG_LIVE_HI     0x0033F000u
#define OG_LIVE_W1_OLD 0x0D2816C8u   /* 5832 x 3368 */
#define OG_LIVE_W1_NEW 0x0FA016C8u   /* 5832 x 4000 */
#define OG_LIVE_W2_OLD 0x0D281518u   /* 5400 x 3368 */
#define OG_LIVE_W2_NEW 0x0FA01518u   /* 5400 x 4000 */

static int og_live_applied;
static uint32_t og_live_addr[8];
static uint32_t og_live_old[8];
static int og_live_n;

static void ogate_live_apply(void *priv, int delta)
{
    char b[200];
    uint32_t a;

    (void)priv;
    (void)delta;
    ogate_mode_line();
    if (og_live_applied)
    {
        NotifyBox(2500, "OG: live window already patched");
        return;
    }
    og_live_n = 0;
    for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u)
    {
        uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
        uint32_t nv = 0;
        if (v == OG_LIVE_W1_OLD) nv = OG_LIVE_W1_NEW;
        else if (v == OG_LIVE_W2_OLD) nv = OG_LIVE_W2_NEW;
        if (!nv || og_live_n >= 8) continue;
        og_live_addr[og_live_n] = a;
        og_live_old[og_live_n] = v;
        og_live_n++;
        *(volatile uint32_t *)(uintptr_t)a = nv;
        ogate_clean_ram_u32(a);
        snprintf(b, sizeof(b), "live win @0x%08X: 0x%08X -> 0x%08X\n",
                 (unsigned)a, (unsigned)v, (unsigned)nv);
        ogate_log(b);
    }
    if (og_live_n == 0)
    {
        ogate_log("live win: no stock 3368 window found in 0x33E000..0x33F000\n");
        NotifyBox(3000, "OG live: nothing found");
        return;
    }
    og_live_applied = 1;
    og_live_armed = 1;
    snprintf(b, sizeof(b), "live win: %d word(s) patched\n", og_live_n);
    ogate_log(b);
    NotifyBox(3500, "OG live: %d word(s) -> 4000", og_live_n);
}

/* Patch #10 (V3.4, R6 method): patch the LIVE RAM copies of the 4K frame size.
 * The hardware ogprobe run found FIVE consecutive {u32 w; u32 h;} pairs holding
 * 3840 x 2160 in RAM:
 *     0x00023604 0x00023634 0x0002363C 0x00023644 0x0002364C   (h at +4)
 * These sit next to the MovieServoState global (0x00023664) and PostDev ctx
 * (0x000239F8) - i.e. the live movie pipeline state, not the ROM tables.
 * Patching ROM (EncDrvWrapper S4/S5/S6) does nothing if Canon reads these instead,
 * exactly like the sensor readout window (patch #9). Zero MAX_PATCHES slots. */
#define OG_ENC_LIVE_LO  0x00023200u
#define OG_ENC_LIVE_HI  0x00024000u
#define OG_ENC_LIVE_W   3840u
#define OG_ENC_LIVE_H   2160u

static int og_enclive_applied;
static uint32_t og_enclive_addr[16];
static uint32_t og_enclive_old[16];
static int og_enclive_n;

static void ogate_encsize_live_apply(void *priv, int delta)
{
    char b[200];
    uint32_t a, th;

    (void)priv;
    (void)delta;
    ogate_mode_line();
    if (og_enclive_applied)
    {
        NotifyBox(2500, "OG: live enc size already patched");
        return;
    }
    th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    og_enclive_n = 0;
    for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u)
    {
        uint32_t w = *(volatile uint32_t *)(uintptr_t)a;
        uint32_t h = *(volatile uint32_t *)(uintptr_t)(a + 4u);
        if (w != OG_ENC_LIVE_W || h != OG_ENC_LIVE_H) continue;
        if (og_enclive_n >= 16) break;
        og_enclive_addr[og_enclive_n] = a + 4u;
        og_enclive_old[og_enclive_n] = h;
        og_enclive_n++;
        *(volatile uint32_t *)(uintptr_t)(a + 4u) = th;
        ogate_clean_ram_u32(a + 4u);
        snprintf(b, sizeof(b), "live enc @0x%08X: 3840x%d -> 3840x%d\n",
                 (unsigned)a, (int)h, (int)th);
        ogate_log(b);
    }
    if (og_enclive_n == 0)
    {
        ogate_log("live enc: no 3840x2160 pair found in 0x23200..0x24000\n");
        NotifyBox(3000, "OG live enc: nothing found");
        return;
    }
    og_enclive_applied = 1;
    og_live_armed = 1;
    snprintf(b, sizeof(b), "live enc: %d pair(s) patched to %d\n",
             og_enclive_n, (int)th);
    ogate_log(b);
    NotifyBox(3500, "OG live enc: %d pair(s) -> %d", og_enclive_n, (int)th);
}

/* The live RAM values (patch #9/#10) are rebuilt by Canon when a movie mode is
 * (re)configured, so a one-shot write at boot is usually overwritten. Once Open
 * Gate is enabled we therefore re-apply them from a 1 Hz CBR: the writes only
 * happen while the value is still the stock one, so this is idempotent and safe. */
static void ogate_record_ram_write(uint32_t *addrs, uint32_t *olds, int *n,
                                   int max_n, uint32_t addr, uint32_t oldv)
{
    int j;
    for (j = 0; j < *n; j++)
        if (addrs[j] == addr) return;
    if (*n < max_n)
    {
        addrs[*n] = addr;
        olds[*n] = oldv;
        (*n)++;
    }
}

static void ogate_live_repatch(void)
{
    uint32_t a, th;

    if (!og_live_armed) return;
    th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);

    /* Patch #10: live RAM 3840x2160 pairs -> 3840xth.
     * Stop 8 bytes early: the body reads both [a] and [a+4]. */
    for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u)
    {
        if (*(volatile uint32_t *)(uintptr_t)a == OG_ENC_LIVE_W &&
            *(volatile uint32_t *)(uintptr_t)(a + 4u) == OG_ENC_LIVE_H)
        {
            ogate_record_ram_write(og_enclive_addr, og_enclive_old, &og_enclive_n,
                                   16, a + 4u, OG_ENC_LIVE_H);
            og_enclive_applied = 1;
            *(volatile uint32_t *)(uintptr_t)(a + 4u) = th;
            ogate_clean_ram_u32(a + 4u);
        }
    }
    /* Patch #9: live sensor window 3368 -> 4000. */
    for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u)
    {
        uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
        uint32_t nv = 0;
        if (v == OG_LIVE_W1_OLD) nv = OG_LIVE_W1_NEW;
        else if (v == OG_LIVE_W2_OLD) nv = OG_LIVE_W2_NEW;
        if (nv)
        {
            ogate_record_ram_write(og_live_addr, og_live_old, &og_live_n, 8, a, v);
            og_live_applied = 1;
            *(volatile uint32_t *)(uintptr_t)a = nv;
            ogate_clean_ram_u32(a);
        }
    }
}

static void ogate_mnav_recheck(void);

PROP_HANDLER(PROP_VIDEO_MODE)
{
    if (len >= 12)
    {
        int crop = (int)buf[0];
        int res  = (int)buf[1];
        int fps  = ((int)buf[2] + 50) / 100;
        if (og_armed_valid && (crop != 0 || res != 0 || fps > (og_allow_hfr ? 60 : 30)))
            og_mode_changed = 1;
    }
}

#define OG_BGMT_MENU 0x0Cu
static int og_auto_return_lv;
static int og_safe_ticks;
static volatile int og_rec_log_pending;

static void ogate_auto_cycle_lv(void)
{
    extern void gui_stop_menu(void);
    og_safe_ticks = 0;
    gui_stop_menu();
    msleep(400);
    fake_simple_button(OG_BGMT_MENU);
}

static unsigned int ogate_repatch_cbr(unsigned int ctx)
{
    (void)ctx;
    if (og_armed_valid && is_movie_mode() &&
        (video_mode_crop != 0 || video_mode_resolution != 0 || video_mode_fps > (og_allow_hfr ? 60 : 30)))
    {
        og_mode_changed = 1;
    }
    if (og_mode_changed && ogate_safe_point())
    {
        og_mode_changed = 0;
        og_armed_valid = 0;
        ogate_log("auto-revert: video mode changed\n");
        ogate_revert_impl(0);
        NotifyBox(4000, "OG auto-reverted: mode changed");
        return 0;
    }
    if (og_apply_pending || og_defer_revert)
    {
        if (ogate_safe_point()) og_safe_ticks++;
        else og_safe_ticks = 0;
    }
    if (og_apply_pending && og_safe_ticks >= 2)
    {
        int ret_lv = og_auto_return_lv;
        og_apply_pending = 0;
        og_auto_return_lv = 0;
        og_safe_ticks = 0;
        ogate_enable_all(0, 0);
        if (ret_lv) { msleep(400); fake_simple_button(OG_BGMT_MENU); }
        return 0;
    }
    if (og_sblob_pending && ogate_safe_point())
        ogate_sensor_blob_apply(0, 0);
    if (og_slot_pending && ogate_safe_point())
        ogate_slot0_apply(0, 0);
    if (og_defer_revert && og_safe_ticks >= 2)
    {
        int ret_lv = og_auto_return_lv;
        og_defer_revert = 0;
        og_auto_return_lv = 0;
        og_safe_ticks = 0;
        ogate_revert_impl(1);
        if (ret_lv) { msleep(400); fake_simple_button(OG_BGMT_MENU); }
        return 0;
    }
    if (og_mnav_applied && ogate_safe_point())
        ogate_mnav_recheck();
    if (og_rec_log_pending)
    {
        char rb[180];
        og_rec_log_pending = 0;
        snprintf(rb, sizeof(rb),
                 "REC-1Hz: rec=%d 10b=%d hfr=%d M1=0x%08X sl=0x%08X p11=0x%08X R1=0x%08X R2=0x%08X\n",
                 (int)RECORDING, og_10bit_mode, og_allow_hfr,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE09030D4u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC4A0u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902CB8u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902D7Cu,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE053BBB4u);
        ogate_log(rb);
    }
    ogate_live_repatch();
    return 0;
}

/* RAW keypress hook: re-apply the live RAM values on the REC press itself, so the
 * encoder cannot read a value Canon rebuilt a moment earlier. Always returns 1
 * (pass) - this module must never swallow a button. */
#define OG_BGMT_REC 0x2Du

static unsigned int ogate_keypress_cbr(unsigned int ctx)
{
    struct event *ev = (struct event *)ctx;
    if (ev && ev->param == OG_BGMT_REC)
    {
        ogate_live_repatch();
        if (og_encpool_applied) og_rec_log_pending = 1;
    }
    return 1;
}

/* Patch #11 (V3.6): the ORCA parameter builder of Prima::ImgDevOrcaParam.c.
 * Module string: "Prima::ImgDevOrcaParam.c" @0xE017DFD8 / @0xE017E99C.
 *
 *   e017e86c  push  {r4,lr}
 *   e017e870  str   r2,[r0,#0]        ; out[0]  = 1
 *   e017e880  mov.w r2, #4096         ; default width
 *   e017e884  ldrb.w r3,[r1,#44]      ; size index
 *   e017e888  mov.w r1, #2160         ; <<< default HEIGHT  (the 400 green rows)
 *   e017e88c  cmp   r3, #8
 *   e017e890  tbb   [pc, r3]          ; switch index 0..7
 *   e017e89c  str   r2,[r0,#4]        ; out[+4]  = width
 *   e017e89e  strd  r2,r1,[r0,#16]    ; out[+16] = width, out[+20] = HEIGHT
 *   e017e8a4  mov.w r1, #2048 ; 0xE017E8AC mov.w r1,#1080   (FHD case)
 *   e017e8b4  mov.w r2, #3840                                (UHD case)
 *
 * 2160 cannot stay: measured on the R8 (MVI_7357/7358) the encoder already
 * writes 2560 rows but the develop only fills 2160 of them, so the bottom
 * 400 rows are uninitialised DDR. 2560 is not a Thumb modified immediate
 * (its two bits are 2 apart in a rotated 8-bit pattern) -> use movw. */
#define OG_ORCAP_H      0xE017E888u
#define OG_ORCAP_H_OLD  0x6107F44Fu   /* mov.w r1,#2160 */

static void ogate_orcaparam_apply(void *priv, int delta)
{
    struct patch p[1];
    char b[200];
    int rc, rc_res;
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);

    (void)priv;
    (void)delta;
    if (og_orcap_applied) { NotifyBox(2500, "OG: ORCA param already patched"); return; }
    ogate_mode_line();
    memset(p, 0, sizeof(p));
    p[0].addr = (uint8_t *)(uintptr_t)OG_ORCAP_H;
    p[0].old_value = OG_ORCAP_H_OLD;
    p[0].new_value = ogate_encode_movw(1u, th);   /* movw r1,#th */
    p[0].size = 4;
    p[0].keep_rom_memtype = 1;
    p[0].description = "ogate ORCA param height";

    rc_res = mmu_reserve_pages_for_patches(p, 1);
    rc     = apply_patches(p, 1);
    snprintf(b, sizeof(b), "orcaparam apply th=%d rc_res=%d rc=%d new=0x%08X\n",
             (int)th, rc_res, rc, (unsigned)p[0].new_value);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_orcap_applied = 1;
        /* Post-apply readback (same shape as verify prints). */
        snprintf(b, sizeof(b), "  orcaparam: @0x%08X = 0x%08X  %s\n",
                 (unsigned)OG_ORCAP_H,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAP_H,
                 *(volatile uint32_t *)(uintptr_t)OG_ORCAP_H != OG_ORCAP_H_OLD
                     ? "PATCHED" : "stock(2160)");
        ogate_log(b);
        NotifyBox(3500, "OG ORCA param: height %d", (int)th);
    }
    else
    {
        NotifyBox(3500, "OG ORCA param failed rc=0x%x", (unsigned)rc);
    }
}

/* Patch #12 (V3.7): Upstream ORCA / MovieRecorder / DevelopIO 4K height (9 slots).
 * Proven by arm-none-eabi-objdump against gang100.bin (R8 1.5.0):
 *   1) OrcaDS::OrcaCtrlUtil.c @ 0xE09D1BF2 (size switch, identical to EncDrvWrapper):
 *      - 0xE09D1C08: TBB idx5 (UHD 3840) 0x12 -> 0x0F (jumps to 0xE09D1C22)
 *      - 0xE09D1C22..C2F: movw r0,#3840; str r0,[r1]; movw r0,#th; str r0,[r2]; pop
 *      (5 aligned 32-bit words: 0xE09D1C08, C20, C24, C28, C2C; leaves FHD=1080 & 8K=4320 intact)
 *   2) MovieDS::MovieRecorder.c #1 @ 0xE07BCDE0: mov.w r2,#2160 -> movw r2,#th (1 word)
 *   3) MovieDS::MovieRecorder.c #2 @ 0xE07BD136 (halfword-aligned -> 2 aligned words
 *      0xE07BD134 & 0xE07BD138): mov.w r2,#2160 -> movw r2,#th
 *   4) DevCommon/DevelopIO.c @ 0xE0B84F24: mov.w r4,#2160 -> movw r4,#th (1 word) */
#define OG_ORCAC_TBB      0xE09D1C08u
#define OG_ORCAC_TBB_OLD  0x17241224u
#define OG_ORCAC_TBB_NEW  0x17240F24u
#define OG_ORCAC_C20      0xE09D1C20u
#define OG_ORCAC_C20_OLD  0xF44FBD70u
#define OG_ORCAC_C24      0xE09D1C24u
#define OG_ORCAC_C24_OLD  0xE0015080u
#define OG_ORCAC_C28      0xE09D1C28u
#define OG_ORCAC_C28_OLD  0x6070F44Fu
#define OG_ORCAC_C2C      0xE09D1C2Cu
#define OG_ORCAC_C2C_OLD  0x60136008u
#define OG_ORCAC_C2C_NEW  0xBD706010u
#define OG_MOVREC1_H      0xE07BCDE0u
#define OG_MOVREC1_H_OLD  0x6207F44Fu
#define OG_MOVREC2_LO     0xE07BD134u
#define OG_MOVREC2_LO_OLD 0xF44F5A87u
#define OG_MOVREC2_HI     0xE07BD138u
#define OG_MOVREC2_HI_OLD 0xF44F6207u
#define OG_DEVIO_H        0xE0B84F24u
#define OG_DEVIO_H_OLD    0x6407F44Fu

static void ogate_orcactrl_apply(void *priv, int delta)
{
    struct patch p[9];
    char b[220];
    int rc, rc_res;
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint32_t m3840 = ogate_encode_movw(0u, 3840u);
    uint32_t m0    = ogate_encode_movw(0u, th);
    uint32_t m2    = ogate_encode_movw(2u, th);

    (void)priv;
    (void)delta;
    if (og_orcactrl_applied) { NotifyBox(2500, "OG: ORCA ctrl already patched"); return; }
    ogate_mode_line();
    memset(p, 0, sizeof(p));

    p[0].addr = (uint8_t *)(uintptr_t)OG_ORCAC_TBB;
    p[0].old_value = OG_ORCAC_TBB_OLD;
    p[0].new_value = OG_ORCAC_TBB_NEW;
    p[0].size = 4; p[0].keep_rom_memtype = 1;
    p[0].description = "ogate OrcaCtrlUtil TBB";

    p[1].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C20;
    p[1].old_value = OG_ORCAC_C20_OLD;
    p[1].new_value = 0xBD70u | ((m3840 & 0xFFFFu) << 16);
    p[1].size = 4; p[1].keep_rom_memtype = 1;
    p[1].description = "ogate OrcaCtrlUtil C20";

    p[2].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C24;
    p[2].old_value = OG_ORCAC_C24_OLD;
    p[2].new_value = (m3840 >> 16) | 0x60080000u;
    p[2].size = 4; p[2].keep_rom_memtype = 1;
    p[2].description = "ogate OrcaCtrlUtil C24";

    p[3].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C28;
    p[3].old_value = OG_ORCAC_C28_OLD;
    p[3].new_value = m0;
    p[3].size = 4; p[3].keep_rom_memtype = 1;
    p[3].description = "ogate OrcaCtrlUtil C28";

    p[4].addr = (uint8_t *)(uintptr_t)OG_ORCAC_C2C;
    p[4].old_value = OG_ORCAC_C2C_OLD;
    p[4].new_value = OG_ORCAC_C2C_NEW;
    p[4].size = 4; p[4].keep_rom_memtype = 1;
    p[4].description = "ogate OrcaCtrlUtil C2C";

    p[5].addr = (uint8_t *)(uintptr_t)OG_MOVREC1_H;
    p[5].old_value = OG_MOVREC1_H_OLD;
    p[5].new_value = m2;
    p[5].size = 4; p[5].keep_rom_memtype = 1;
    p[5].description = "ogate MovieRecorder #1 H";

    p[6].addr = (uint8_t *)(uintptr_t)OG_MOVREC2_LO;
    p[6].old_value = OG_MOVREC2_LO_OLD;
    p[6].new_value = 0x5A87u | ((m2 & 0xFFFFu) << 16);
    p[6].size = 4; p[6].keep_rom_memtype = 1;
    p[6].description = "ogate MovieRecorder #2 H lo";

    p[7].addr = (uint8_t *)(uintptr_t)OG_MOVREC2_HI;
    p[7].old_value = OG_MOVREC2_HI_OLD;
    p[7].new_value = (m2 >> 16) | 0xF44F0000u;
    p[7].size = 4; p[7].keep_rom_memtype = 1;
    p[7].description = "ogate MovieRecorder #2 H hi";

    /* OG_DEVIO_H (0xE0B84F24) omitted: debug .YUV dump only, saves 1 full 64 kB MMU page. */
    rc_res = mmu_reserve_pages_for_patches(p, 8);
    rc     = apply_patches(p, 8);
    snprintf(b, sizeof(b),
             "orcactrl apply n=8 th=%d rc_res=%d rc=%d tbb=0x%08X mr1=0x%08X\n",
             (int)th, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        og_orcactrl_applied = 1;
        NotifyBox(3500, "OG ORCA/Rec/Dev: 3840x%d", (int)th);
    }
    else
    {
        NotifyBox(3500, "OG orcactrl failed rc=0x%x", (unsigned)rc);
    }
}

/* Patch #13 (V4.0, R6 OG_BLOB_PTRS 1:1 port — surgical Slot #7 3496 -> 4120):
 * Proven by objdump of ImageSequence::ImageSequenceParam.c @ 0xE0B73512,
 * real R8 hardware blobs (OG_CMOS_HW.BIN / OG_DIGIC_HW.BIN), and CRASH32.LOG:
 *   *(0x00009384) = LIVE CMOS BLOB POINTER  (real R8: 0x42EE2944)
 *   *(0x00009388) = LIVE DIGIC BLOB POINTER (real R8: 0x42EEC15C)
 *
 * Exact R6 formula (+624 rows = +156 quads of 4 rows):
 *   - 5 DIGIC window regs (0xD2412B04/0C/10, 0xD2412594/A4): 0x0DA7 -> 0x1017
 *   - BOTH DIGIC readout HD-1 copies (0xD2413064 @ +0x3EC4 & +0x4B4C):
 *       0x041B (1051) + 156 = 0x04B7 (1207)  (exact R6 formula: +delta_quads!)
 *   - 1 CMOS ModeInit row-count word (+0x43B0):
 *       0x03690001 (873) -> 0x04050001 (1029, +156 quads = 4120 rows)
 *   - Leaves ALL Movie/DAF/INT-10h registers of Slot #7 100% untouched (avoiding
 *     Prima::SensorDriverState.c:2858 INT-10h assert seen when cloning Slot #1).
 * Zero MAX_PATCHES slots (RAM write). Full stock verification + clean revert. */
#define OG_R8_CMOS_PTR   0x00009384u
#define OG_R8_DIGIC_PTR  0x00009388u

struct og_digic_cell { uint32_t off, reg, stock, val; };
static const struct og_digic_cell og_r8_digic_cells[7] = {
    { 0x1CFCu, 0xD2412B04u, 0x0DA7182Fu, 0x1017182Fu }, /* Block B: HEAD win */
    { 0x1D0Cu, 0xD2412B0Cu, 0x0DA7182Fu, 0x1017182Fu }, /* Block B: HEAD win */
    { 0x1D14u, 0xD2412B10u, 0x0DA70000u, 0x10170000u }, /* Block B: HEAD height */
    { 0x3EC4u, 0xD2413064u, 0x0000041Bu, 0x000004B7u }, /* Block C: READOUT 1 (+156) */
    { 0x3F5Cu, 0xD2412594u, 0x0DA7182Fu, 0x1017182Fu }, /* Block C: DIGIC read win */
    { 0x3F6Cu, 0xD24125A4u, 0x0DA7182Fu, 0x1017182Fu }, /* Block C: DIGIC read win */
    { 0x4B4Cu, 0xD2413064u, 0x0000041Bu, 0x000004B7u }, /* Block D: READOUT 2 (+156) */
};
#define OG_R8_CMOS_ROWS_OFF  0x43B0u
#define OG_R8_CMOS_ROWS_OLD  0x03690001u
#define OG_R8_CMOS_ROWS_NEW  0x04050001u

struct og_cmos_cell { uint32_t off, stock, val; };
static const struct og_cmos_cell og_r8_cmos_cells[5] = {
    { 0x4388u,              0x00181F00u,         0x00001F00u         }, /* ModeInit +0x0a8 */
    { 0x438Cu,              0x06813367u,         0x06800000u         }, /* ModeInit +0x0ac */
    { 0x4390u,              0x001B040Au,         0x001B02CBu         }, /* ModeInit +0x0b0 V_START (-319 rows) */
    { 0x4394u,              0x069B0040u,         0x069D0020u         }, /* ModeInit +0x0b4 */
    { OG_R8_CMOS_ROWS_OFF,  OG_R8_CMOS_ROWS_OLD, OG_R8_CMOS_ROWS_NEW }, /* ModeInit +0x0d0 3496 -> 4120 */
};

static uint32_t og_sblob_cmos;
static uint32_t og_sblob_digic;

static int ogate_ram_ptr_ok(uint32_t v)
{
    uint32_t p = v & ~0x40000000u;
    return p >= 0x00010000u && p < 0x20000000u;
}

/* Safe point: never hot-patch while H.264 recording is active.
 * Outside REC, allow immediate 1-click apply/revert from the ML menu. */
static int ogate_safe_point(void)
{
    /* Never apply 62 ROM/RAM patches + SGI CPU1 stops while Movie LiveView is
     * actively streaming (starves Prima::SensorDriverState INT-10h, miss=52).
     * Safe in Photo mode, PLAY mode, or Canon MENU (lv==0). */
    return !RECORDING && !(is_movie_mode() && lv);
}

static void ogate_restore_blobs_ram(void)
{
    int i;
    if (ogate_ram_ptr_ok(og_sblob_digic))
    {
        for (i = 0; i < 7; i++)
        {
            uint32_t da = og_sblob_digic + og_r8_digic_cells[i].off + 4u;
            *(volatile uint32_t *)(uintptr_t)da = og_r8_digic_cells[i].stock;
            ogate_clean_ram_u32(da);
        }
    }
    if (ogate_ram_ptr_ok(og_sblob_cmos))
    {
        for (i = 0; i < 5; i++)
        {
            uint32_t ca = og_sblob_cmos + og_r8_cmos_cells[i].off;
            *(volatile uint32_t *)(uintptr_t)ca = og_r8_cmos_cells[i].stock;
            ogate_clean_ram_u32(ca);
        }
    }
}

/* Shared RAW-pipe prerequisite block (Direction A and legacy both use it).
 * These must be in place BEFORE the sensor readout widens: OutImageSize 4120,
 * AE 24x16 grid, SAP/HIVSHD, MvRawPro, SapInOut, ObInteg, MemoryNavigator m7,
 * and the 3:2 scaler upgrade.  with_timing adds the T0/T4 row-time bump that
 * only the legacy Slot #6 path needs (factory Slot #0 readout is 1030 HDs). */
static int ogate_rawpipe_apply(int with_timing)
{
    int did_imgh = 0, did_ae = 0, did_timing = 0, did_sapall = 0;
    int did_mvraw = 0, did_sapio = 0, did_obi = 0;
    int did_shditg = 0, did_cshd = 0;

    if (!og_imgh_applied)
    {
        ogate_imgsize_apply(0, 0);
        if (!og_imgh_applied)
        {
            ogate_log("rawpipe: aborted - OutImageSize 4120 patch failed\n");
            NotifyBox(4000, "OG: OutImageSize failed");
            return 0;
        }
        did_imgh = 1;
    }
    if (!og_ae_applied)
    {
        ogate_ae_grid_apply(0, 0);
        if (!og_ae_applied)
        {
            ogate_log("rawpipe: aborted - AE grid patch failed (preventing Err 70)\n");
            NotifyBox(4000, "OG: AE grid failed");
            goto fail_rollback;
        }
        did_ae = 1;
    }
    if (with_timing && !og_timing_applied)
    {
        ogate_timing_apply(0, 0);
        if (!og_timing_applied)
        {
            ogate_log("rawpipe: aborted - timing T0..T6 patch failed\n");
            NotifyBox(4000, "OG: timing failed");
            goto fail_rollback;
        }
        did_timing = 1;
    }
    if (!og_sapall_applied)
    {
        ogate_sap_all_apply(0, 0);
        if (!og_sapall_applied)
        {
            ogate_log("rawpipe: aborted - SAP/HIVSHD patch failed\n");
            NotifyBox(4000, "OG: SAP failed");
            goto fail_rollback;
        }
        did_sapall = 1;
    }
    if (!og_mvraw_applied)
    {
        ogate_mvraw_apply(0, 0);
        if (!og_mvraw_applied)
        {
            ogate_log("rawpipe: aborted - MvRawPro patch failed\n");
            NotifyBox(4000, "OG: MvRawPro failed");
            goto fail_rollback;
        }
        did_mvraw = 1;
    }
    if (!og_sapio_applied)
    {
        ogate_sapinout_apply(0, 0);
        if (!og_sapio_applied)
        {
            ogate_log("rawpipe: aborted - SapInOut patch failed\n");
            NotifyBox(4000, "OG: SapInOut failed");
            goto fail_rollback;
        }
        did_sapio = 1;
    }
    if (!og_obi_applied)
    {
        ogate_obinteg_apply(0, 0);
        if (!og_obi_applied)
        {
            ogate_log("rawpipe: aborted - ObInteg patch failed\n");
            NotifyBox(4000, "OG: ObInteg failed");
            goto fail_rollback;
        }
        did_obi = 1;
    }
    if (!og_shditg_applied)
    {
        ogate_shditg_apply(0, 0);
        if (!og_shditg_applied)
        {
            ogate_log("rawpipe: aborted - ShadingItg patch failed\n");
            NotifyBox(4000, "OG: ShadingItg failed");
            goto fail_rollback;
        }
        did_shditg = 1;
    }
    if (!og_cshd_applied)
    {
        ogate_cshd_apply(0, 0);
        if (!og_cshd_applied)
        {
            ogate_log("rawpipe: aborted - ColorCshd patch failed\n");
            NotifyBox(4000, "OG: ColorCshd failed");
            goto fail_rollback;
        }
        did_cshd = 1;
    }
    if (!og_mnav_applied) ogate_mnav_apply(0, 0);
    if (!og_mnav_applied) ogate_log("rawpipe: mnav m7 skipped\n");

    og_inh = 1;
    ogate_scaler_upgrade_inh();
    return 1;

fail_rollback:
    ogate_sblob_rollback(did_imgh, did_ae, did_timing, did_sapall,
                         did_mvraw, did_sapio, did_obi, did_shditg, did_cshd);
    return 0;
}

static void ogate_sensor_blob_apply(void *priv, int delta)
{
    char b[200];
    uint32_t cmos, dig;
    int i;

    (void)priv;
    (void)delta;
    if (og_sblob_applied) { NotifyBox(2500, "OG: sensor 3:2 blob already patched"); return; }
    if (RECORDING)
    {
        og_sblob_pending = 0;
        ogate_log("sblob: refused while RECORDING\n");
        NotifyBox(3000, "OG: Stop recording first");
        return;
    }
    if (!ogate_safe_point())
    {
        og_sblob_pending = 1;
        ogate_log("sblob: deferred until safe point (press MENU or Photo mode)\n");
        NotifyBox(4000, "OG: Press Canon MENU or Photo mode to apply Sensor 3:2");
        return;
    }
    og_sblob_pending = 0;
    ogate_mode_line();

    cmos = *(volatile uint32_t *)(uintptr_t)OG_R8_CMOS_PTR;
    dig  = *(volatile uint32_t *)(uintptr_t)OG_R8_DIGIC_PTR;
    if (!ogate_ram_ptr_ok(cmos) || !ogate_ram_ptr_ok(dig))
    {
        snprintf(b, sizeof(b), "sblob: bad ptrs cmos=0x%08X dig=0x%08X\n",
                 (unsigned)cmos, (unsigned)dig);
        ogate_log(b);
        NotifyBox(3500, "OG sblob: bad ptrs");
        return;
    }

    /* Verify ALL 7 DIGIC cells + 5 CMOS cells match stock before writing anything. */
    for (i = 0; i < 7; i++)
    {
        uint32_t r = *(volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[i].off);
        uint32_t v = *(volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[i].off + 4u);
        if (r != og_r8_digic_cells[i].reg || v != og_r8_digic_cells[i].stock)
        {
            snprintf(b, sizeof(b),
                     "sblob: DIGIC[%d] mismatch @+0x%04X got reg=0x%08X val=0x%08X\n",
                     i, (unsigned)og_r8_digic_cells[i].off, (unsigned)r, (unsigned)v);
            ogate_log(b);
            NotifyBox(3500, "OG sblob: DIGIC[%d] mismatch", i);
            return;
        }
    }
    for (i = 0; i < 5; i++)
    {
        uint32_t cv = *(volatile uint32_t *)(uintptr_t)(cmos + og_r8_cmos_cells[i].off);
        if (cv != og_r8_cmos_cells[i].stock)
        {
            snprintf(b, sizeof(b), "sblob: CMOS[%d] +0x%04X mismatch got 0x%08X\n",
                     i, (unsigned)og_r8_cmos_cells[i].off, (unsigned)cv);
            ogate_log(b);
            NotifyBox(3500, "OG sblob: CMOS[%d] mismatch", i);
            return;
        }
    }

    if (!ogate_rawpipe_apply(1)) return;

    for (i = 0; i < 7; i++)
    {
        uint32_t da = dig + og_r8_digic_cells[i].off + 4u;
        *(volatile uint32_t *)(uintptr_t)da = og_r8_digic_cells[i].val;
        ogate_clean_ram_u32(da);
    }
    for (i = 0; i < 5; i++)
    {
        uint32_t ca = cmos + og_r8_cmos_cells[i].off;
        *(volatile uint32_t *)(uintptr_t)ca = og_r8_cmos_cells[i].val;
        ogate_clean_ram_u32(ca);
    }

    og_sblob_cmos = cmos;
    og_sblob_digic = dig;
    og_sblob_applied = 1;
    og_inh = 1;
    ogate_scaler_upgrade_inh();
    ogate_arm_mode_snapshot();
    snprintf(b, sizeof(b),
             "sblob apply OK: cmos=0x%08X dig=0x%08X (7 DIGIC [0x4B7] + 5 CMOS -> 4120, rawpipe ON)\n",
             (unsigned)cmos, (unsigned)dig);
    ogate_log(b);
    NotifyBox(4000, "OG Sensor 3:2 + RAW Pipe ON");
}

/* Patch #14 (V4.1, R6 og_ae_words 1:1 port — 7 ROM slots):
 * R8 16:9 4K AE 24x16 block grid & window @ 0xE13AB650..0xE13AB68C, matched to
 * Canon's own 3:2 4000-row entry immediately above it @ 0xE13AB610..0xE13AB64C:
 *   0xE13AB654: grid y     428  -> 108
 *   0xE13AB65C: grid H     3360 -> 4000
 *   0xE13AB670: block H1   210  -> 250
 *   0xE13AB674: block H2   210  -> 250
 *   0xE13AB678: block H3   210  -> 250
 *   0xE13AB684: win  y     420  -> 108
 *   0xE13AB68C: win  H     3376 -> 4000
 * On R6 (og_r6_190.h.txt:244-259), leaving the 16:9 AE window shorter than the
 * 3:2 sensor readout overflowed the HEAD buffer (BUF_A -> Err 70). */
#define OG_CELL_MERGE_GAP 0x100u

static int ogate_apply_cells(const struct og_ae_cell *cells, int count,
                             const char *desc, uint32_t *out_addrs,
                             int *out_n, int *rc_res_out, int is_insn)
{
    int idx[24];
    struct patch p[24];
    uint8_t *bufs[24];
    int i, j, k, m, np = 0, nbuf = 0, err = 0, rc_res = 0;

    if (out_n) *out_n = 0;
    if (rc_res_out) *rc_res_out = 0;
    if (count <= 0 || count > 24) return -1;

    for (i = 0; i < count; i++) idx[i] = i;
    for (i = 0; i < count; i++)
        for (j = i + 1; j < count; j++)
            if (cells[idx[j]].addr < cells[idx[i]].addr)
            {
                int t = idx[i]; idx[i] = idx[j]; idx[j] = t;
            }

    memset(p, 0, sizeof(p));
    memset(bufs, 0, sizeof(bufs));
    for (i = 0; i < count && !err; )
    {
        uint32_t start = cells[idx[i]].addr;
        uint32_t end = start + 4u;
        uint32_t len;
        k = i + 1;
        while (k < count &&
               (cells[idx[k]].addr & 0xFFFF0000u) == (start & 0xFFFF0000u) &&
               cells[idx[k]].addr >= end &&
               (cells[idx[k]].addr - end) < OG_CELL_MERGE_GAP)
        {
            end = cells[idx[k]].addr + 4u;
            k++;
        }
        len = end - start;
        p[np].addr = (uint8_t *)(uintptr_t)start;
        p[np].size = len;
        p[np].is_instruction = (uint8_t)(is_insn ? 1 : 0);
        p[np].keep_rom_memtype = 1;
        p[np].description = desc;
        if (len == 4u)
        {
            uint32_t cur = *(volatile uint32_t *)(uintptr_t)start;
            if (cur != cells[idx[i]].stock)
            {
                err = E_PATCH_OLD_VALUE_MISMATCH;
                break;
            }
            p[np].old_value = cells[idx[i]].stock;
            p[np].new_value = cells[idx[i]].val;
        }
        else
        {
            uint8_t *buf = malloc(2u * len);
            uint8_t *oldb, *newb;
            if (!buf) { err = E_PATCH_CANNOT_MALLOC; break; }
            bufs[nbuf++] = buf;
            oldb = buf;
            newb = buf + len;
            memcpy(oldb, (const void *)(uintptr_t)start, len);
            memcpy(newb, (const void *)(uintptr_t)start, len);
            for (m = i; m < k; m++)
            {
                uint32_t off = cells[idx[m]].addr - start;
                uint32_t cur = 0;
                memcpy(&cur, oldb + off, 4u);
                if (cur != cells[idx[m]].stock)
                {
                    err = E_PATCH_OLD_VALUE_MISMATCH;
                    break;
                }
                memcpy(newb + off, &cells[idx[m]].val, 4u);
            }
            if (err) break;
            p[np].old_values = oldb;
            p[np].new_values = newb;
        }
        if (out_addrs) out_addrs[np] = start;
        np++;
        i = k;
    }

    if (!err)
    {
        rc_res = mmu_reserve_pages_for_patches(p, (unsigned)np);
        if (rc_res_out) *rc_res_out = rc_res;
        err = apply_patches(p, (unsigned)np);
    }
    for (i = 0; i < nbuf; i++) free(bufs[i]);
    if (err == E_PATCH_OK && out_n) *out_n = np;
    return err;
}

static void ogate_unpatch_addrs(const uint32_t *addrs, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--)
        unpatch_memory((uintptr_t)addrs[i]);
}

static void ogate_apply_lit_patch(uint32_t lit_addr, uint32_t stock, uint32_t new_val,
                                  const char *desc, const char *tag, int *flag)
{
    struct patch p[1];
    char b[180];
    int rc, rc_res;
    uint32_t cur = *(volatile uint32_t *)(uintptr_t)lit_addr;

    if (*flag) return;
    if (cur != stock)
    {
        snprintf(b, sizeof(b), "%s: lit @0x%08X is 0x%08X not 0x%08X\n",
                 tag, (unsigned)lit_addr, (unsigned)cur, (unsigned)stock);
        ogate_log(b);
        return;
    }
    memset(p, 0, sizeof(p));
    p[0].addr = (uint8_t *)(uintptr_t)lit_addr;
    p[0].old_value = stock;
    p[0].new_value = new_val;
    p[0].size = 4;
    p[0].keep_rom_memtype = 1;
    p[0].description = desc;
    rc_res = mmu_reserve_pages_for_patches(p, 1u);
    rc = apply_patches(p, 1u);
    snprintf(b, sizeof(b), "%s apply lit=0x%08X rc_res=%d rc=%d dst=0x%08X\n",
             tag, (unsigned)lit_addr, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)lit_addr);
    ogate_log(b);
    if (rc == E_PATCH_OK) *flag = 1;
}

static const struct og_ae_cell og_r8_ae_cells[14] = {
    /* AEITGSmt Table 1 e[2] @ 0xE13AB650..0xE13AB68C */
    { 0xE13AB654u,  428u,  108u },
    { 0xE13AB65Cu, 3360u, 4000u },
    { 0xE13AB670u,  210u,  250u },
    { 0xE13AB674u,  210u,  250u },
    { 0xE13AB678u,  210u,  250u },
    { 0xE13AB684u,  420u,  108u },
    { 0xE13AB68Cu, 3376u, 4000u },
    /* AEITGSmt Table 3 e[2] @ 0xE13ABCD0..0xE13ABD0C */
    { 0xE13ABCD4u,  330u,   26u },
    { 0xE13ABCDCu, 3360u, 3968u },
    { 0xE13ABCF0u,  210u,  248u },
    { 0xE13ABCF4u,  210u,  248u },
    { 0xE13ABCF8u,  210u,  248u },
    { 0xE13ABD04u,  422u,  110u },
    { 0xE13ABD0Cu, 3372u, 3996u },
};
static uint32_t og_ae_paddrs[14];
static int og_ae_np;

static void ogate_ae_grid_apply(void *priv, int delta)
{
    char b[160];
    int rc, rc_res = 0;

    (void)priv;
    (void)delta;
    if (og_ae_applied) { NotifyBox(2500, "OG: AE grid already patched"); return; }
    rc = ogate_apply_cells(og_r8_ae_cells, 14, "ogate AE 3:2 grid",
                           og_ae_paddrs, &og_ae_np, &rc_res, 0);
    snprintf(b, sizeof(b), "aegrid apply n=14 (%d slots) rc_res=%d rc=%d winH=%d\n",
             og_ae_np, rc_res, rc, (int)*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu);
    ogate_log(b);
    if (rc == E_PATCH_OK) og_ae_applied = 1;
}

/* Patch #17 (V4.4, R6 og_canvas_words 1:1 port - 1 merged ROM slot):
 * R6 header: Canon puts AF area / AF frame / face+eye frames in FaceYuv coordinates
 * and maps them onto a canvas that is (3H/2, H) when 3H > 2W, else a HARD-CODED
 * 640x426 - so a 640x360 movie FaceYuv is squeezed into the middle 360 of 426 and
 * faces were drawn up to 15 px low. R6's else branch makes the canvas
 * (W, W - H/2 - 1): 640x360 -> 640x459.
 *
 * R8 stock else branch @ 0xE066BF4A (module = the E066Bxxx FaceYuv/DAF cluster):
 *   e066bf4a  mov.w r1,#640       (0x7120F44F)
 *   e066bf4e  strh  r1,[r0,#0]
 *   e066bf50  mov.w r1,#426       (0x71D5F44F)
 *   e066bf54  strh  r1,[r0,#2]
 * R8 patch (verified by objdump simulation, identical semantics to R6):
 *   e066bf48  b.n + ; strh r2,[r0]        strh r2,[r0]
 *   e066bf4c  sub.w r1,r2,r1,lsr #1       H = W - H/2
 *   e066bf50  subs r1,#1 ; nop            ... - 1 */
static const struct og_ae_cell og_r8_canvas_cells[3] = {
    { 0xE066BF48u, 0xF44FE004u, 0x8002E004u }, /* strh r2,[r0]  (canvas W = frame W) */
    { 0xE066BF4Cu, 0x80017120u, 0x0151EBA2u }, /* sub.w r1,r2,r1,lsr #1 = W - H/2 */
    { 0xE066BF50u, 0x71D5F44Fu, 0xBF003901u }, /* subs r1,#1 ; nop */
};
static uint32_t og_canvas_paddrs[3];
static int og_canvas_np;

static void ogate_canvas_apply(void *priv, int delta)
{
    char b[170];
    int rc, rc_res = 0;

    (void)priv;
    (void)delta;
    if (og_canvas_applied) { NotifyBox(2500, "OG: canvas already patched"); return; }
    rc = ogate_apply_cells(og_r8_canvas_cells, 3, "ogate AF/face canvas",
                           og_canvas_paddrs, &og_canvas_np, &rc_res, 1);
    snprintf(b, sizeof(b), "canvas apply n=3 (%d slots) rc_res=%d rc=%d w0=0x%08X\n",
             og_canvas_np, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE066BF48u);
    ogate_log(b);
    if (rc == E_PATCH_OK) { og_canvas_applied = 1; NotifyBox(3000, "OG canvas: W x (W-H/2-1)"); }
}

/* Patch #21 (Dot 2 — R6 OG_POST_* + OG_CROP_TBL 1:1 port, 0 ROM patch slots):
 * R8 MvPostDevelop .data pointer table in live RAM:
 *   slots 0..3 @ { 0x0003D1C4, 0x0003D1C8, 0x0003D1CC, 0x0003D1D4 } (Digital IS OFF)
 *   slot  4    @   0x0003D1D8 (p=5, Digital IS Standard: 4264x2400 -> 4264x2844)
 *   stock ROM  = { 0xE22636C4, 0xE22637D4, 0xE22638E4, 0xE22656A4, 0xE22657B4 } (0x110 B each)
 *   display crop tables: 0xE2262FE4 (slots 0..2) and 0xE2263444 (slots 3..4), 0xA0 B each. */
#define OG_POST_SLOTS_N 5
static const uint32_t og_post_slots[OG_POST_SLOTS_N] = {
    0x0003D1C4u, 0x0003D1C8u, 0x0003D1CCu, 0x0003D1D4u, 0x0003D1D8u
};
static const uint32_t og_post_stock[OG_POST_SLOTS_N] = {
    0xE22636C4u, 0xE22637D4u, 0xE22638E4u, 0xE22656A4u, 0xE22657B4u
};
static const uint32_t og_crop_stock[2] = { 0xE2262FE4u, 0xE2263444u };
#define OG_POST_REC_LEN 0x110u
#define OG_CROP_LEN     0xA0u
/* 12-byte PostDev offset table ({zoom, (y_off<<16)|x_off, 0}) for centered
 * widescreen crop (th < 2160: XPan 1424, Scope 1608, Univisium 1920, DCI 2024). */
static uint32_t og_post_ofs[3] __attribute__((aligned(32)));

/* Live View LCD/EVF 16:9 letterbox window rows in .data RAM (0 ROM slots).
 * Same verified addresses as xpan_mmu.c lv_rows_alt:
 *   0x00022B84 LCD  (900x600 area, stock 506 @ y=47)
 *   0x00022D64 EVF1 (1024x682 area, stock 576 @ y=53)
 *   0x00022F44 EVF2 (900x600 area, stock 506 @ y=131, y_pad=84) */
struct og_lv_win_row {
    uint32_t addr;
    uint16_t win_w, area_h, y_pad;
    uint32_t stk_h, stk_y;
};
static const struct og_lv_win_row og_lv_win_rows[3] = {
    { 0x00022B84u,  900u, 600u,  0u, 506u,  47u },
    { 0x00022D64u, 1024u, 682u,  0u, 576u,  53u },
    { 0x00022F44u,  900u, 600u, 84u, 506u, 131u },
};
static int og_lv_win_applied;

static void ogate_lv_win_apply(uint32_t th)
{
    int i;
    char b[160];
    if (!og_lvfull || og_lv_win_applied || th <= 2160u) return;
    for (i = 0; i < 3; i++)
    {
        uint32_t a = og_lv_win_rows[i].addr;
        if (*(volatile uint32_t *)(uintptr_t)(a + 0x14u) != og_lv_win_rows[i].stk_h ||
            *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) != og_lv_win_rows[i].stk_h ||
            *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) != og_lv_win_rows[i].stk_y)
        {
            snprintf(b, sizeof(b), "lv_win: row[%d]@0x%08X not stock - skipped\n", i, (unsigned)a);
            ogate_log(b);
            return;
        }
    }
    for (i = 0; i < 3; i++)
    {
        uint32_t a = og_lv_win_rows[i].addr;
        uint32_t h = (((uint32_t)og_lv_win_rows[i].win_w * th + 1920u) / 3840u) & ~1u;
        uint32_t y;
        if (h > og_lv_win_rows[i].area_h) h = og_lv_win_rows[i].area_h;
        if (h < 120u) h = 120u;
        y = (uint32_t)og_lv_win_rows[i].y_pad + ((uint32_t)og_lv_win_rows[i].area_h - h) / 2u;
        *(volatile uint32_t *)(uintptr_t)(a + 0x14u) = h;
        *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) = h;
        *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) = y;
    }
    ogate_clean_ram_range(0x00022B80u, 0x420u);
    og_lv_win_applied = 1;
    snprintf(b, sizeof(b), "lv_win apply OK: th=%d LCD=%dx%d y=%d EVF1=%dx%d y=%d (0 ROM)\n",
             (int)th, 900, (int)*(volatile uint32_t *)(uintptr_t)0x00022B98u,
             (int)*(volatile uint32_t *)(uintptr_t)0x00022BB0u,
             1024, (int)*(volatile uint32_t *)(uintptr_t)0x00022D78u,
             (int)*(volatile uint32_t *)(uintptr_t)0x00022D90u);
    ogate_log(b);
}

static void ogate_lv_win_revert(void)
{
    int i;
    if (!og_lv_win_applied) return;
    for (i = 0; i < 3; i++)
    {
        uint32_t a = og_lv_win_rows[i].addr;
        *(volatile uint32_t *)(uintptr_t)(a + 0x14u) = og_lv_win_rows[i].stk_h;
        *(volatile uint32_t *)(uintptr_t)(a + 0x1Cu) = og_lv_win_rows[i].stk_h;
        *(volatile uint32_t *)(uintptr_t)(a + 0x2Cu) = og_lv_win_rows[i].stk_y;
    }
    ogate_clean_ram_range(0x00022B80u, 0x420u);
    og_lv_win_applied = 0;
}

static void ogate_postdev_refresh_ratio(uint32_t th, uint32_t inH)
{
    uint32_t g, dis_h = ((th * 10u + 4u) / 9u) & ~1u, g5;
    int i;
    if (!og_postdev_applied || !og_post_copy) return;
    g = ogate_gcd(th, inH);
    g5 = ogate_gcd(dis_h, inH);
    for (i = 0; i < OG_POST_SLOTS_N; i++)
    {
        uint8_t *post = og_post_copy + (uint32_t)i * OG_POST_REC_LEN;
        if (i == 4)
        {
            *(uint32_t *)(void *)(post + 0xC8u) = dis_h / g5;
            *(uint32_t *)(void *)(post + 0xD0u) = inH / g5;
        }
        else
        {
            *(uint32_t *)(void *)(post + 0xC8u) = th / g;
            *(uint32_t *)(void *)(post + 0xD0u) = inH / g;
        }
    }
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_copy,
                          (uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);
}

static void ogate_postdev_apply(void *priv, int delta)
{
    char b[200];
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint32_t dis_h = ((th * 10u + 4u) / 9u) & ~1u;
    uint32_t inH = 3374u;
    uint32_t g, g5;
    int i;

    (void)priv;
    (void)delta;
    if (og_postdev_applied) return;
    if (th >= 2160u && (og_inh != 0 || og_sblob_applied))
        inH = 4000u;

    for (i = 0; i < OG_POST_SLOTS_N; i++)
    {
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)og_post_slots[i];
        const uint8_t *rom = (const uint8_t *)(uintptr_t)og_post_stock[i];
        int cidx = (i >= 3) ? 1 : 0;
        uint32_t exp_h = (i == 4) ? 2400u : 2160u;
        uint32_t exp_f4 = (i == 4) ? 0x095F10A7u : 0x086F0EFFu;
        uint32_t exp_104 = (i == 4) ? 0x00000000u : 0x086F0EFFu;
        if (cur != og_post_stock[i] ||
            *(const uint32_t *)(const void *)(rom + 0x34u) != 1080u ||
            *(const uint32_t *)(const void *)(rom + 0x3Cu) != 1080u ||
            *(const uint32_t *)(const void *)(rom + 0x58u) != exp_h ||
            *(const uint32_t *)(const void *)(rom + 0x68u) != (exp_h - 1u) ||
            *(const uint32_t *)(const void *)(rom + 0xB0u) != og_crop_stock[cidx] ||
            *(const uint32_t *)(const void *)(rom + 0xF4u) != exp_f4 ||
            *(const uint32_t *)(const void *)(rom + 0x104u) != exp_104)
        {
            snprintf(b, sizeof(b), "postdev: slot[%d]=0x%08X stock mismatch\n",
                     i, (unsigned)cur);
            ogate_log(b);
            return;
        }
    }

    if (!og_post_copy) og_post_copy = malloc((uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);
    if (!og_crop_copy) og_crop_copy = malloc(2u * OG_CROP_LEN);
    if (!og_post_copy || !og_crop_copy)
    {
        ogate_log("postdev: malloc failed\n");
        return;
    }

    for (i = 0; i < 2; i++)
    {
        uint8_t *crop = og_crop_copy + (uint32_t)i * OG_CROP_LEN;
        memcpy(crop, (const void *)(uintptr_t)og_crop_stock[i], OG_CROP_LEN);
        if (th > 2160u)
            *(uint32_t *)(void *)(crop + 0x04u) = (th - 2160u) / 2u;
    }
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_crop_copy, 2u * OG_CROP_LEN);

    if (th < 2160u)
    {
        og_post_ofs[0] = 0x00010000u; /* 1.0x zoom, pure 1:1 centered vertical crop */
        og_post_ofs[1] = (((2160u - th) / 2u) << 16);
        og_post_ofs[2] = 0u;
        ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_ofs, sizeof(og_post_ofs));
    }

    g = ogate_gcd(th, inH);
    g5 = ogate_gcd(dis_h, inH);
    for (i = 0; i < OG_POST_SLOTS_N; i++)
    {
        uint8_t *post = og_post_copy + (uint32_t)i * OG_POST_REC_LEN;
        int cidx = (i >= 3) ? 1 : 0;
        memcpy(post, (const void *)(uintptr_t)og_post_stock[i], OG_POST_REC_LEN);
        *(uint32_t *)(void *)(post + 0x34u) = th / 2u;
        *(uint32_t *)(void *)(post + 0x3Cu) = th / 2u;
        if (i == 4)
        {
            if (th > 2160u)
            {
                *(uint32_t *)(void *)(post + 0x58u) = dis_h;
                *(uint32_t *)(void *)(post + 0x68u) = dis_h - 1u;
                *(uint32_t *)(void *)(post + 0xC8u) = dis_h / g5;
                *(uint32_t *)(void *)(post + 0xD0u) = inH / g5;
                *(uint32_t *)(void *)(post + 0xF4u) = ((dis_h - 1u) << 16) | 4263u;
            }
        }
        else if (th > 2160u)
        {
            *(uint32_t *)(void *)(post + 0x58u) = th;
            *(uint32_t *)(void *)(post + 0x68u) = th - 1u;
            *(uint32_t *)(void *)(post + 0xC8u) = th / g;
            *(uint32_t *)(void *)(post + 0xD0u) = inH / g;
            *(uint32_t *)(void *)(post + 0xF4u) = ((th - 1u) << 16) | 3839u;
            *(uint32_t *)(void *)(post + 0x104u) = ((th - 1u) << 16) | 3839u;
        }
        else if (th < 2160u)
        {
            /* Disable direct passthrough (+0x10/+0xE4/+0x100 = 0, +0xF8 = 0x08010001
             * matching Canon p5 Digital IS crop) so +0xB4/+0xB8 center-crops th rows. */
            *(uint32_t *)(void *)(post + 0x10u)  = 0u;
            *(uint32_t *)(void *)(post + 0xE4u)  = 0u;
            *(uint32_t *)(void *)(post + 0xF8u)  = 0x08010001u;
            *(uint32_t *)(void *)(post + 0x100u) = 0u;
            *(uint32_t *)(void *)(post + 0xB4u)  = (uint32_t)(uintptr_t)og_post_ofs;
            *(uint32_t *)(void *)(post + 0xB8u)  = (uint32_t)(uintptr_t)og_post_ofs;
        }
        *(uint32_t *)(void *)(post + 0xB0u) = (uint32_t)(uintptr_t)(og_crop_copy + (uint32_t)cidx * OG_CROP_LEN);
    }
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_post_copy,
                          (uint32_t)OG_POST_SLOTS_N * OG_POST_REC_LEN);

    for (i = 0; i < OG_POST_SLOTS_N; i++)
    {
        *(volatile uint32_t *)(uintptr_t)og_post_slots[i] =
            (uint32_t)(uintptr_t)(og_post_copy + (uint32_t)i * OG_POST_REC_LEN);
        ogate_clean_ram_u32(og_post_slots[i]);
    }
    og_postdev_applied = 1;
    ogate_lv_win_apply(th);
    snprintf(b, sizeof(b),
             "postdev apply OK: th=%d dis=%d inH=%d ratio=%d:%d crop_y=%d ofs_y=%d (5 slots, 0 ROM)\n",
             (int)th, (int)dis_h, (int)inH, (int)(th / g), (int)(inH / g),
             (int)*(uint32_t *)(void *)(og_crop_copy + 0x04u),
             (th < 2160u) ? (int)((2160u - th) / 2u) : 0);
    ogate_log(b);
}

/* Patch #22 (Dot 2 — R6 og_enc_words: CodecMgr M1..M4/S8..R1 + MovRecState R2 + B1/B2/Pool11 + H264 & HEVC UHD):
 * Applied for Open Gate (og_th > 2160) using 8 merged ROM patch slots. */
static const struct og_ae_cell og_r8_enc_m23_cells[2] = {
    { 0xE0902C80u, 0xF8DF082Au, 0xF8DF0850u }, /* M2 CME: 0xAA0000 -> 0xD00000 */
    { 0xE0902C88u, 0x280209B4u, 0x280209D8u }, /* M3 redimg: 0x5A0000 -> 0x6C0000 */
};
static const struct og_ae_cell og_r8_enc_ring_cells[4] = {
    { 0xE0902D1Cu, 0x1A16130Eu, 0x2116130Eu }, /* S8 ring TBB idx3 -> 8K slot */
    { 0xE0902D60u, 0xF44F5600u, 0xF44F6670u }, /* S9 ring width 8192 -> 3840 */
    { 0xE0902D64u, 0xE0075787u, 0xE0076720u }, /* S10 ring height 4320 -> 2560 */
    { 0xE0902D7Cu, 0x2A072107u, 0x2A072105u }, /* R1 ring depth 7 -> 5 */
};
static const struct og_ae_cell og_r8_enc_ring_10b_cells[4] = {
    { 0xE0902D1Cu, 0x1A16130Eu, 0x2116130Eu }, /* S8 ring TBB idx3 -> 8K slot */
    { 0xE0902D60u, 0xF44F5600u, 0xF44F6670u }, /* S9 ring width 8192 -> 3840 */
    { 0xE0902D64u, 0xE0075787u, 0xE0076720u }, /* S10 ring height 4320 -> 2560 */
    { 0xE0902D7Cu, 0x2A072107u, 0x2A072104u }, /* R1 ring depth 7 -> 4 (10-bit: 4x20M=80M <= 85M M1, HEVC IPB min=4) */
};
static const struct og_ae_cell og_r8_enc_r2_cells[1] = {
    { 0xE053BBB4u, 0xF8C42107u, 0xF8C42105u }, /* R2 MovRecState: enc ring 7 -> 5 (matches R1) */
};
static const struct og_ae_cell og_r8_enc_r2_10b_cells[1] = {
    { 0xE053BBB4u, 0xF8C42107u, 0xF8C42104u }, /* R2 MovRecState: enc ring 7 -> 4 (10-bit matches R1) */
};
static const struct og_ae_cell og_r8_enc_b12_cells[2] = {
    { 0xE05AC300u, 0x900370AAu, 0x900370C8u }, /* B1: 0x1540000 -> 0x1900000 (25.00 MB = 4096*2560*2.5 exact 10-bit 4:2:2!) */
    { 0xE05AC304u, 0x7088F04Fu, 0x70A0F04Fu }, /* B2: 0x1100000 -> 0x1400000 (20.00 MB = 4096*2560*2.0 exact!) */
};
static const struct og_ae_cell og_r8_enc_p11_cells[2] = {
    { 0xE05AC4A0u, 0x1B5BC8C0u, 0x1ADBC8C0u }, /* Pool 11 sl: 437.74 -> 429.74 MB (-8 MB for B1+B2+B2/4 = +7.5 MB) */
    { 0xE05AC4C0u, 0x08677D40u, 0x07E77D40u }, /* Pool 11 sl2: 134.47 -> 126.47 MB (-8 MB) */
};
static const struct og_ae_cell og_r8_enc_p11_10b_cells[2] = {
    { 0xE05AC4A0u, 0x1B5BC8C0u, 0x149BC8C0u }, /* Pool 11 sl: 437.74 -> 329.74 MB (-108 MB: 8M B1/B2 + 100M M1!) */
    { 0xE05AC4C0u, 0x08677D40u, 0x01A77D40u }, /* Pool 11 sl2: 134.47 -> 26.47 MB (-108 MB) */
};
static const struct og_ae_cell og_r8_enc_m14_cells[2] = {
    { 0xE09030D4u, 0x05940000u, 0x05500000u }, /* M1 image pool: 89.25 -> 85.00 MB (-4.25 MB for M2+M3+M4) */
    { 0xE09030D8u, 0x00015180u, 0x00019000u }, /* M4: 86400 -> 102400 */
};
static const struct og_ae_cell og_r8_enc_m14_10b_cells[2] = {
    { 0xE09030D4u, 0x05940000u, 0x06400000u }, /* M1 10-bit (in Pool 11): 100.00 MB = 4 x 25.00 MB (R6 formula!) */
    { 0xE09030D8u, 0x00015180u, 0x00019000u }, /* M4: 86400 -> 102400 */
};
static const struct og_ae_cell og_r8_enc_p6_10b_cells[2] = {
    { 0xE0902CACu, 0x68A8D119u, 0x68A8BF00u }, /* CodecMgr: NOP bit_depth==8 check */
    { 0xE0902CB8u, 0x90152006u, 0x9015200Bu }, /* CodecMgr: route 10-bit M1 -> Pool 11 (437.74 MB!) instead of Pool 6 */
};
static const struct og_ae_cell og_r8_enc_h264_cells[12] = {
    { 0xE222996Cu, 51u, 61u }, { 0xE2229974u, 120000u, 142000u }, /* UHD 30p IPB */
    { 0xE222999Cu, 51u, 61u }, { 0xE22299A4u, 120000u, 142000u }, /* UHD 25p IPB */
    { 0xE22299CCu, 51u, 61u }, { 0xE22299D4u,  60000u,  71000u }, /* UHD 30p IPB Light */
    { 0xE22299FCu, 51u, 61u }, { 0xE2229A04u,  60000u,  71000u }, /* UHD 25p IPB Light */
    { 0xE2229A5Cu, 51u, 61u }, { 0xE2229A64u, 120000u, 142000u }, /* UHD 24p IPB */
    { 0xE2229A8Cu, 51u, 61u }, { 0xE2229A94u,  60000u,  71000u }, /* UHD 24p IPB Light */
};
static const struct og_ae_cell og_r8_enc_hevc_cells[15] = {
    { 0xE222ACECu, 52u, 61u },                                     /* UHD 30p ALL-I */
    { 0xE222AD1Cu, 52u, 61u },                                     /* UHD 25p ALL-I */
    { 0xE222AD4Cu, 51u, 61u }, { 0xE222AD54u, 170000u, 201000u }, /* UHD 30p IPB */
    { 0xE222AD7Cu, 51u, 61u }, { 0xE222AD84u, 170000u, 201000u }, /* UHD 25p IPB */
    { 0xE222ADACu, 51u, 61u }, { 0xE222ADB4u,  85000u, 101000u }, /* UHD 30p IPB Light */
    { 0xE222ADDCu, 51u, 61u }, { 0xE222ADE4u,  85000u, 101000u }, /* UHD 25p IPB Light */
    { 0xE222AE0Cu, 52u, 61u },                                     /* UHD 24p ALL-I */
    { 0xE222AE3Cu, 51u, 61u }, { 0xE222AE44u, 170000u, 201000u }, /* UHD 24p IPB */
    { 0xE222AE6Cu, 51u, 61u }, { 0xE222AE74u,  85000u, 101000u }, /* UHD 24p IPB Light */
};
static const struct og_ae_cell og_r8_enc_hfr_cells[8] = {
    { 0xE222984Cu, 52u, 61u }, /* H264 UHD 60p IPB 230M */
    { 0xE222987Cu, 52u, 61u }, /* H264 UHD 50p IPB 230M */
    { 0xE22298ACu, 52u, 61u }, /* H264 UHD 60p IPB Light 120M */
    { 0xE22298DCu, 52u, 61u }, /* H264 UHD 50p IPB Light 120M */
    { 0xE222AC2Cu, 52u, 61u }, /* HEVC UHD 60p IPB 340M */
    { 0xE222AC5Cu, 52u, 61u }, /* HEVC UHD 50p IPB 340M */
    { 0xE222AC8Cu, 52u, 61u }, /* HEVC UHD 60p IPB Light 170M */
    { 0xE222ACBCu, 52u, 61u }, /* HEVC UHD 50p IPB Light 170M */
};
static uint32_t og_encpool_paddrs[20];
static int og_encpool_np;

static void ogate_encpool_apply(void *priv, int delta)
{
    static const struct {
        const struct og_ae_cell *cells;
        int count;
        const char *desc;
        int is_insn;
    } grps[8] = {
        { og_r8_enc_m23_cells,   2, "ogate enc M2/M3",          1 },
        { og_r8_enc_ring_cells,  4, "ogate enc ring S8..R1",    1 },
        { og_r8_enc_r2_cells,    1, "ogate enc R2 MovRecState", 1 },
        { og_r8_enc_b12_cells,   2, "ogate enc B1/B2",          1 },
        { og_r8_enc_p11_cells,   2, "ogate enc Pool11 sl",      0 },
        { og_r8_enc_m14_cells,   2, "ogate enc M1/M4",          0 },
        { og_r8_enc_h264_cells, 12, "ogate enc H264 L6.1+bps",  0 },
        { og_r8_enc_hevc_cells, 15, "ogate enc HEVC L6.1+bps",  0 },
    };
    char b[190];
    int i, rc = 0, rc_res = 0, sub_n = 0;

    (void)priv;
    (void)delta;
    if (og_encpool_applied || og_lvl_applied)
    {
        NotifyBox(2500, "OG: enc pool/levels already active");
        return;
    }
    og_encpool_np = 0;
    for (i = 0; i < 8; i++)
    {
        const struct og_ae_cell *cells = grps[i].cells;
        if (og_10bit_mode && i == 1) cells = og_r8_enc_ring_10b_cells;
        if (og_10bit_mode && i == 2) cells = og_r8_enc_r2_10b_cells;
        if (og_10bit_mode && i == 4) cells = og_r8_enc_p11_10b_cells;
        if (og_10bit_mode && i == 5) cells = og_r8_enc_m14_10b_cells;
        rc = ogate_apply_cells(cells, grps[i].count, grps[i].desc,
                               &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res,
                               grps[i].is_insn);
        if (rc != E_PATCH_OK)
        {
            snprintf(b, sizeof(b), "encpool grp[%d] (%s) failed rc_res=%d rc=%d\n",
                     i, grps[i].desc, rc_res, rc);
            ogate_log(b);
            ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
            og_encpool_np = 0;
            NotifyBox(3500, "OG encpool failed grp=%d rc=%d", i, rc);
            return;
        }
        og_encpool_np += sub_n;
    }
    if (og_10bit_mode)
    {
        rc = ogate_apply_cells(og_r8_enc_p6_10b_cells, 2, "ogate 10b M1->Pool11",
                               &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res, 1);
        if (rc == E_PATCH_OK) og_encpool_np += sub_n;
        else ogate_log("encpool: 10b M1->Pool6 patch failed\n");
    }
    if (og_allow_hfr)
    {
        rc = ogate_apply_cells(og_r8_enc_hfr_cells, 8, "ogate enc HFR 50/60p L6.1",
                               &og_encpool_paddrs[og_encpool_np], &sub_n, &rc_res, 0);
        if (rc == E_PATCH_OK) og_encpool_np += sub_n;
        else ogate_log("encpool: HFR 50/60p L6.1 patch skipped (non-fatal)\n");
    }
    og_encpool_applied = 1;
    snprintf(b, sizeof(b),
             "encpool apply OK (%d slots): M1..M4/S8..R1/R2/B1/B2/P11 + H264/HEVC L6.1+bps\n",
             og_encpool_np);
    ogate_log(b);
}

/* Patch #15 (V4.2): R8 Sensor Timing T0..T6 for col 13 (4K 30p/25p/24p, fps 2,3,4).
 *   slot 0 (Dir A): copy Canon factory row 12 (Photo 3:2 LV, Slot #0) timing
 *     verbatim (T0=2257/2706/2822, T2=2068, T3=169, T4=798, T6=18281 us).
 *     (T2=1244/T6=12192 us cut readout 6.1 ms short -> INT-10h fired while
 *      RawProPath 0x02 + ShadingItgPath 0x10 were still in flight -> miss=0x12.)
 *   legacy sblob (slot_mode=2): T2=1330 lines, T6=12840 us for row 13. */
static const struct og_ae_cell og_r8_timing_slot0_cells[10] = {
    { 0xE138D180u, 0x08CF0000u, 0x08D10000u }, /* T0 VTOTAL fps2: 2255 -> 2257 */
    { 0xE138D184u, 0x0B020A8Fu, 0x0B060A92u }, /* T0 VTOTAL fps3/4: 2703/2818 -> 2706/2822 */
    { 0xE138D608u, 0x04960000u, 0x08140000u }, /* T2 RO_HD  fps2: 1174 -> 2068 (row 12) */
    { 0xE138D60Cu, 0x04960496u, 0x08140814u }, /* T2 RO_HD  fps3/4: 1174 -> 2068 (row 12) */
    { 0xE138D84Cu, 0x00CA0000u, 0x00A90000u }, /* T3 START  fps2: 202 -> 169 */
    { 0xE138D850u, 0x00CA00CAu, 0x00A900A9u }, /* T3 START  fps3/4: 202 -> 169 */
    { 0xE138DA90u, 0x031F0000u, 0x031E0000u }, /* T4 HTOTAL fps2: 799 -> 798 */
    { 0xE138DA94u, 0x031F031Fu, 0x031E031Eu }, /* T4 HTOTAL fps3/4: 799 -> 798 */
    { 0xE138DF18u, 0x2DA60000u, 0x47690000u }, /* T6 RO_US  fps2: 11686 -> 18281 us (row 12) */
    { 0xE138DF1Cu, 0x2DA62DA6u, 0x47694769u }, /* T6 RO_US  fps3/4: 11686 -> 18281 us (row 12) */
};
static const struct og_ae_cell og_r8_timing_cells[4] = {
    { 0xE138D608u, 0x04960000u, 0x05320000u }, /* T2 col13 fps2: 1174 -> 1330 */
    { 0xE138D60Cu, 0x04960496u, 0x05320532u }, /* T2 col13 fps3/4: 1174 -> 1330 */
    { 0xE138DF18u, 0x2DA60000u, 0x32280000u }, /* T6 col13 fps2: 11686 -> 12840 us */
    { 0xE138DF1Cu, 0x2DA62DA6u, 0x32283228u }, /* T6 col13 fps3/4: 11686 -> 12840 us */
};
static const struct og_ae_cell og_r8_hfr_col6_cells[27] = {
    { 0xE1393CB4u, 6u,          3u          }, /* col6 slot 6 (3496) -> factory slot 3 (6192x4120 @10.84ms) */
    { 0xE138D55Cu, 0x000001D2u, 0x00000424u }, /* col6 T2 RO_HD 60p: 466 -> 1060 */
    { 0xE138D560u, 0x000001D2u, 0x00000424u }, /* col6 T2 RO_HD 50p/30p: 466 -> 1060 */
    { 0xE138D7A0u, 0x000000A9u, 0x000000A8u }, /* col6 T3 START 60p: 169 -> 168 (slot3 exact) */
    { 0xE138D7A4u, 0x000000A9u, 0x000000A8u }, /* col6 T3 START 50p: 169 -> 168 (slot3 exact) */
    { 0xE138D9E4u, 0x0000031Eu, 0x0000031Fu }, /* col6 T4 HTOTAL 60p: 798 -> 799 (slot3 exact) */
    { 0xE138D9E8u, 0x0000031Eu, 0x0000031Fu }, /* col6 T4 HTOTAL 50p: 798 -> 799 (slot3 exact) */
    { 0xE138DE6Cu, 0x0000192Cu, 0x00002A5Bu }, /* col6 T6 RO_US 60p: 6444 -> 10843 us */
    { 0xE138DE70u, 0x0000192Cu, 0x00002A5Bu }, /* col6 T6 RO_US 50p/30p: 6444 -> 10843 us */
    /* Remaining 3 Prima slot-3 TBBs (RawPro/ShadingItg/ObInteg -> fixes miss=0x16): */
    { 0xE0C45F60u, 0x04040404u, 0x04042804u }, /* slot3 @0xE0C45F61 (tbb 0xE0C45F5A) */
    { 0xE0CC7E24u, 0x3A3A3A20u, 0x203A3A20u }, /* slot3 @0xE0CC7E27 (tbb 0xE0CC7E20) */
    { 0xE0CD614Cu, 0x0B0B0B0Du, 0x0D0B0B0Du }, /* slot3 @0xE0CD614F (tbb 0xE0CD6148) */
    /* All 15 ImageSequenceLv.c TBB [pc, slot] tables (3 MMU pages 0xE0CAB..0xE0CAD): allow slot 3 == slot 0/6 */
    { 0xE0CABC60u, 0x0C0C0C06u, 0x060C0C06u }, /* slot3 @0xE0CABC63 */
    { 0xE0CABCC0u, 0x16161610u, 0x10161610u }, /* slot3 @0xE0CABCC3 */
    { 0xE0CABFB4u, 0x0C0C0C0Cu, 0x0C0C060Cu }, /* slot3 @0xE0CABFB5 */
    { 0xE0CAC23Cu, 0x0C0C0C06u, 0x060C0C06u }, /* slot3 @0xE0CAC23F */
    { 0xE0CAC29Cu, 0x16161610u, 0x10161610u }, /* slot3 @0xE0CAC29F */
    { 0xE0CAC534u, 0x0C0C0C0Cu, 0x0C0C060Cu }, /* slot3 @0xE0CAC535 */
    { 0xE0CACB50u, 0x0C0C0C06u, 0x060C0C06u }, /* slot3 @0xE0CACB53 */
    { 0xE0CACBB4u, 0x16161616u, 0x16161016u }, /* slot3 @0xE0CACBB5 */
    { 0xE0CACDE4u, 0x1D1D1D06u, 0x061D1D06u }, /* slot3 @0xE0CACDE7 */
    { 0xE0CAD664u, 0x0C0C0C0Cu, 0x0C0C060Cu }, /* slot3 @0xE0CAD665 */
    { 0xE0CAD6F4u, 0x16161610u, 0x10161610u }, /* slot3 @0xE0CAD6F7 */
    { 0xE0CAD928u, 0x0C0C0C0Cu, 0x0C0C060Cu }, /* slot3 @0xE0CAD929 */
    { 0xE0CADC14u, 0x0C0C0C06u, 0x060C0C06u }, /* slot3 @0xE0CADC17 */
    { 0xE0CADC70u, 0x16161616u, 0x16161016u }, /* slot3 @0xE0CADC71 */
    { 0xE0CADEA4u, 0x0C0C0C0Cu, 0x0C0C060Cu }, /* slot3 @0xE0CADEA5 */
};
static uint32_t og_timing_paddrs[40];
static int og_timing_np;

static void ogate_timing_apply(void *priv, int delta)
{
    char b[160];
    int n, rc, rc_res = 0;
    const struct og_ae_cell *cells;

    (void)priv;
    (void)delta;
    if (og_timing_applied) return;
    if (og_slot_mode == 2)
    {
        cells = og_r8_timing_cells;
        n = 4;
    }
    else
    {
        cells = og_r8_timing_slot0_cells;
        n = 10;
    }
    rc = ogate_apply_cells(cells, n, "ogate timing T0..T6",
                           og_timing_paddrs, &og_timing_np, &rc_res, 0);
    snprintf(b, sizeof(b),
             "timing apply n=%d (%d slots) rc_res=%d rc=%d t2=0x%08X t4=0x%08X t6=0x%08X\n",
             n, og_timing_np, rc_res, rc,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138D60Cu,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DA94u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE138DF1Cu);
    ogate_log(b);
    if (rc == E_PATCH_OK)
    {
        if (og_allow_hfr)
        {
            int hfr_n1 = 0, hfr_res1 = 0, hfr_n2 = 0, hfr_res2 = 0;
            int hrc1 = ogate_apply_cells(&og_r8_hfr_col6_cells[0], 12, "ogate col6->slot3 + Prima TBBs",
                                         &og_timing_paddrs[og_timing_np], &hfr_n1, &hfr_res1, 0);
            if (hrc1 == E_PATCH_OK) og_timing_np += hfr_n1;
            int hrc2 = (hrc1 == E_PATCH_OK)
                     ? ogate_apply_cells(&og_r8_hfr_col6_cells[12], 15, "ogate ImageSeqLv slot3 TBBs",
                                         &og_timing_paddrs[og_timing_np], &hfr_n2, &hfr_res2, 0)
                     : -1;
            if (hrc2 == E_PATCH_OK) og_timing_np += hfr_n2;
            snprintf(b, sizeof(b), "timing: col6->slot3 50/60p rc1=%d(res=%d,n=%d) rc2=%d(res=%d,n=%d)\n",
                     hrc1, hfr_res1, hfr_n1, hrc2, hfr_res2, hfr_n2);
            ogate_log(b);
        }
        og_timing_applied = 1;
    }
}

/* Patch #17 (Dot 1 — R6 #4 SAP input + #5 SAP Stages 1/2/6/8 + HIVSHD):
 * All 24 words lie on 0xE1F60000 (0xE1F61F2C..0xE1F64AB4, already remapped by
 * imgsize): 10 SAP (6192,3496) tables x 2 slots (6 & 13) + 4 HIVSHD VOFF knot counts. */
static const struct og_ae_cell og_r8_sapall_cells[24] = {
    { 0xE1F61F2Cu, 3496u, 4120u }, { 0xE1F61F9Cu, 3496u, 4120u }, /* DfmkParam 1 */
    { 0xE1F620F4u, 3496u, 4120u }, { 0xE1F62164u, 3496u, 4120u }, /* DfmkParam 2 */
    { 0xE1F624F0u, 3496u, 4120u }, { 0xE1F62560u, 3496u, 4120u }, /* DfmkParam 3 */
    { 0xE1F62628u, 3496u, 4120u }, { 0xE1F62698u, 3496u, 4120u }, /* ChgainParam 1 */
    { 0xE1F62950u, 3496u, 4120u }, { 0xE1F629C0u, 3496u, 4120u }, /* ChgainParam 2 */
    { 0xE1F634C0u, 3496u, 4120u }, { 0xE1F63530u, 3496u, 4120u }, /* HivshdParam */
    { 0xE1F63718u, 3496u, 4120u }, { 0xE1F63788u, 3496u, 4120u }, /* Exte_1Param 1 */
    { 0xE1F64618u, 3496u, 4120u }, { 0xE1F64688u, 3496u, 4120u }, /* Exte_1Param 2 */
    { 0xE1F64908u, 3496u, 4120u }, { 0xE1F64978u, 3496u, 4120u }, /* DsintegPath */
    { 0xE1F64A44u, 3496u, 4120u }, { 0xE1F64AB4u, 3496u, 4120u }, /* OrbitParam */
    { 0xE1F631B8u,  224u,  264u }, { 0xE1F631D4u,  224u,  264u }, /* HIVSHD VOFF tbl 1 */
    { 0xE1F6330Cu,  224u,  264u }, { 0xE1F63328u,  224u,  264u }, /* HIVSHD VIR  tbl 2 */
};
static const struct og_ae_cell og_r8_defmk_cells[3] = {
    { 0xE1F61B0Cu, 3496u, 4120u }, /* DefMk2 id=15 H1 */
    { 0xE1F61B10u, 3496u, 4120u }, /* DefMk2 id=15 H2 */
    { 0xE1F61B14u,  312u,    0u }, /* DefMk2 id=15 yCrop */
};
static uint32_t og_sapall_paddrs[26];
static int og_sapall_np;

/* Prima::HivshdPath.c @ 0xE0D75E66 ("imcg_sap_hivshd_bypass"):
 *   RAM 0x00021F3C (0x00021F34 + 8) = 1 bypasses HIVSHD vertical shading (0 ROM slots). */
#define OG_HIVSHD_BYPASS_RAM 0x00021F3Cu
static uint32_t og_hivshd_bypass_orig;
static int      og_hivshd_bypass_patched;

static void ogate_hivshd_bypass_apply(void)
{
    char b[120];
    if (og_hivshd_bypass_patched) return;
    og_hivshd_bypass_orig = *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM;
    *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM = 1u;
    ogate_clean_ram_u32(OG_HIVSHD_BYPASS_RAM);
    og_hivshd_bypass_patched = 1;
    snprintf(b, sizeof(b), "hivshd_bypass: @0x%08X %d -> 1 (0 ROM)\n",
             (unsigned)OG_HIVSHD_BYPASS_RAM, (int)og_hivshd_bypass_orig);
    ogate_log(b);
}

static void ogate_hivshd_bypass_revert(void)
{
    if (!og_hivshd_bypass_patched) return;
    *(volatile uint32_t *)(uintptr_t)OG_HIVSHD_BYPASS_RAM = og_hivshd_bypass_orig;
    ogate_clean_ram_u32(OG_HIVSHD_BYPASS_RAM);
    og_hivshd_bypass_patched = 0;
}

/* Prima::OrbitParam.c (SAP Orbit stage) reads its register-write blob from
 * live RAM .data at 0x00022674 (copied from ROM 0xE2336F0C, delta 0xE2314898).
 * Entry 1 (row 6 / row 13, 0x0002269C) clips SAP to 3496 rows via
 * 0xD24148C8/D0 = 0x0DA7182F (3495 x 6191); entry 0 uses 0x1017182F (4120). */
#define OG_ORBIT_RAM_REG0  0x0002269Cu /* 0xD24148C8 */
#define OG_ORBIT_RAM_VAL0  0x000226A0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_RAM_REG1  0x000226ACu /* 0xD24148D0 */
#define OG_ORBIT_RAM_VAL1  0x000226B0u /* 0x0DA7182F -> 0x1017182F */
#define OG_ORBIT_STOCK_SZ  0x0DA7182Fu /* 3495 x 6191 */
#define OG_ORBIT_FULL_SZ   0x1017182Fu /* 4119 x 6191 */
static int og_orbit_ram_patched;

static void ogate_orbit_ram_revert(void)
{
    if (!og_orbit_ram_patched) return;
    *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0 = OG_ORBIT_STOCK_SZ;
    *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1 = OG_ORBIT_STOCK_SZ;
    ogate_clean_ram_range(OG_ORBIT_RAM_REG0, 0x20u);
    og_orbit_ram_patched = 0;
}

static void ogate_sap_all_apply(void *priv, int delta)
{
    char b[160];
    int rc, rc2, rc_res = 0, rc_res2 = 0, def_n = 0;

    (void)priv;
    (void)delta;
    if (og_sapall_applied) return;
    rc = ogate_apply_cells(og_r8_sapall_cells, 24, "ogate SAP/HIVSHD 3:2",
                           og_sapall_paddrs, &og_sapall_np, &rc_res, 0);
    if (rc != E_PATCH_OK)
    {
        snprintf(b, sizeof(b), "sapall apply n=24 failed rc_res=%d rc=%d\n", rc_res, rc);
        ogate_log(b);
        return;
    }
    rc2 = ogate_apply_cells(og_r8_defmk_cells, 3, "ogate DefMk2 3:2",
                            &og_sapall_paddrs[og_sapall_np], &def_n, &rc_res2, 0);
    if (rc2 != E_PATCH_OK)
    {
        snprintf(b, sizeof(b), "sapall DefMk2 failed rc_res=%d rc=%d\n", rc_res2, rc2);
        ogate_log(b);
        ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
        og_sapall_np = 0;
        return;
    }
    og_sapall_np += def_n;
    og_sapall_applied = 1;
    ogate_hivshd_bypass_apply();
    snprintf(b, sizeof(b), "sapall apply n=27 (%d slots) rc_res=%d rc=%d hiv=%d\n",
             og_sapall_np, rc_res2, rc2, (int)*(volatile uint32_t *)(uintptr_t)0xE1F631B8u);
    ogate_log(b);
    {
        uint32_t r0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_REG0;
        uint32_t v0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0;
        uint32_t r1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_REG1;
        uint32_t v1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1;
        if (r0 == 0xD24148C8u && v0 == OG_ORBIT_STOCK_SZ &&
            r1 == 0xD24148D0u && v1 == OG_ORBIT_STOCK_SZ)
        {
            *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0 = OG_ORBIT_FULL_SZ;
            *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1 = OG_ORBIT_FULL_SZ;
            ogate_clean_ram_range(OG_ORBIT_RAM_REG0, 0x20u);
            og_orbit_ram_patched = 1;
            ogate_log("orbit ram @0x000226A0/B0: 0x0DA7182F -> 0x1017182F (4120 rows)\n");
        }
        else
        {
            snprintf(b, sizeof(b), "orbit ram skip: r0=0x%08X v0=0x%08X v1=0x%08X\n",
                     (unsigned)r0, (unsigned)v0, (unsigned)v1);
            ogate_log(b);
        }
    }
}

/* Patch #18 (Dot 1 — R6 #6 PprchMvRawPro RAM copy + 1 ROM literal redirect):
 * Copy 0xE22434E0..0xE2246300 (11808 B), rebase internal pointers, patch 3 movie
 * 4K records (0xE2243C8C, 0xE2243F98, 0xE224409C) and 2 side records (0xE22452E4,
 * 0xE22453F8) to 4120/4020 rows, then redirect literal 0xE0C0BA50. */
#define OG_MVRAW_LO   0xE22434E0u
#define OG_MVRAW_HI   0xE2246300u
#define OG_MVRAW_LEN  (OG_MVRAW_HI - OG_MVRAW_LO)
#define OG_MVRAW_LIT  0xE0C0BA50u

static void ogate_mvraw_apply(void *priv, int delta)
{
    static const uint32_t recs[3] = { 0xE2243C8Cu, 0xE2243F98u, 0xE224409Cu };
    static const uint32_t stg2_recs[2] = { 0xE2243C8Cu, 0xE224409Cu };
    static const uint32_t side_recs[2] = { 0xE22452E4u, 0xE22453F8u };
    static const struct og_cmos_cell edits[11] = {
        { 0x20u, 3496u, 4120u }, { 0x3Cu,  102u,   98u }, { 0x44u, 3388u, 4020u },
        { 0x4Cu, 1796u, 2108u }, { 0x5Cu, 3496u, 4120u }, { 0x68u,  102u,   98u },
        { 0x70u, 3388u, 4020u }, { 0x80u, 3388u, 4020u }, { 0x88u, 1694u, 2010u },
        { 0xA0u, 3387u, 4019u }, { 0xB0u, 3388u, 4020u },
    };
    static const struct og_cmos_cell stg2_edits[11] = {
        { 0xB8u,          1u,          0u }, { 0xC0u,       3384u,       4020u },
        { 0xC8u,          2u,          1u }, { 0xD0u,          2u,          1u },
        { 0xD8u, 0x00020003u, 0x00010003u }, { 0xDCu, 0x00030004u, 0x00030002u },
        { 0xE0u,          1u,          3u }, { 0xE4u,       4016u,       2008u },
        { 0xE8u,       2256u,       1340u }, { 0xF4u,       4016u,       2008u },
        { 0xF8u,       2256u,       1340u },
    };
    static const struct og_cmos_cell sub2_edits[11] = {
        { 0x1Cu,       4015u,       2007u }, { 0x20u,       2255u,       1339u },
        { 0x28u,          0u,          2u }, { 0x2Cu,       4016u,       2008u },
        { 0x30u,       2256u,       1336u }, { 0x44u,       2007u,       1003u },
        { 0x48u,       1127u,        667u }, { 0x54u,       2008u,       1004u },
        { 0x58u,       1128u,        668u }, { 0x5Cu, 0x020F0202u, 0x010F0101u },
        { 0x60u, 0x0A010201u, 0x00010101u },
    };
    char b[180];
    uint32_t base_dst, o;
    int r, e;

    (void)priv;
    (void)delta;
    if (og_mvraw_applied) return;
    if (!og_mvraw_copy) og_mvraw_copy = malloc(OG_MVRAW_LEN);
    if (!og_mvraw_copy) { ogate_log("mvraw: malloc failed\n"); return; }

    base_dst = (uint32_t)(uintptr_t)og_mvraw_copy;
    memcpy(og_mvraw_copy, (const void *)(uintptr_t)OG_MVRAW_LO, OG_MVRAW_LEN);
    for (o = 0; o < OG_MVRAW_LEN; o += 4u)
    {
        uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + o);
        if (*w >= OG_MVRAW_LO && *w < OG_MVRAW_HI)
            *w = (*w - OG_MVRAW_LO) + base_dst;
    }

    for (r = 0; r < 3; r++)
    {
        for (e = 0; e < 11; e++)
        {
            uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + (recs[r] + edits[e].off - OG_MVRAW_LO));
            if (*w != edits[e].stock)
            {
                snprintf(b, sizeof(b), "mvraw: rec[%d]+0x%02X is %d not %d\n",
                         r, (unsigned)edits[e].off, (int)*w, (int)edits[e].stock);
                ogate_log(b);
                return;
            }
            *w = edits[e].val;
        }
    }
    for (r = 0; r < 2; r++)
    {
        for (e = 0; e < 11; e++)
        {
            uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + (stg2_recs[r] + stg2_edits[e].off - OG_MVRAW_LO));
            if (*w != stg2_edits[e].stock)
            {
                snprintf(b, sizeof(b), "mvraw: stg2[%d]+0x%02X is %d not %d\n",
                         r, (unsigned)stg2_edits[e].off, (int)*w, (int)stg2_edits[e].stock);
                ogate_log(b);
                return;
            }
            *w = stg2_edits[e].val;
        }
    }
    for (e = 0; e < 11; e++)
    {
        uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + (0xE2245A70u + sub2_edits[e].off - OG_MVRAW_LO));
        if (*w != sub2_edits[e].stock)
        {
            snprintf(b, sizeof(b), "mvraw: sub2+0x%02X is %d not %d\n",
                     (unsigned)sub2_edits[e].off, (int)*w, (int)sub2_edits[e].stock);
            ogate_log(b);
            return;
        }
        *w = sub2_edits[e].val;
    }
    for (r = 0; r < 2; r++)
    {
        uint32_t *w = (uint32_t *)(void *)(og_mvraw_copy + (side_recs[r] - OG_MVRAW_LO));
        if (w[0x10u / 4u] != 7u || w[0x14u / 4u] != 6016u || w[0x18u / 4u] != 3374u)
        {
            snprintf(b, sizeof(b), "mvraw: side[%d] mismatch y=%d %dx%d\n",
                     r, (int)w[4], (int)w[5], (int)w[6]);
            ogate_log(b);
            return;
        }
        w[0x10u / 4u] = 323u;
    }

    ogate_clean_ram_range(base_dst, OG_MVRAW_LEN);
    ogate_apply_lit_patch(OG_MVRAW_LIT, OG_MVRAW_LO, base_dst,
                          "ogate MvRawPro 3:2 table", "mvraw", &og_mvraw_applied);
}

/* Patch #19 (Dot 1 — Engine::SapInOut.c RAW buffer tables copy + 2 ROM literals):
 *   tbl0 (50 x 12 B @ 0xE1F6C6C8, lit 0xE0BE26D0): expand all 14 full-frame 4K
 *         entries (pprch 0..6, 13, 25..30) from (6048 x 3388) -> (6048 x 4020).
 *   tbl1 (50 x 12 B @ 0xE1F6CAC4, lit 0xE0BE26D4): expand the exact same 14
 *         sub-RAW entries from (1004 x 564) -> (1004 x 668), matching RawShrink
 *         sub2 output height (2008x1340 -> crop(y=2, h=1336) -> 1004x668). */
#define OG_SAPIO_TBL   0xE1F6C6C8u
#define OG_SAPIO1_TBL  0xE1F6CAC4u
#define OG_SAPIO_CNT   50u
#define OG_SAPIO_LEN   (OG_SAPIO_CNT * 12u)
#define OG_SAPIO_LIT   0xE0BE26D0u
#define OG_SAPIO1_LIT  0xE0BE26D4u

static void ogate_sapinout_apply(void *priv, int delta)
{
    char b[160];
    uint32_t i, hits = 0, base_dst0, base_dst1;
    int applied0 = 0, applied1 = 0;

    (void)priv;
    (void)delta;
    if (og_sapio_applied) return;
    if (!og_sapio_copy) og_sapio_copy = malloc(OG_SAPIO_LEN * 2u);
    if (!og_sapio_copy) { ogate_log("sapio: malloc failed\n"); return; }

    base_dst0 = (uint32_t)(uintptr_t)og_sapio_copy;
    base_dst1 = base_dst0 + OG_SAPIO_LEN;
    memcpy(og_sapio_copy, (const void *)(uintptr_t)OG_SAPIO_TBL, OG_SAPIO_LEN);
    memcpy(og_sapio_copy + OG_SAPIO_LEN, (const void *)(uintptr_t)OG_SAPIO1_TBL, OG_SAPIO_LEN);
    for (i = 0; i < OG_SAPIO_CNT; i++)
    {
        uint32_t *w0 = (uint32_t *)(void *)(og_sapio_copy + i * 12u);
        uint32_t *w1 = (uint32_t *)(void *)(og_sapio_copy + OG_SAPIO_LEN + i * 12u);
        if (w0[1] == 6048u && w0[2] == 3388u)
        {
            if (w1[1] != 1004u || w1[2] != 564u)
            {
                snprintf(b, sizeof(b), "sapio: tbl1[%d] mismatch %dx%d\n",
                         (int)i, (int)w1[1], (int)w1[2]);
                ogate_log(b);
                return;
            }
            w0[2] = 4020u;
            w1[2] = 668u;
            hits++;
        }
    }
    if (hits != 14u)
    {
        snprintf(b, sizeof(b), "sapio: expected 14 hits, got %d\n", (int)hits);
        ogate_log(b);
        return;
    }
    ogate_clean_ram_range(base_dst0, OG_SAPIO_LEN * 2u);
    ogate_apply_lit_patch(OG_SAPIO_LIT, OG_SAPIO_TBL, base_dst0,
                          "ogate SapInOut tbl0 3:2", "sapio0", &applied0);
    if (!applied0) return;
    ogate_apply_lit_patch(OG_SAPIO1_LIT, OG_SAPIO1_TBL, base_dst1,
                          "ogate SapInOut tbl1 3:2", "sapio1", &applied1);
    if (!applied1)
    {
        unpatch_memory((uintptr_t)OG_SAPIO_LIT);
        return;
    }
    og_sapio_applied = 1;
}

/* Patch #20 (Dot 1 — R6 #7 Prima::ObIntegParam.c OB size table copy + 1 ROM literal):
 * 86 entries x 8 B @ 0xE222C83C: expand all 15 entries of (6024 x 3388) -> 4020. */
#define OG_OBI_TBL  0xE222C83Cu
#define OG_OBI_CNT  86u
#define OG_OBI_LEN  (OG_OBI_CNT * 8u)
#define OG_OBI_LIT  0xE0CB40C4u

static void ogate_obinteg_apply(void *priv, int delta)
{
    char b[160];
    uint32_t i, hits = 0, base_dst;

    (void)priv;
    (void)delta;
    if (og_obi_applied) return;
    if (!og_obi_copy) og_obi_copy = malloc(OG_OBI_LEN);
    if (!og_obi_copy) { ogate_log("obi: malloc failed\n"); return; }

    base_dst = (uint32_t)(uintptr_t)og_obi_copy;
    memcpy(og_obi_copy, (const void *)(uintptr_t)OG_OBI_TBL, OG_OBI_LEN);
    for (i = 0; i < OG_OBI_CNT; i++)
    {
        uint32_t *w = (uint32_t *)(void *)(og_obi_copy + i * 8u);
        if (w[0] == 6024u && w[1] == 3388u)
        {
            w[1] = 4020u;
            hits++;
        }
    }
    if (hits != 15u)
    {
        snprintf(b, sizeof(b), "obi: expected 15 hits, got %d\n", (int)hits);
        ogate_log(b);
        return;
    }
    ogate_clean_ram_range(base_dst, OG_OBI_LEN);
    ogate_apply_lit_patch(OG_OBI_LIT, OG_OBI_TBL, base_dst,
                          "ogate ObInteg 3:2 table", "obi", &og_obi_applied);
}

/* Patch #23 (Engine::PprchMvShadingItg.c @ 0xE22AB9B0, literal 0xE0CC3138):
 * rec[0] (+0xC8) and rec[7] (+0x3D8) both carry 6024x3388 (crop 6008x3380).
 * Expand to 6024x4020 (crop 6008x4012) and update vertical tile counts:
 * [20]=(ceil(4012/16)<<16)|2=0x00FB0002, [24]=(16<<16)|8=0x00100008, [25]=5<<16=0x00050000. */
#define OG_SHDITG_BASE 0xE22AB9B0u
#define OG_SHDITG_LEN  1432u
#define OG_SHDITG_LIT  0xE0CC3138u

static uint8_t og_shditg_ram[OG_SHDITG_LEN] __attribute__((aligned(32)));

static void ogate_shditg_apply(void *priv, int delta)
{
    static const uint32_t rec_ofs[2] = { 0xC8u, 0x3D8u };
    char b[160];
    int i;

    (void)priv;
    (void)delta;
    if (og_shditg_applied) return;
    memcpy(og_shditg_ram, (const void *)(uintptr_t)OG_SHDITG_BASE, OG_SHDITG_LEN);
    for (i = 0; i < 2; i++)
    {
        uint32_t *r = (uint32_t *)(void *)(og_shditg_ram + rec_ofs[i]);
        if (r[0] != 6024u || r[1] != 3388u || r[4] != 6008u || r[5] != 3380u ||
            r[11] != 6024u || r[12] != 3388u || r[20] != 0x00D40002u ||
            r[24] != 0x000E0008u || r[25] != 0x000C0000u)
        {
            snprintf(b, sizeof(b), "shditg: rec[%d] stock mismatch (%dx%d)\n",
                     i, (int)r[0], (int)r[1]);
            ogate_log(b);
            return;
        }
        r[1]  = 4020u;
        r[5]  = 4012u;
        r[12] = 4020u;
        r[20] = 0x00FB0002u;
        r[24] = 0x00100008u;
        r[25] = 0x00050000u;
    }
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_shditg_ram, OG_SHDITG_LEN);
    ogate_apply_lit_patch(OG_SHDITG_LIT, OG_SHDITG_BASE,
                          (uint32_t)(uintptr_t)og_shditg_ram,
                          "ogate PprchMvShadingItg 3:2", "shditg", &og_shditg_applied);
}

/* Patch #24 (EColor::ColorCshd.c @ 0xE1F72518): update 16:9 record 6024x3388
 * yOff=102 -> 6024x4020 yOff=98 (matching Canon's 3:2 record @ 0xE1F7241C). */
static const struct og_ae_cell og_r8_cshd_cells[2] = {
    { 0xE1F7251Cu, 3388u, 4020u },
    { 0xE1F7252Cu,  102u,   98u },
};
static uint32_t og_cshd_paddrs[2];
static int og_cshd_np;

static void ogate_cshd_apply(void *priv, int delta)
{
    char b[160];
    int rc, rc_res = 0;

    (void)priv;
    (void)delta;
    if (og_cshd_applied) return;
    rc = ogate_apply_cells(og_r8_cshd_cells, 2, "ogate ColorCshd 3:2",
                           og_cshd_paddrs, &og_cshd_np, &rc_res, 0);
    snprintf(b, sizeof(b), "cshd apply n=2 (%d slots) rc_res=%d rc=%d h=%d\n",
             og_cshd_np, rc_res, rc,
             (int)*(volatile uint32_t *)(uintptr_t)0xE1F7251Cu);
    ogate_log(b);
    if (rc == E_PATCH_OK) og_cshd_applied = 1;
}

static void ogate_sblob_rollback(int did_imgh, int did_ae, int did_timing,
                                 int did_sapall, int did_mvraw, int did_sapio,
                                 int did_obi, int did_shditg, int did_cshd)
{
    if (did_cshd)
    {
        ogate_unpatch_addrs(og_cshd_paddrs, og_cshd_np);
        og_cshd_np = 0;
        og_cshd_applied = 0;
    }
    if (did_shditg)
    {
        unpatch_memory((uintptr_t)OG_SHDITG_LIT);
        og_shditg_applied = 0;
    }
    if (did_obi)
    {
        unpatch_memory((uintptr_t)OG_OBI_LIT);
        og_obi_applied = 0;
    }
    if (did_sapio)
    {
        unpatch_memory((uintptr_t)OG_SAPIO1_LIT);
        unpatch_memory((uintptr_t)OG_SAPIO_LIT);
        og_sapio_applied = 0;
    }
    if (did_mvraw)
    {
        unpatch_memory((uintptr_t)OG_MVRAW_LIT);
        og_mvraw_applied = 0;
    }
    if (did_sapall)
    {
        ogate_orbit_ram_revert();
        ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
        og_sapall_np = 0;
        og_sapall_applied = 0;
    }
    if (did_timing)
    {
        ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
        og_timing_np = 0;
        og_timing_applied = 0;
    }
    if (did_ae)
    {
        ogate_unpatch_addrs(og_ae_paddrs, og_ae_np);
        og_ae_np = 0;
        og_ae_applied = 0;
    }
    if (did_imgh)
    {
        unpatch_memory((uintptr_t)OG_IMGH_COL6_ADDR);
        unpatch_memory((uintptr_t)OG_IMGH_COL13_ADDR);
        og_imgh_applied = 0;
    }
}

/* Patch #16 (V4.2, R6 MemoryNavigator RAW ring port for R8 active_map=7):
 * Real hardware OGPROBE.LOG confirmed active_map=7 (Region 4 total = 0x04D55300):
 *   m7[0x01] @ m+0x1398: {reg=4, ofs=0x0,        sz=0x00CC0000, cnt=3}  (12.75M = 4096*2176*1.5)
 *   m7[0x12] @ m+0x14A8: {reg=4, ofs=0x02640000, sz=0x0138A980, cnt=2}  (19.54M = 6048*3388)
 * Lowering m7[0x01].cnt 3 -> 2 while raising m7[0x01].sz 0x00CC0000 -> 0x00F00000
 * (15.00M = 4096*2560*1.5) avoids the 2.25M YUV overlap, and leaves room for
 * m7[0x12] @ ofs=0x01E00000, sz=0x017A0000 (23.625M x 2 > 6048*4020 = 0x0172FC80,
 * total end 0x04D40000 <= 0x04D55300). */
#define OG_MNAV_PTR         0x000088BCu
#define OG_MNAV_M7_OFS      0x1388u
#define OG_MNAV_E01_OFS     (OG_MNAV_M7_OFS + 0x01u * 16u)
#define OG_MNAV_E12_OFS     (OG_MNAV_M7_OFS + 0x12u * 16u)
#define OG_MNAV_E01_SZ_OLD  0x00CC0000u
#define OG_MNAV_E01_SZ_NEW  0x00F00000u
#define OG_MNAV_E01_CNT_OLD 3u
#define OG_MNAV_E01_CNT_NEW 2u
#define OG_MNAV_E12_OFS_OLD 0x02640000u
#define OG_MNAV_E12_OFS_NEW 0x01E00000u
#define OG_MNAV_E12_SZ_OLD  0x0138A980u
#define OG_MNAV_E12_SZ_NEW  0x017A0000u
/* 10-bit Open Gate (Case 3, verified 2026-12-09 on R8 1.5.0 m7 dump):
 *   m7[0x00] = {reg=3, ofs=0x00000000, sz=0x02A70000, cnt=3} (127.31M = 100% R3)
 * Lower m7[0x00].cnt 3 -> 2 (frees 42.44M at R3+0x054E0000), move m7[0x01] (YUV)
 * to {reg=3, ofs=0x054E0000, sz=0x01500000 (21.0M), cnt=2} (end 0x07EE0000 <= 0x07F50000,
 * fits both 8-bit 15M and 10-bit 4:2:2 20M!), and give m7[0x12] (RAW) R4+0x00000000. */
#define OG_MNAV_E00_SZ_OLD     0x02A70000u
#define OG_MNAV_E00_CNT_OLD    3u
#define OG_MNAV_E00_CNT_NEW    2u
#define OG_MNAV_E01_R3_OFS     0x054E0000u
#define OG_MNAV_E01_R3_SZ_NEW  0x01500000u

static const struct {
    const char *name;
    uint32_t ofs;
} og_mnav_subs[10] = {
    { "m5",  0x02A8u }, { "m10", 0x0578u }, { "m4",  0x0848u },
    { "m1",  0x0B18u }, { "mM3", 0x0DE8u }, { "m2",  0x10B8u },
    { "m7",  0x1388u }, { "m8",  0x1658u }, { "m6",  0x1928u },
    { "m9",  0x1BF8u },
};
static uint8_t og_mnav_kind[10]; /* 0=none, 1=CaseA(e01 sz/cnt + e12 ofs/sz), 2=CaseB(e12 cnt 3->2 + sz) */

static int ogate_mnav_patch_sub(uint32_t m, int s)
{
    uint32_t e00 = m + og_mnav_subs[s].ofs + 0x00u * 16u;
    uint32_t e01 = m + og_mnav_subs[s].ofs + 0x01u * 16u;
    uint32_t e12 = m + og_mnav_subs[s].ofs + 0x12u * 16u;
    uint32_t r00 = *(volatile uint32_t *)(uintptr_t)(e00 + 0u);
    uint32_t o00 = *(volatile uint32_t *)(uintptr_t)(e00 + 4u);
    uint32_t s00 = *(volatile uint32_t *)(uintptr_t)(e00 + 8u);
    uint32_t c00 = *(volatile uint32_t *)(uintptr_t)(e00 + 12u);
    uint32_t r01 = *(volatile uint32_t *)(uintptr_t)(e01 + 0u);
    uint32_t o01 = *(volatile uint32_t *)(uintptr_t)(e01 + 4u);
    uint32_t s01 = *(volatile uint32_t *)(uintptr_t)(e01 + 8u);
    uint32_t c01 = *(volatile uint32_t *)(uintptr_t)(e01 + 12u);
    uint32_t r12 = *(volatile uint32_t *)(uintptr_t)(e12 + 0u);
    uint32_t o12 = *(volatile uint32_t *)(uintptr_t)(e12 + 4u);
    uint32_t s12 = *(volatile uint32_t *)(uintptr_t)(e12 + 8u);
    uint32_t c12 = *(volatile uint32_t *)(uintptr_t)(e12 + 12u);

    /* Case 3 (Region 3 split) disabled by default after CRASH97 (miss=0x52) until
     * m7[0x00] owner and 10-bit Viton-HEAD table are verified; keep Case 1 for 8-bit. */
    if (0 && r00 == 3u && o00 == 0u && s00 == OG_MNAV_E00_SZ_OLD && c00 == OG_MNAV_E00_CNT_OLD &&
        r01 == 4u && o01 == 0u && s01 == OG_MNAV_E01_SZ_OLD && c01 == OG_MNAV_E01_CNT_OLD &&
        r12 == 4u && o12 == OG_MNAV_E12_OFS_OLD && s12 == OG_MNAV_E12_SZ_OLD && c12 == 2u)
    {
        *(volatile uint32_t *)(uintptr_t)(e00 + 12u) = OG_MNAV_E00_CNT_NEW;
        ogate_clean_ram_u32(e00 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 0u) = 3u;
        ogate_clean_ram_u32(e01 + 0u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 4u) = OG_MNAV_E01_R3_OFS;
        ogate_clean_ram_u32(e01 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_R3_SZ_NEW;
        ogate_clean_ram_u32(e01 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_NEW;
        ogate_clean_ram_u32(e01 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = 0u;
        ogate_clean_ram_u32(e12 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
        ogate_clean_ram_u32(e12 + 8u);
        return 3;
    }

    if (r01 == 4u && o01 == 0u && s01 == OG_MNAV_E01_SZ_OLD && c01 == OG_MNAV_E01_CNT_OLD &&
        r12 == 4u && o12 == OG_MNAV_E12_OFS_OLD && s12 == OG_MNAV_E12_SZ_OLD && c12 == 2u)
    {
        *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_NEW;
        ogate_clean_ram_u32(e01 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_NEW;
        ogate_clean_ram_u32(e01 + 12u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_NEW;
        ogate_clean_ram_u32(e12 + 4u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
        ogate_clean_ram_u32(e12 + 8u);
        return 1;
    }
    if (s12 == OG_MNAV_E12_SZ_OLD && c12 == 3u)
    {
        *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_NEW;
        ogate_clean_ram_u32(e12 + 8u);
        *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = 2u;
        ogate_clean_ram_u32(e12 + 12u);
        return 2;
    }
    return 0;
}

static void ogate_mnav_apply(void *priv, int delta)
{
    char b[200];
    uint32_t m;
    int s, hits = 0;

    (void)priv;
    (void)delta;
    if (og_mnav_applied) return;
    m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
    if (!ogate_ram_ptr_ok(m))
    {
        snprintf(b, sizeof(b), "mnav: bad ptr 0x%08X\n", (unsigned)m);
        ogate_log(b);
        return;
    }
    memset(og_mnav_kind, 0, sizeof(og_mnav_kind));
    for (s = 0; s < 10; s++)
    {
        int k = ogate_mnav_patch_sub(m, s);
        if (k)
        {
            og_mnav_kind[s] = (uint8_t)k;
            hits++;
            snprintf(b, sizeof(b), "mnav %s apply OK (case %d) @0x%08X\n",
                     og_mnav_subs[s].name, k, (unsigned)m);
            ogate_log(b);
        }
    }
    if (hits > 0)
    {
        og_mnav_obj = m;
        og_mnav_applied = 1;
        snprintf(b, sizeof(b), "mnav apply OK: %d sub-map(s) expanded yuv 15.0M + raw 23.6M\n", hits);
        ogate_log(b);
    }
    else
    {
        uint32_t e01 = m + OG_MNAV_E01_OFS;
        uint32_t e12 = m + OG_MNAV_E12_OFS;
        snprintf(b, sizeof(b),
                 "mnav: no matching sub-map; m7 e01=(%d,0x%X,0x%08X,%d) e12=(%d,0x%X,0x%08X,%d)\n",
                 (int)*(volatile uint32_t *)(uintptr_t)(e01 + 0u),
                 (unsigned)*(volatile uint32_t *)(uintptr_t)(e01 + 4u),
                 (unsigned)*(volatile uint32_t *)(uintptr_t)(e01 + 8u),
                 (int)*(volatile uint32_t *)(uintptr_t)(e01 + 12u),
                 (int)*(volatile uint32_t *)(uintptr_t)(e12 + 0u),
                 (unsigned)*(volatile uint32_t *)(uintptr_t)(e12 + 4u),
                 (unsigned)*(volatile uint32_t *)(uintptr_t)(e12 + 8u),
                 (int)*(volatile uint32_t *)(uintptr_t)(e12 + 12u));
        ogate_log(b);
    }
}

static void ogate_mnav_recheck(void)
{
    char b[96];
    uint32_t m;
    int s;

    if (!og_mnav_applied || !ogate_safe_point()) return;
    m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
    if (!ogate_ram_ptr_ok(m)) return;
    for (s = 0; s < 10; s++)
    {
        int k = ogate_mnav_patch_sub(m, s);
        if (k)
        {
            og_mnav_kind[s] = (uint8_t)k;
            og_mnav_obj = m;
            snprintf(b, sizeof(b), "mnav %s: re-applied (case %d)\n",
                     og_mnav_subs[s].name, k);
            ogate_log(b);
        }
    }
}

/* Patch #21 (R6 og_memmap_words twin — Prima::DevPathParam.c 0xE1042D58 +
 * Prima::DevPathProductParam.c 0xE104B228, 85 x 0x190 byte-for-byte twin):
 * Only 4 ROM literals reference these two tables (0xE074D6D8/0xE074DAD4 ->
 * 0xE1042D58 and 0xE0173154/0xE01733A8 -> 0xE104B228). Copy once to RAM
 * (34,000 B), patch all 6 full-frame 4K records (+0x6C/+0x78, aligned +0x10/
 * +0x98, RAW +0x130, YUV +0x170), and redirect all 4 ROM literals. */
#define OG_DEVPATH_BASE       0xE1042D58u
#define OG_DEVPATH_PROD_BASE  0xE104B228u
#define OG_DEVPATH_CNT        85u
#define OG_DEVPATH_STRIDE     0x190u
#define OG_DEVPATH_LEN        (OG_DEVPATH_CNT * OG_DEVPATH_STRIDE)
#define OG_DEVPATH_LIT0       0xE074D6D8u
#define OG_DEVPATH_LIT1       0xE074DAD4u
#define OG_DEVPATH_LIT2       0xE0173154u
#define OG_DEVPATH_LIT3       0xE01733A8u

static void ogate_devpath_apply(void *priv, int delta)
{
    struct patch p[4];
    char b[200];
    uint32_t i, hits = 0, base_dst;
    uint32_t th = (uint32_t)(og_th >= 480 && og_th <= 4320 ? og_th : 2560);
    uint32_t th_al = (th + 63u) & ~63u;
    int rc, rc_res;

    (void)priv;
    (void)delta;
    if (og_devpath_applied) return;
    if (!og_devpath_copy) og_devpath_copy = malloc(OG_DEVPATH_LEN);
    if (!og_devpath_copy) { ogate_log("devpath: malloc failed\n"); return; }

    if (*(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT0 != OG_DEVPATH_BASE ||
        *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT1 != OG_DEVPATH_BASE ||
        *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT2 != OG_DEVPATH_PROD_BASE ||
        *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT3 != OG_DEVPATH_PROD_BASE)
    {
        ogate_log("devpath: ROM literals not stock\n");
        return;
    }

    base_dst = (uint32_t)(uintptr_t)og_devpath_copy;
    memcpy(og_devpath_copy, (const void *)(uintptr_t)OG_DEVPATH_BASE, OG_DEVPATH_LEN);
    for (i = 0; i < OG_DEVPATH_CNT; i++)
    {
        uint32_t *r = (uint32_t *)(void *)(og_devpath_copy + i * OG_DEVPATH_STRIDE);
        if (r[0x68u / 4u] == 3840u && r[0x6Cu / 4u] == 2160u &&
            r[0x74u / 4u] == 3840u && r[0x78u / 4u] == 2160u &&
            r[0x130u / 4u] == 0x0138A980u)
        {
            r[0x6Cu / 4u] = th;
            r[0x78u / 4u] = th;
            if (th > 2160u)
            {
                if (r[0x10u / 4u] < th_al) r[0x10u / 4u] = th_al;
                if (r[0x98u / 4u] == 2176u) r[0x98u / 4u] = th_al;
                r[0x130u / 4u] = 6048u * 4020u;
                if (r[0x170u / 4u] == 0x00CC0000u) r[0x170u / 4u] = 6144u * th_al;
            }
            hits++;
        }
    }
    if (hits != 6u)
    {
        snprintf(b, sizeof(b), "devpath: expected 6 hits, got %d\n", (int)hits);
        ogate_log(b);
        return;
    }
    ogate_clean_ram_range(base_dst, OG_DEVPATH_LEN);

    memset(p, 0, sizeof(p));
    p[0].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT0;
    p[0].old_value = OG_DEVPATH_BASE;
    p[0].new_value = base_dst;
    p[0].size = 4; p[0].keep_rom_memtype = 1;
    p[0].description = "ogate DevPathParam lit0";

    p[1].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT1;
    p[1].old_value = OG_DEVPATH_BASE;
    p[1].new_value = base_dst;
    p[1].size = 4; p[1].keep_rom_memtype = 1;
    p[1].description = "ogate DevPathParam lit1";

    p[2].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT2;
    p[2].old_value = OG_DEVPATH_PROD_BASE;
    p[2].new_value = base_dst;
    p[2].size = 4; p[2].keep_rom_memtype = 1;
    p[2].description = "ogate DevPathProductParam lit2";

    p[3].addr = (uint8_t *)(uintptr_t)OG_DEVPATH_LIT3;
    p[3].old_value = OG_DEVPATH_PROD_BASE;
    p[3].new_value = base_dst;
    p[3].size = 4; p[3].keep_rom_memtype = 1;
    p[3].description = "ogate DevPathProductParam lit3";

    rc_res = mmu_reserve_pages_for_patches(p, 4u);
    rc     = apply_patches(p, 4u);
    snprintf(b, sizeof(b), "devpath apply n=4 th=%d dst=0x%08X rc_res=%d rc=%d\n",
             (int)th, (unsigned)base_dst, rc_res, rc);
    ogate_log(b);
    if (rc == E_PATCH_OK)
        og_devpath_applied = 1;
}

/* ---- Direction A: R6 OG_LVCAP twin ----
 * 0xE1393C9C is the ONLY row -> sensor_slot map in the whole 64 MB ROM (verified:
 * one u32 copy, zero u8/u16 copies).  Mode2Row(0xE0B26EB8) maps 4K 24/25/30p
 * (imager_mode 0x1B/0x36) to row 13, so 0xE1393CD0 = slot 6 (16:9 6192x3496).
 * Writing 0 there makes the firmware program factory Slot #0 instead, whose
 * DIGIC blob already carries HEAD 6192x4120, readout 1030 HDs, HD-1 = 797 and
 * untouched CMOS ModeInit/SR lists - i.e. Canon's own factory 3:2 sequence.
 * Stock-checked and revertible; 1 ROM slot; keep_rom_memtype keeps the flash
 * cache attributes of the 0xE1300000 supersection (aegrid/timing already live there). */
#define OG_SLOT_ROW13_ADDR 0xE1393CD0u
#define OG_SLOT_ROW13_OLD  6u
#define OG_SLOT_ROW13_NEW  0u

#define OG_DAFMODE_W0_ADDR 0xE0C2277Cu
#define OG_DAFMODE_W0_OLD  0xD03B2833u
#define OG_DAFMODE_W0_NEW  0xD0392833u
#define OG_DAFMODE_W1_ADDR 0xE0C227A4u
#define OG_DAFMODE_W1_OLD  0x3F35373Fu
#define OG_DAFMODE_W1_NEW  0x3F35353Fu

#define OG_DAFCAP_MAIN_BASE 0xE1397E48u
#define OG_DAFCAP_MAIN_CNT  85u
#define OG_DAFCAP_FACT_BASE 0xE1398244u
#define OG_DAFCAP_FACT_CNT  93u
#define OG_DAFCAP_MAIN_LIT  0xE0731A14u
#define OG_DAFCAP_FACT_LIT  0xE07318B0u

/* Remap 0xE0C22778 (called via 0xE0731454) daf_mode 4 -> 2 for all 8 row 13
 * modes (27, 35, 42, 51, 54, 88, 89, 92). In ImageSequenceParam.c, slot 0
 * maps to row 1 (0xE0B7067E), where col 4 has 0xFFFFFFFF sentinels (assert at
 * line 1757) while col 2 is Canon's factory 3:2 LV table (zero sentinels).
 * All 7 words span 116 bytes on page 0xE0C20000 (gap <= 36B < 0x100) and merge
 * into 1 MAX_PATCHES slot via ogate_apply_cells(..., is_insn=1). */
static const struct og_ae_cell og_r8_dafmode_cells[7] = {
    { 0xE0C2277Cu, 0xD03B2833u, 0xD0392833u }, /* mode 51 (0x33): beq -> movs r4,#2 */
    { 0xE0C227A4u, 0x3F35373Fu, 0x3F35353Fu }, /* mode 27 (0x1B) byte[1]: 0x37 -> 0x35 */
    { 0xE0C227ACu, 0x3F3F373Bu, 0x3F3F353Bu }, /* mode 35 (0x23) byte[1]: 0x37 -> 0x35 */
    { 0xE0C227B4u, 0x00353537u, 0x00353535u }, /* mode 42 (0x2A) byte[0]: 0x37 -> 0x35 */
    { 0xE0C227C4u, 0x181A1A18u, 0x18181A18u }, /* mode 54 (0x36) byte[2]: 0x1A -> 0x18 */
    { 0xE0C227E8u, 0x18221A1Au, 0x18221818u }, /* modes 88,89 (0x58,0x59) bytes[0..1]: 0x1A -> 0x18 */
    { 0xE0C227ECu, 0x1822181Au, 0x18221818u }, /* mode 92 (0x5C) byte[0]: 0x1A -> 0x18 */
};

static uint32_t og_dafcap_ram[(OG_DAFCAP_MAIN_CNT + OG_DAFCAP_FACT_CNT) * 3u]
    __attribute__((aligned(32)));
static uint32_t og_dafcap_paddrs[2];
static int og_dafcap_np;
static uint32_t og_slot_paddrs[1];
static int og_slot_np;
static uint32_t og_dafmode_paddrs[1];
static int og_dafmode_np;
static int og_slot_applied;

static int ogate_is_row13_mode(uint32_t m)
{
    return m == 27u || m == 35u || m == 42u || m == 51u ||
           m == 54u || m == 88u || m == 89u || m == 92u;
}

static uint32_t ogate_patch_dafcap_table(uint32_t rom_base, uint32_t *dst, uint32_t cnt)
{
    uint32_t i, hits = 0;

    memcpy(dst, (const void *)(uintptr_t)rom_base, cnt * 12u);
    for (i = 0; i < cnt; i++)
    {
        uint32_t *e = dst + i * 3u;
        if (ogate_is_row13_mode(e[0]) && e[1] == 4u)
        {
            e[1] = 2u;
            e[2] = 6u; /* Hadi=0: 6024x824 matching ImageSequenceParam slot0 col2 */
            hits++;
        }
    }
    return hits;
}

static void ogate_slot_remap_apply(void *priv, int delta)
{
    struct og_ae_cell cell, dc_cells[2];
    char b[180];
    int rc, rc_res = 0, rc_dm, rc_res_dm = 0, rc_dc, rc_res_dc = 0;
    uint32_t cur, hits0, hits1;
    uint32_t *t0 = &og_dafcap_ram[0];
    uint32_t *t1 = &og_dafcap_ram[OG_DAFCAP_MAIN_CNT * 3u];

    (void)priv;
    (void)delta;
    if (og_slot_applied) return;
    cur = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR;
    if (cur != OG_SLOT_ROW13_OLD)
    {
        snprintf(b, sizeof(b), "slot13: @0x%08X is %d not %d - refused\n",
                 (unsigned)OG_SLOT_ROW13_ADDR, (int)cur, (int)OG_SLOT_ROW13_OLD);
        ogate_log(b);
        NotifyBox(3500, "OG slot13: word not stock");
        return;
    }

    hits0 = ogate_patch_dafcap_table(OG_DAFCAP_MAIN_BASE, t0, OG_DAFCAP_MAIN_CNT);
    hits1 = ogate_patch_dafcap_table(OG_DAFCAP_FACT_BASE, t1, OG_DAFCAP_FACT_CNT);
    if (hits0 != 8u || hits1 != 8u)
    {
        snprintf(b, sizeof(b), "dafcap: bad hits %d/%d (expected 8/8)\n",
                 (int)hits0, (int)hits1);
        ogate_log(b);
        NotifyBox(3500, "OG dafcap: table mismatch");
        return;
    }
    ogate_clean_ram_range((uint32_t)(uintptr_t)og_dafcap_ram,
                          (uint32_t)sizeof(og_dafcap_ram));

    dc_cells[0].addr  = OG_DAFCAP_FACT_LIT;
    dc_cells[0].stock = OG_DAFCAP_FACT_BASE;
    dc_cells[0].val   = (uint32_t)(uintptr_t)t1;
    dc_cells[1].addr  = OG_DAFCAP_MAIN_LIT;
    dc_cells[1].stock = OG_DAFCAP_MAIN_BASE;
    dc_cells[1].val   = (uint32_t)(uintptr_t)t0;
    rc_dc = ogate_apply_cells(dc_cells, 2, "ogate dafcap row13 col2->6",
                              og_dafcap_paddrs, &og_dafcap_np, &rc_res_dc, 0);
    snprintf(b, sizeof(b), "dafcap apply n=2 (%d slots) rc_res=%d rc=%d dst=0x%08X\n",
             og_dafcap_np, rc_res_dc, rc_dc, (unsigned)(uintptr_t)t0);
    ogate_log(b);
    if (rc_dc != E_PATCH_OK)
    {
        NotifyBox(3500, "OG dafcap patch err %d", rc_dc);
        return;
    }

    rc_dm = ogate_apply_cells(og_r8_dafmode_cells, 7, "ogate dafmode row13 4->2",
                              og_dafmode_paddrs, &og_dafmode_np, &rc_res_dm, 1);
    snprintf(b, sizeof(b), "dafmode apply n=7 (%d slots) rc_res=%d rc=%d w0=0x%08X\n",
             og_dafmode_np, rc_res_dm, rc_dm,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR);
    ogate_log(b);
    if (rc_dm != E_PATCH_OK)
    {
        if (og_dafcap_np > 0)
        {
            ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
            og_dafcap_np = 0;
        }
        NotifyBox(3500, "OG dafmode patch err %d", rc_dm);
        return;
    }

    cell.addr  = OG_SLOT_ROW13_ADDR;
    cell.stock = OG_SLOT_ROW13_OLD;
    cell.val   = OG_SLOT_ROW13_NEW;
    rc = ogate_apply_cells(&cell, 1, "ogate slot13 row13->slot0",
                           og_slot_paddrs, &og_slot_np, &rc_res, 0);
    snprintf(b, sizeof(b), "slot13 apply rc_res=%d rc=%d now=%d\n",
             rc_res, rc,
             (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR);
    ogate_log(b);
    if (rc != E_PATCH_OK)
    {
        if (og_dafmode_np > 0)
        {
            ogate_unpatch_addrs(og_dafmode_paddrs, og_dafmode_np);
            og_dafmode_np = 0;
        }
        if (og_dafcap_np > 0)
        {
            ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
            og_dafcap_np = 0;
        }
        return;
    }
    og_slot_applied = 1;
}

/* Direction A entry point: RAW pipe first (OutImageSize/AE/SAP/MvRaw/SapIO/OBI/
 * MNav/scaler), then move row 13 onto factory Slot #0.  Nothing in the CMOS or
 * DIGIC RAM blobs is written, so Canon's SYNGEN1 (INT-10h) phase stays stock. */
static void ogate_slot0_apply(void *priv, int delta)
{
    char b[200];

    (void)priv;
    (void)delta;
    if (og_slot_applied) { NotifyBox(2500, "OG: slot 0 already patched"); return; }
    if (RECORDING)
    {
        og_slot_pending = 0;
        ogate_log("slot0: refused while RECORDING\n");
        NotifyBox(3000, "OG: Stop recording first");
        return;
    }
    if (!ogate_safe_point())
    {
        og_slot_pending = 1;
        ogate_log("slot0: deferred until safe point (press MENU or Photo mode)\n");
        NotifyBox(4000, "OG: Press Canon MENU or Photo mode to apply Slot0");
        return;
    }
    og_slot_pending = 0;
    ogate_mode_line();

    if (!ogate_rawpipe_apply(og_slot_mode == 1)) return;
    ogate_slot_remap_apply(0, 0);
    if (!og_slot_applied) return;

    ogate_arm_mode_snapshot();
    snprintf(b, sizeof(b),
             "slot0 apply OK: row13 @0x%08X -> slot %d (factory 6192x4120), timing=%d\n",
             (unsigned)OG_SLOT_ROW13_ADDR,
             (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR,
             og_slot_mode == 1 ? 1 : 0);
    ogate_log(b);
    NotifyBox(4000, "OG Slot0 3:2 + RAW Pipe ON");
}

static void ogate_verify(void *priv, int delta)
{
    char b[256];
    int i, patched = 0;
    uint32_t v;

    (void)priv;
    (void)delta;
    ogate_mode_line();
    ogate_log("==== OGATE VERIFY (5 patch groups) ====\n");
    snprintf(b, sizeof(b), "  patch budget: %d used of MAX_PATCHES=%d\n",
             (int)num_patches, (int)MAX_PATCHES);
    ogate_log(b);

    /* 1) playback size index */
    v = *(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR;
    snprintf(b, sizeof(b), "  pbidx  @0x%08X = 0x%08X %s\n",
             (unsigned)OG_PB_SIZEIDX_ADDR, (unsigned)v,
             v == OG_PB_SIZEIDX_NEW ? "PATCHED" :
             v == OG_PB_SIZEIDX_OLD ? "stock" : "UNKNOWN");
    ogate_log(b);
    if (v == OG_PB_SIZEIDX_NEW) patched++;

    /* 2) encoder size class */
    v = *(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR;
    snprintf(b, sizeof(b), "  enccls @0x%08X = 0x%08X %s\n",
             (unsigned)OG_ENC_CLASS_ADDR, (unsigned)v,
             v == OG_ENC_CLASS_NEW ? "PATCHED" :
             v == OG_ENC_CLASS_OLD ? "stock" : "UNKNOWN");
    ogate_log(b);
    if (v == OG_ENC_CLASS_NEW) patched++;

    /* 3) the seven 4K records */
    {
        int n = 0;
        for (i = 0; i < (int)OG_TBL_COUNT; i++)
        {
            uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
            uint32_t w = *(volatile uint32_t *)(rec + 0);
            uint32_t h = *(volatile uint32_t *)(rec + 4);
            if (h != 2160u) n++;
            if (i < 2 || h != 2160u)
            {
                snprintf(b, sizeof(b), "  table  rec[%d] %d x %d %s\n",
                         OG_TBL_FIRST + i, (int)w, (int)h,
                         h == 2160u ? "stock" : "PATCHED");
                ogate_log(b);
            }
        }
        snprintf(b, sizeof(b), "  table  %d/%d records changed (target h=%d)\n",
                 n, (int)OG_TBL_COUNT, og_th);
        ogate_log(b);
        if (n) patched++;
    }

    /* 4) OutImageSize full-height words */
    {
        uint32_t c6  = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR;
        uint32_t c13 = *(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR;
        snprintf(b, sizeof(b), "  imgsz  col6=%d col13=%d %s\n",
                 (int)c6, (int)c13,
                 (c6 == OG_IMGH_FULL && c13 == OG_IMGH_FULL) ? "PATCHED" :
                 (c6 == OG_IMGH_STOCK && c13 == OG_IMGH_STOCK) ? "stock" : "MIXED");
        ogate_log(b);
        if (c6 == OG_IMGH_FULL) patched++;
    }

    /* 5) sensor readout window (experimental) */
    {
        uint32_t w1 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR;
        uint32_t w2 = *(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR;
        snprintf(b, sizeof(b), "  senwin w1=0x%08X w2=0x%08X %s\n",
                 (unsigned)w1, (unsigned)w2,
                 (w1 == OG_SENWIN_W1_NEW) ? "PATCHED" :
                 (w1 == OG_SENWIN_W1_OLD) ? "stock" : "UNKNOWN");
        ogate_log(b);
        if (w1 == OG_SENWIN_W1_NEW) patched++;
    }

    /* Optional patch #6: encoder level state (does not count in the 5/5). */
    {
        int i, bumped = 0, low = 0;
        for (i = 0; i < (int)OG_ENC_N; i++)
        {
            uint32_t rec = OG_ENC_TBL + (uint32_t)i * OG_ENC_REC;
            uint32_t lv = *(volatile uint32_t *)(uintptr_t)(rec + OG_ENC_LEVEL_OFS);
            if (lv >= 60u) bumped++;
            else if (lv == 51u || lv == 52u) low++;
        }
        snprintf(b, sizeof(b), "  enclevel: %d record(s) >=60, %d at 51/52  (ogate.lvl=%d)\n",
                 bumped, low, og_lvl);
        ogate_log(b);
    }

    /* Read-only report of PprchMvDevelop rec[19] & MultDirect md[0] (2 literal slots). */
    {
        uint32_t dev_ptr = *(volatile uint32_t *)(uintptr_t)OG_DEV_LIT;
        uint32_t md_ptr  = *(volatile uint32_t *)(uintptr_t)OG_MD_LIT;
        const uint8_t *rec19 = (const uint8_t *)(uintptr_t)(dev_ptr + OG_DEV_REC_IDX * OG_DEV_STRIDE);
        const uint8_t *md0   = (const uint8_t *)(uintptr_t)(md_ptr - OG_MD_LIT_OFF + OG_MD_REC0_OFF);
        uint32_t b0   = *(const volatile uint32_t *)(const void *)(rec19 + 0x04Cu);
        uint32_t b1   = *(const volatile uint32_t *)(const void *)(rec19 + 0x050u);
        uint32_t outH = *(const volatile uint32_t *)(const void *)(rec19 + 0x4F0u);
        uint32_t inH  = *(const volatile uint32_t *)(const void *)(md0 + 0x03Cu);
        snprintf(b, sizeof(b),
                 "  scaler: %s rec19=(%d,%d)->%d md0=%d  %s\n",
                 dev_ptr == OG_DEV_BASE ? "ROM" : "RAM",
                 (int)b0, (int)b1, (int)outH, (int)inH,
                 (dev_ptr != OG_DEV_BASE && md_ptr != OG_MD_LIT_STOCK) ? "PATCHED" : "stock");
        ogate_log(b);
    }

    /* Patch #11 readback: the ImgDevOrcaParam.c default height. */
    snprintf(b, sizeof(b), "  orcaparam: @0x%08X = 0x%08X  %s\n",
             (unsigned)OG_ORCAP_H,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAP_H,
             *(volatile uint32_t *)(uintptr_t)OG_ORCAP_H != OG_ORCAP_H_OLD
                 ? "PATCHED" : "stock(2160)");
    ogate_log(b);
    {
        uint32_t p1 = *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT1;
        uint32_t p2 = *(volatile uint32_t *)(uintptr_t)OG_DEVPATH_LIT2;
        const uint8_t *r0 = (const uint8_t *)(uintptr_t)p1;
        uint32_t h1 = *(const volatile uint32_t *)(const void *)(r0 + 0x6Cu);
        uint32_t h2 = *(const volatile uint32_t *)(const void *)(r0 + 0x78u);
        uint32_t al = *(const volatile uint32_t *)(const void *)(r0 + 0x98u);
        uint32_t yv = *(const volatile uint32_t *)(const void *)(r0 + 0x170u);
        snprintf(b, sizeof(b), "  devpath: %s h=%d/%d al=%d yuv=0x%08X  %s\n",
                 (p1 == OG_DEVPATH_BASE && p2 == OG_DEVPATH_PROD_BASE) ? "ROM" : "RAM",
                 (int)h1, (int)h2, (int)al, (unsigned)yv,
                 (p1 != OG_DEVPATH_BASE && p2 != OG_DEVPATH_PROD_BASE) ? "PATCHED" : "stock");
        ogate_log(b);
    }

    /* Patch #12 readback: OrcaCtrlUtil + MovieRecorder #1/#2 (8 slots; DevelopIO omitted). */
    snprintf(b, sizeof(b), "  orcactrl: tbb=0x%08X mr1=0x%08X  %s\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H,
             (*(volatile uint32_t *)(uintptr_t)OG_ORCAC_TBB == OG_ORCAC_TBB_NEW &&
              *(volatile uint32_t *)(uintptr_t)OG_MOVREC1_H != OG_MOVREC1_H_OLD)
                 ? "PATCHED" : "stock");
    ogate_log(b);

    /* Patch #13 readback: live CMOS + DIGIC sensor blobs (R8_BLOB_PTRS 0x9378). */
    {
        uint32_t cmos = *(volatile uint32_t *)(uintptr_t)OG_R8_CMOS_PTR;
        uint32_t dig  = *(volatile uint32_t *)(uintptr_t)OG_R8_DIGIC_PTR;
        if (ogate_ram_ptr_ok(cmos) && ogate_ram_ptr_ok(dig))
        {
            uint32_t cv = *(volatile uint32_t *)(uintptr_t)(cmos + OG_R8_CMOS_ROWS_OFF);
            uint32_t dv = *(volatile uint32_t *)(uintptr_t)(dig + og_r8_digic_cells[0].off + 4u);
            snprintf(b, sizeof(b), "  sblob: cmos=0x%08X dig=0x%08X  %s\n",
                     (unsigned)cv, (unsigned)dv,
                     (cv == OG_R8_CMOS_ROWS_NEW && dv == og_r8_digic_cells[0].val)
                         ? "PATCHED(4120)" : "stock(3496)");
            ogate_log(b);
        }
    }
    /* Direction A readback: row 13 (4K 24/25/30p) sensor slot & daf_mode. */
    {
        uint32_t sv = *(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR;
        uint32_t w0 = *(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR;
        uint32_t w1 = *(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W1_ADDR;
        snprintf(b, sizeof(b), "  slot13: @0x%08X = %d  %s\n",
                 (unsigned)OG_SLOT_ROW13_ADDR, (int)sv,
                 sv == OG_SLOT_ROW13_NEW ? "PATCHED(slot0)" : "stock(slot6)");
        ogate_log(b);
        uint32_t dm_main = *(volatile uint32_t *)(uintptr_t)OG_DAFCAP_MAIN_LIT;
        uint32_t dm_fact = *(volatile uint32_t *)(uintptr_t)OG_DAFCAP_FACT_LIT;
        snprintf(b, sizeof(b), "  dafmode: w0=0x%08X w1=0x%08X  %s\n",
                 (unsigned)w0, (unsigned)w1,
                 (w0 == OG_DAFMODE_W0_NEW && w1 == OG_DAFMODE_W1_NEW) ? "PATCHED(col2)" :
                 (w0 == OG_DAFMODE_W0_OLD && w1 == OG_DAFMODE_W1_OLD) ? "stock(col4)" : "MIXED");
        ogate_log(b);
        snprintf(b, sizeof(b), "  dafcap: main=0x%08X fact=0x%08X  %s\n",
                 (unsigned)dm_main, (unsigned)dm_fact,
                 (dm_main != OG_DAFCAP_MAIN_BASE && dm_fact != OG_DAFCAP_FACT_BASE) ? "PATCHED(mode6)" :
                 (dm_main == OG_DAFCAP_MAIN_BASE && dm_fact == OG_DAFCAP_FACT_BASE) ? "stock" : "MIXED");
        ogate_log(b);
    }
    {
        uint32_t p0 = *(volatile uint32_t *)(uintptr_t)og_post_slots[0];
        uint32_t th_live = *(volatile uint32_t *)(uintptr_t)(p0 + 0x58u);
        uint32_t rat_num = *(volatile uint32_t *)(uintptr_t)(p0 + 0xC8u);
        uint32_t rat_den = *(volatile uint32_t *)(uintptr_t)(p0 + 0xD0u);
        snprintf(b, sizeof(b), "  postdev: %s outH=%d ratio=%d:%d  %s\n",
                 p0 == og_post_stock[0] ? "ROM" : "RAM",
                 (int)th_live, (int)rat_num, (int)rat_den,
                 (og_postdev_applied && p0 != og_post_stock[0]) ? "PATCHED" : "stock");
        ogate_log(b);
    }

    snprintf(b, sizeof(b), "  encpool: R2=0x%08X M1=0x%08X B1=0x%08X sl=0x%08X hevc=%d  %s\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE053BBB4u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE09030D4u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC300u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC4A0u,
             (int)*(volatile uint32_t *)(uintptr_t)0xE222ACECu,
             (*(volatile uint32_t *)(uintptr_t)0xE053BBB4u == 0xF8C42105u &&
              *(volatile uint32_t *)(uintptr_t)0xE09030D4u == 0x05500000u &&
              *(volatile uint32_t *)(uintptr_t)0xE05AC300u == 0x900370BCu &&
              *(volatile uint32_t *)(uintptr_t)0xE05AC4A0u == 0x1B0BC8C0u &&
              *(volatile uint32_t *)(uintptr_t)0xE222ACECu == 61u) ? "PATCHED" : "stock");
    ogate_log(b);
        snprintf(b, sizeof(b),
                 "  10bit-diag: mode=%d p6nop=0x%08X pool11=0x%08X R1=0x%08X sl2=0x%08X Orca28=0x%08X\n",
                 og_10bit_mode,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902CACu,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902CB8u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE0902D7Cu,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0xE05AC4C0u,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)0x00023A20u);
        ogate_log(b);

    snprintf(b, sizeof(b), "  canvas: @0xE066BF48=0x%08X @+4=0x%08X  %s\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE066BF48u,
             (unsigned)*(volatile uint32_t *)(uintptr_t)0xE066BF4Cu,
             *(volatile uint32_t *)(uintptr_t)0xE066BF48u == 0xF44FE004u ? "stock(640x426)" : "PATCHED");
    ogate_log(b);

    snprintf(b, sizeof(b), "  aegrid: winH=%d,%d rod25=%d  %s\n",
             (int)*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu,
             (int)*(volatile uint32_t *)(uintptr_t)0xE13ABD0Cu,
             (int)(*(volatile uint32_t *)(uintptr_t)0xE138D60Cu & 0xFFFFu),
             (*(volatile uint32_t *)(uintptr_t)0xE13AB68Cu == 4000u &&
              *(volatile uint32_t *)(uintptr_t)0xE13ABD0Cu == 3996u)
                 ? "PATCHED(4000/3996)" : "stock(3376/3372)");
    ogate_log(b);
    {
        uint32_t t2 = *(volatile uint32_t *)(uintptr_t)0xE138D60Cu;
        uint32_t t4 = *(volatile uint32_t *)(uintptr_t)0xE138DA94u;
        uint32_t t6 = *(volatile uint32_t *)(uintptr_t)0xE138DF1Cu;
        snprintf(b, sizeof(b), "  timing: t2=0x%08X t4=0x%08X t6=0x%08X  %s\n",
                 (unsigned)t2, (unsigned)t4, (unsigned)t6,
                 (t2 == 0x08140814u && t4 == 0x031E031Eu && t6 == 0x47694769u) ? "PATCHED(slot0:2068/798)" :
                 t2 == 0x05320532u ? "PATCHED(1330)" :
                 (t2 == 0x04960496u && t4 == 0x031F031Fu && t6 == 0x2DA62DA6u) ? "stock(1174/799)" : "MIXED");
        ogate_log(b);
    }
    snprintf(b, sizeof(b), "  shditg: @0x%08X = 0x%08X  %s\n",
             (unsigned)OG_SHDITG_LIT,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SHDITG_LIT,
             *(volatile uint32_t *)(uintptr_t)OG_SHDITG_LIT == OG_SHDITG_BASE ? "stock(3388)" : "PATCHED(4020)");
    ogate_log(b);
    snprintf(b, sizeof(b), "  cshd: h=%d yOff=%d  %s\n",
             (int)*(volatile uint32_t *)(uintptr_t)0xE1F7251Cu,
             (int)*(volatile uint32_t *)(uintptr_t)0xE1F7252Cu,
             *(volatile uint32_t *)(uintptr_t)0xE1F7251Cu == 4020u ? "PATCHED(4020)" : "stock(3388)");
    ogate_log(b);
    snprintf(b, sizeof(b), "  rawpipe: sap=%d mvraw=%d sapio=%d obi=%d shd=%d cshd=%d\n",
             og_sapall_applied, og_mvraw_applied, og_sapio_applied, og_obi_applied,
             og_shditg_applied, og_cshd_applied);
    ogate_log(b);
    {
        uint32_t v0 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL0;
        uint32_t v1 = *(volatile uint32_t *)(uintptr_t)OG_ORBIT_RAM_VAL1;
        snprintf(b, sizeof(b), "  orbitram: v0=0x%08X v1=0x%08X  %s\n",
                 (unsigned)v0, (unsigned)v1,
                 (v0 == OG_ORBIT_FULL_SZ && v1 == OG_ORBIT_FULL_SZ) ? "PATCHED(4120)" : "stock");
        ogate_log(b);
    }
    {
        uint32_t m = *(volatile uint32_t *)(uintptr_t)OG_MNAV_PTR;
        if (ogate_ram_ptr_ok(m))
        {
            int s, n_subs = 0;
            uint32_t e01 = m + OG_MNAV_E01_OFS;
            uint32_t e12 = m + OG_MNAV_E12_OFS;
            uint32_t sz01 = *(volatile uint32_t *)(uintptr_t)(e01 + 8u);
            uint32_t sz12 = *(volatile uint32_t *)(uintptr_t)(e12 + 8u);
            for (s = 0; s < 10; s++)
                if (og_mnav_kind[s]) n_subs++;
            snprintf(b, sizeof(b), "  mnav m7: e01=0x%08X x%d e12=0x%X/0x%08X subs=%d  %s\n",
                     (unsigned)sz01,
                     (int)*(volatile uint32_t *)(uintptr_t)(e01 + 12u),
                     (unsigned)*(volatile uint32_t *)(uintptr_t)(e12 + 4u),
                     (unsigned)sz12, n_subs,
                     (sz01 == OG_MNAV_E01_SZ_NEW && sz12 == OG_MNAV_E12_SZ_NEW)
                         ? "PATCHED(15M+23.6M)" : "stock");
            ogate_log(b);
        }
    }

    /* Patch #10 readback: live RAM 4K frame-size pairs. */
    {
        int n = 0, stock = 0;
        uint32_t a;
        for (a = OG_ENC_LIVE_LO; a + 4u < OG_ENC_LIVE_HI; a += 4u)
        {
            if (*(volatile uint32_t *)(uintptr_t)a != OG_ENC_LIVE_W) continue;
            {
                uint32_t h = *(volatile uint32_t *)(uintptr_t)(a + 4u);
                if (h == (uint32_t)og_th) n++;
                else if (h == OG_ENC_LIVE_H) stock++;
            }
        }
        snprintf(b, sizeof(b), "  live enc: %d pair(s) at %d, %d still 2160\n",
                 n, (int)og_th, stock);
        ogate_log(b);
    }

    /* Patch #9 readback: live DRAM sensor window words. */
    {
        int n = 0;
        uint32_t a;
        for (a = OG_LIVE_LO; a < OG_LIVE_HI; a += 4u)
        {
            uint32_t v = *(volatile uint32_t *)(uintptr_t)a;
            if (v == OG_LIVE_W1_NEW || v == OG_LIVE_W2_NEW) n++;
        }
        snprintf(b, sizeof(b), "  live window: %d full-height word(s) %s\n",
                 n, n ? "PATCHED" : "(stock 3368)");
        ogate_log(b);
    }

    /* Patch #8 readback: TBB entry + the two EncDrvWrapper body words.
     * The TBB word must show idx5 = 0x0D, otherwise the UHD path still jumps
     * into the middle of the body and the width is never stored. */
    snprintf(b, sizeof(b),
             "  encsize2: tbb=0x%08X s2=0x%08X s4=0x%08X s5=0x%08X s6=0x%08X  %s\n",
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S2,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S4,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S5,
             (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S6,
             (*(volatile uint32_t *)(uintptr_t)OG_ENCSZ_TBB == OG_ENCSZ_TBB_NEW &&
              *(volatile uint32_t *)(uintptr_t)OG_ENCSZ_S6  == OG_ENCSZ_S6_NEW)
                 ? "PATCHED" : "stock");
    ogate_log(b);

    /* Downstream live values: what Canon will actually use. */
    {
        const uint32_t WIN = 0xE1F64724u;
        snprintf(b, sizeof(b), "  OutImageSize col6=%dx%d col12=%dx%d col13=%dx%d\n",
                 (int)*(volatile uint32_t *)(WIN + 6u * 16u),
                 (int)*(volatile uint32_t *)(WIN + 6u * 16u + 4u),
                 (int)*(volatile uint32_t *)(WIN + 12u * 16u),
                 (int)*(volatile uint32_t *)(WIN + 12u * 16u + 4u),
                 (int)*(volatile uint32_t *)(WIN + 13u * 16u),
                 (int)*(volatile uint32_t *)(WIN + 13u * 16u + 4u));
        ogate_log(b);
    }

    snprintf(b, sizeof(b), "==== VERIFY: %d/5 groups PATCHED ====\n", patched);
    ogate_log(b);
    NotifyBox(4000, "OG verify: %d/5 patched", patched);
}

static void ogate_restore_mnav_ram(void)
{
    int s;
    if (ogate_ram_ptr_ok(og_mnav_obj))
    {
        for (s = 0; s < 10; s++)
        {
            uint32_t e00 = og_mnav_obj + og_mnav_subs[s].ofs + 0x00u * 16u;
            uint32_t e01 = og_mnav_obj + og_mnav_subs[s].ofs + 0x01u * 16u;
            uint32_t e12 = og_mnav_obj + og_mnav_subs[s].ofs + 0x12u * 16u;
            if (og_mnav_kind[s] == 3u)
            {
                *(volatile uint32_t *)(uintptr_t)(e00 + 12u) = OG_MNAV_E00_CNT_OLD;
                ogate_clean_ram_u32(e00 + 12u);
                *(volatile uint32_t *)(uintptr_t)(e01 + 0u) = 4u;
                ogate_clean_ram_u32(e01 + 0u);
                *(volatile uint32_t *)(uintptr_t)(e01 + 4u) = 0u;
                ogate_clean_ram_u32(e01 + 4u);
                *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_OLD;
                ogate_clean_ram_u32(e01 + 8u);
                *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_OLD;
                ogate_clean_ram_u32(e01 + 12u);
                *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_OLD;
                ogate_clean_ram_u32(e12 + 4u);
                *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
                ogate_clean_ram_u32(e12 + 8u);
            }
            else if (og_mnav_kind[s] == 1u)
            {
                *(volatile uint32_t *)(uintptr_t)(e01 + 8u) = OG_MNAV_E01_SZ_OLD;
                ogate_clean_ram_u32(e01 + 8u);
                *(volatile uint32_t *)(uintptr_t)(e01 + 12u) = OG_MNAV_E01_CNT_OLD;
                ogate_clean_ram_u32(e01 + 12u);
                *(volatile uint32_t *)(uintptr_t)(e12 + 4u) = OG_MNAV_E12_OFS_OLD;
                ogate_clean_ram_u32(e12 + 4u);
                *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
                ogate_clean_ram_u32(e12 + 8u);
            }
            else if (og_mnav_kind[s] == 2u)
            {
                *(volatile uint32_t *)(uintptr_t)(e12 + 8u) = OG_MNAV_E12_SZ_OLD;
                ogate_clean_ram_u32(e12 + 8u);
                *(volatile uint32_t *)(uintptr_t)(e12 + 12u) = 3u;
                ogate_clean_ram_u32(e12 + 12u);
            }
            og_mnav_kind[s] = 0u;
        }
    }
    else
    {
        memset(og_mnav_kind, 0, sizeof(og_mnav_kind));
    }
}

static void ogate_finish_deferred_revert(void)
{
    if (og_mnav_applied)
    {
        ogate_restore_mnav_ram();
        og_mnav_applied = 0;
        ogate_log("revert mnav done\n");
    }
    if (og_sblob_applied)
    {
        ogate_restore_blobs_ram();
        og_sblob_applied = 0;
        ogate_log("revert sblob done\n");
    }
    og_defer_revert = 0;
}

/* Revert everything this module applied, without a reboot.
 * unpatch_memory() is the patch API's counterpart to apply_patches(). */
static void ogate_revert_impl(int force_ram)
{
    char b[256];
    int i, ok = 0;

    if (!og_applied && !og_tbl_applied && !og_pbidx_applied && !og_enccls_applied &&
        !og_imgh_applied && !og_senwin_applied && !og_lvl_applied && !og_scaler_applied &&
        !og_encsz_applied && !og_live_applied && !og_enclive_applied && !og_orcap_applied &&
        !og_devpath_applied && !og_orcactrl_applied && !og_sblob_applied && !og_ae_applied &&
        !og_postdev_applied && !og_encpool_applied && !og_canvas_applied &&
        !og_timing_applied && !og_sapall_applied && !og_mvraw_applied &&
        !og_sapio_applied && !og_obi_applied && !og_shditg_applied && !og_cshd_applied &&
        !og_mnav_applied && !og_slot_applied && !og_slot_pending &&
        !og_live_armed && !og_sblob_pending && !og_apply_pending && !og_defer_revert)
    {
        NotifyBox(2500, "OG: nothing applied");
        return;
    }

    /* Disarm pending apply & 1 Hz / REC re-patch FIRST so CBRs cannot re-dirty RAM mid-revert. */
    og_sblob_pending = 0;
    og_slot_pending = 0;
    og_apply_pending = 0;
    og_live_armed = 0;
    og_armed_valid = 0;
    og_mode_changed = 0;
    og_10bit_mode = 0;
    og_allow_hfr = 0;

    if (!force_ram && (og_sblob_applied || og_mnav_applied) && !ogate_safe_point())
    {
        og_defer_revert = 1;
        og_auto_return_lv = 1;
        ogate_log("revert: auto-cycling Canon MENU to enter safe point\n");
        ogate_auto_cycle_lv();
        NotifyBox(5000, "OG revert: press Canon MENU or PLAY once");
        return;
    }

    if (og_pbidx_applied)
    {
        unpatch_memory((uintptr_t)OG_PB_SIZEIDX_ADDR);
        unpatch_memory((uintptr_t)OG_PB_COMPATI_OK_ADDR);
        unpatch_memory((uintptr_t)OG_PB_SZIDX2_ADDR);
        og_pbidx_applied = 0;
        snprintf(b, sizeof(b), "revert pbidx now=0x%08X\n",
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_PB_SIZEIDX_ADDR);
        ogate_log(b);
        ok++;
    }

    if (og_enccls_applied)
    {
        unpatch_memory((uintptr_t)OG_ENC_CLASS_ADDR);
        og_enccls_applied = 0;
        snprintf(b, sizeof(b), "revert enccls now=0x%08X\n",
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_ENC_CLASS_ADDR);
        ogate_log(b);
        ok++;
    }
    if (og_imgh_applied)
    {
        unpatch_memory((uintptr_t)OG_IMGH_COL6_ADDR);
        unpatch_memory((uintptr_t)OG_IMGH_COL13_ADDR);
        og_imgh_applied = 0;
        snprintf(b, sizeof(b), "revert imgsize now: 0x%08X 0x%08X\n",
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL6_ADDR,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_IMGH_COL13_ADDR);
        ogate_log(b);
        ok++;
    }

    if (og_slot_applied)
    {
        ogate_unpatch_addrs(og_slot_paddrs, og_slot_np);
        og_slot_np = 0;
        if (og_dafmode_np > 0)
        {
            ogate_unpatch_addrs(og_dafmode_paddrs, og_dafmode_np);
            og_dafmode_np = 0;
        }
        if (og_dafcap_np > 0)
        {
            ogate_unpatch_addrs(og_dafcap_paddrs, og_dafcap_np);
            og_dafcap_np = 0;
        }
        og_slot_applied = 0;
        snprintf(b, sizeof(b), "revert slot13 now=%d dafmode=0x%08X dafcap=0x%08X\n",
                 (int)*(volatile uint32_t *)(uintptr_t)OG_SLOT_ROW13_ADDR,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFMODE_W0_ADDR,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_DAFCAP_MAIN_LIT);
        ogate_log(b);
        ok++;
    }
    if (og_lvl_applied)
    {
        int i;
        for (i = 0; i < (int)OG_ENC_N; i++)
        {
            uint32_t rec = OG_ENC_TBL + (uint32_t)i * OG_ENC_REC;
            unpatch_memory((uintptr_t)(rec + OG_ENC_LEVEL_OFS));
        }
        og_lvl_applied = 0;
        ogate_log("revert enclevel done\n");
        ok++;
    }
    if (og_senwin_applied)
    {
        unpatch_memory((uintptr_t)OG_SENWIN_W1_ADDR);
        unpatch_memory((uintptr_t)OG_SENWIN_W2_ADDR);
        og_senwin_applied = 0;
        snprintf(b, sizeof(b), "revert senwin now: 0x%08X 0x%08X\n",
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W1_ADDR,
                 (unsigned)*(volatile uint32_t *)(uintptr_t)OG_SENWIN_W2_ADDR);
        ogate_log(b);
        ok++;
    }
    if (og_applied)
    {
        unpatch_memory((uintptr_t)OG_INSN_ADDR);
        og_applied = 0;
        ok++;
        snprintf(b, sizeof(b), "revert vsize insn @0x%08X -> reads 0x%08X, vsize(2,6)=%d\n",
                 (unsigned)OG_INSN_ADDR, (unsigned)*(volatile uint32_t *)OG_INSN_ADDR,
                 ogate_vsize(2, 6));
        ogate_log(b);
    }

    if (og_cshd_applied)
    {
        ogate_unpatch_addrs(og_cshd_paddrs, og_cshd_np);
        og_cshd_np = 0;
        og_cshd_applied = 0;
        ogate_log("revert cshd done\n");
        ok++;
    }

    if (og_shditg_applied)
    {
        unpatch_memory((uintptr_t)OG_SHDITG_LIT);
        og_shditg_applied = 0;
        ogate_log("revert shditg done\n");
        ok++;
    }

    if (og_obi_applied)
    {
        unpatch_memory((uintptr_t)OG_OBI_LIT);
        og_obi_applied = 0;
        ogate_log("revert obi done\n");
        ok++;
    }

    if (og_sapio_applied)
    {
        unpatch_memory((uintptr_t)OG_SAPIO1_LIT);
        unpatch_memory((uintptr_t)OG_SAPIO_LIT);
        og_sapio_applied = 0;
        ogate_log("revert sapio done\n");
        ok++;
    }

    if (og_mvraw_applied)
    {
        unpatch_memory((uintptr_t)OG_MVRAW_LIT);
        og_mvraw_applied = 0;
        ogate_log("revert mvraw done\n");
        ok++;
    }

    if (og_sapall_applied)
    {
        ogate_hivshd_bypass_revert();
        ogate_orbit_ram_revert();
        ogate_unpatch_addrs(og_sapall_paddrs, og_sapall_np);
        og_sapall_np = 0;
        og_sapall_applied = 0;
        ogate_log("revert sapall done\n");
        ok++;
    }

    if (og_timing_applied)
    {
        ogate_unpatch_addrs(og_timing_paddrs, og_timing_np);
        og_timing_np = 0;
        og_timing_applied = 0;
        ogate_log("revert timing done\n");
        ok++;
    }

    if (og_encpool_applied)
    {
        ogate_unpatch_addrs(og_encpool_paddrs, og_encpool_np);
        og_encpool_np = 0;
        og_encpool_applied = 0;
        ogate_log("revert encpool done\n");
        ok++;
    }

    if (og_postdev_applied)
    {
        for (i = 0; i < OG_POST_SLOTS_N; i++)
        {
            *(volatile uint32_t *)(uintptr_t)og_post_slots[i] = og_post_stock[i];
            ogate_clean_ram_u32(og_post_slots[i]);
        }
        ogate_lv_win_revert();
        og_postdev_applied = 0;
        ogate_log("revert postdev done\n");
        ok++;
    }

    if (og_canvas_applied)
    {
        ogate_unpatch_addrs(og_canvas_paddrs, og_canvas_np);
        og_canvas_np = 0;
        og_canvas_applied = 0;
        ogate_log("revert canvas done\n");
        ok++;
    }

    if (og_ae_applied)
    {
        ogate_unpatch_addrs(og_ae_paddrs, og_ae_np);
        og_ae_np = 0;
        og_ae_applied = 0;
        ogate_log("revert aegrid done\n");
        ok++;
    }

    if (og_mnav_applied || og_sblob_applied)
    {
        if (force_ram || ogate_safe_point())
        {
            if (og_mnav_applied) ok++;
            if (og_sblob_applied) ok++;
            ogate_finish_deferred_revert();
        }
        else
        {
            og_defer_revert = 1;
            ogate_log("revert mnav/sblob deferred until safe point\n");
        }
    }

    if (og_orcactrl_applied)
    {
        unpatch_memory((uintptr_t)OG_ORCAC_TBB);
        unpatch_memory((uintptr_t)OG_ORCAC_C20);
        unpatch_memory((uintptr_t)OG_ORCAC_C24);
        unpatch_memory((uintptr_t)OG_ORCAC_C28);
        unpatch_memory((uintptr_t)OG_ORCAC_C2C);
        unpatch_memory((uintptr_t)OG_MOVREC1_H);
        unpatch_memory((uintptr_t)OG_MOVREC2_LO);
        unpatch_memory((uintptr_t)OG_MOVREC2_HI);
        og_orcactrl_applied = 0;
        ogate_log("revert orcactrl done\n");
        ok++;
    }

    if (og_orcap_applied)
    {
        unpatch_memory((uintptr_t)OG_ORCAP_H);
        og_orcap_applied = 0;
        ogate_log("revert orcaparam done\n");
        ok++;
    }

    if (og_devpath_applied)
    {
        unpatch_memory((uintptr_t)OG_DEVPATH_LIT0);
        unpatch_memory((uintptr_t)OG_DEVPATH_LIT1);
        unpatch_memory((uintptr_t)OG_DEVPATH_LIT2);
        unpatch_memory((uintptr_t)OG_DEVPATH_LIT3);
        og_devpath_applied = 0;
        ogate_log("revert devpath done\n");
        ok++;
    }

    if (og_scaler_applied)
    {
        unpatch_memory((uintptr_t)OG_DEV_LIT);
        unpatch_memory((uintptr_t)OG_MD_LIT);
        og_scaler_applied = 0;
        og_scaler_inh_patched = 0;
        ogate_log("revert scaler done\n");
        ok++;
    }

    if (og_enclive_applied)
    {
        int j;
        for (j = 0; j < og_enclive_n; j++)
        {
            *(volatile uint32_t *)(uintptr_t)og_enclive_addr[j] = og_enclive_old[j];
            ogate_clean_ram_u32(og_enclive_addr[j]);
        }
        og_enclive_n = 0;
        og_enclive_applied = 0;
        ogate_log("revert live enc done\n");
        ok++;
    }

    if (og_live_applied)
    {
        int j;
        for (j = 0; j < og_live_n; j++)
        {
            *(volatile uint32_t *)(uintptr_t)og_live_addr[j] = og_live_old[j];
            ogate_clean_ram_u32(og_live_addr[j]);
        }
        og_live_n = 0;
        og_live_applied = 0;
        ogate_log("revert live window done\n");
        ok++;
    }

    if (og_encsz_applied)
    {
        unpatch_memory((uintptr_t)OG_ENCSZ_TBB);
        unpatch_memory((uintptr_t)OG_ENCSZ_S2);
        unpatch_memory((uintptr_t)OG_ENCSZ_S4);
        unpatch_memory((uintptr_t)OG_ENCSZ_S5);
        unpatch_memory((uintptr_t)OG_ENCSZ_S6);
        og_encsz_applied = 0;
        ogate_log("revert encsize2 done\n");
        ok++;
    }

    if (og_tbl_applied)
    {
        ogate_unpatch_addrs(og_tbl_paddrs, og_tbl_np);
        og_tbl_np = 0;
        og_tbl_applied = 0;
        ok++;
        for (i = 0; i < OG_TBL_COUNT; i++)
        {
            uint32_t rec = OG_TBL_BASE + (uint32_t)(OG_TBL_FIRST + i) * OG_TBL_STRIDE;
            snprintf(b, sizeof(b), "revert rec[%d] height now %d\n", OG_TBL_FIRST + i,
                     (int)*(volatile uint32_t *)(rec + 4));
            ogate_log(b);
        }
    }

    og_applied_th = 0;
    snprintf(ogate_msg, sizeof(ogate_msg), "reverted");
    if (og_defer_revert)
        NotifyBox(4000, "OG reverted (%d grp, RAM deferred)", ok);
    else
        NotifyBox(4000, "OG reverted (%d group(s))", ok);
}

static void ogate_revert(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    ogate_revert_impl(0);
}

static MENU_UPDATE_FUNC(ogate_upd)
{
    MENU_SET_VALUE("%s", ogate_msg);
}

static MENU_UPDATE_FUNC(ogate_status_upd)
{
    int n = (og_pbidx_applied ? 1 : 0) + (og_enccls_applied ? 1 : 0) +
            (og_imgh_applied ? 1 : 0) + (og_tbl_applied ? 1 : 0) +
            (og_scaler_applied ? 1 : 0) + (og_encsz_applied ? 1 : 0);
    if (og_apply_pending)
        MENU_SET_VALUE("PENDING -> press MENU");
    else if (og_defer_revert)
        MENU_SET_VALUE("REVERT -> press MENU");
    else if (og_encsz_applied && (og_scaler_applied || og_postdev_applied))
        MENU_SET_VALUE("ON (%dx%d%s)", 3840, og_th, og_lvl_applied ? " L6.1" : "");
    else if (n > 0)
        MENU_SET_VALUE("PARTIAL (%d/6)", n);
    else
        MENU_SET_VALUE("OFF");
}

static const int og_video_ar_heights[5] = { 2560, 2024, 1920, 1608, 1424 };
static const char * const og_video_ar_names[5] = {
    "3:2 OpenGate (2560)",
    "1.90:1 DCI (2024)",
    "2.00:1 Univis (1920)",
    "2.39:1 Scope (1608)",
    "2.70:1 XPan (1424)",
};

static void ogate_enable_all(void *priv, int delta);

static void ogate_apply_preset(int idx)
{
    if (idx < 0 || idx > 4) idx = 0;
    og_video_ar = idx;
    og_th = og_video_ar_heights[idx];
    if (og_encsz_applied || og_orcactrl_applied || og_scaler_applied ||
        og_tbl_applied || og_orcap_applied || og_devpath_applied || og_postdev_applied ||
        og_encpool_applied)
    {
        if (og_applied_th != og_th)
        {
            ogate_revert(0, 0);
            if (og_defer_revert) return;
        }
    }
    ogate_enable_all(0, 0);
    og_applied_th = og_th;
}

static void ogate_video_ar_select(void *priv, int delta)
{
    int idx = og_video_ar;
    (void)priv;
    idx = (idx + (delta < 0 ? 4 : 1)) % 5;
    og_video_ar = idx;
    og_th = og_video_ar_heights[idx];
    NotifyBox(2500, "Video Aspect: %s", og_video_ar_names[idx]);
}

static void ogate_apply_xpan_video(void *priv, int delta)
{
    (void)priv; (void)delta;
    ogate_apply_preset(4);
}

static void ogate_apply_scope_video(void *priv, int delta)
{
    (void)priv; (void)delta;
    ogate_apply_preset(3);
}

static void ogate_apply_univis_video(void *priv, int delta)
{
    (void)priv; (void)delta;
    ogate_apply_preset(2);
}

static void ogate_apply_dci_video(void *priv, int delta)
{
    (void)priv; (void)delta;
    ogate_apply_preset(1);
}

static void ogate_apply_og32_video(void *priv, int delta)
{
    (void)priv; (void)delta;
    og_10bit_mode = 0;
    og_allow_hfr = 0;
    ogate_log("preset: Open Gate 8-bit (24/25/30p)\n");
    ogate_apply_preset(0);
}

static void ogate_apply_og32_10bit(void *priv, int delta)
{
    (void)priv; (void)delta;
    og_10bit_mode = 1;
    og_allow_hfr = 0;
    if (og_lvl < 61) og_lvl = 61;
    ogate_log("preset: Open Gate 10-bit (C-Log3/PQ, Case 1 R4 + R3 untouched)\n");
    ogate_apply_preset(0);
}

static void ogate_apply_og32_hfr(void *priv, int delta)
{
    (void)priv; (void)delta;
    og_10bit_mode = 0;
    og_allow_hfr = 1;
    if (og_lvl < 61) og_lvl = 61;
    ogate_log("preset: Open Gate 50/60p (exp, fps guard <= 60)\n");
    ogate_apply_preset(0);
}

/* 1-click enable: applies the verified Open Gate / Video Aspect groups,
 * then logs full verification to ML/LOGS/OGATE.LOG. */
static void ogate_enable_all(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    /* Mutual exclusion with xpan_mmu: prevents overflowing the 24-page MMU L2 budget. */
    if (*(volatile uint32_t *)(uintptr_t)0xE1F8E11Cu != 316u)
    {
        og_apply_pending = 0;
        ogate_log("enable-all: refused - xpan_mmu is active\n");
        NotifyBox(4000, "OG: turn Native Aspect (XPan) OFF first");
        return;
    }
    /* Mutual exclusion with MLV RAW video (raw_lv_request holds LiveView RAW DMA + RAM). */
    {
        extern int raw_lv_is_enabled(void);
        if (raw_lv_is_enabled())
        {
            og_apply_pending = 0;
            ogate_log("enable-all: refused - RAW video (mlv_lite) is active\n");
            NotifyBox(4000, "OG: turn RAW video OFF first");
            return;
        }
    }
    /* Open Gate 4120-row sensor patch requires full 4K readout, not Standby: Low res. (row=16 slot=9).
     * Best-effort: try turning 0x800000D8 OFF via prop_write_int() when property writes are enabled,
     * wait up to 400 ms for Canon to accept; if it stays ON, refuse safely as before. */
    if (video_mode_standby_low_res)
    {
        extern int prop_write_available(void);
        extern int prop_write_int(unsigned property, int value);
        if (prop_write_available() && prop_write_int(0x800000D8u, 0))
        {
            int w;
            for (w = 0; w < 8 && video_mode_standby_low_res; w++)
                msleep(50);
            ogate_log(video_mode_standby_low_res
                      ? "enable-all: auto-off Standby Low res -> IGNORED\n"
                      : "enable-all: auto-off Standby Low res -> ACCEPTED\n");
        }
    }
    if (video_mode_standby_low_res)
    {
        og_apply_pending = 0;
        ogate_log("enable-all: refused - Canon Standby: Low res. is ON\n");
        NotifyBox(4500, "OG: set Canon Standby Low res -> OFF");
        return;
    }
    if ((og_encsz_applied || og_orcactrl_applied || og_scaler_applied ||
         og_tbl_applied || og_devpath_applied || og_postdev_applied || og_encpool_applied) &&
        og_applied_th != 0 && og_applied_th != og_th)
    {
        ogate_revert(0, 0);
        if (og_defer_revert) return;
    }
    if (og_th > 2160)
    {
        if (RECORDING)
        {
            og_apply_pending = 0;
            ogate_log("enable-all: refused while RECORDING\n");
            NotifyBox(3000, "OG: Stop recording first");
            return;
        }
        if (!ogate_safe_point())
        {
            og_apply_pending = 1;
            og_auto_return_lv = 1;
            ogate_log("enable-all: auto-cycling Canon MENU to enter safe point\n");
            NotifyBox(2500, "Open Gate: switching sensor...");
            ogate_auto_cycle_lv();
            return;
        }
    }
    og_apply_pending = 0;
    ogate_log("enable-all: start\n");
    if (!og_pbidx_applied)  ogate_sizeindex_apply(0, 0);
    if (!og_enccls_applied) ogate_encsize_apply(0, 0);
    if (og_th >= 2160 && !og_scaler_applied) ogate_scaler_apply(0, 0);
    if (!og_encsz_applied)  ogate_encsize2_apply(0, 0);
    if (!og_live_applied)   ogate_live_apply(0, 0);
    if (!og_orcap_applied)  ogate_orcaparam_apply(0, 0);
    if (!og_devpath_applied) ogate_devpath_apply(0, 0);
    if (!og_orcactrl_applied) ogate_orcactrl_apply(0, 0);
    if (!og_enclive_applied) ogate_encsize_live_apply(0, 0);
    if (og_scaler_applied || og_encsz_applied) og_live_armed = 1;
    if (!og_tbl_applied)    ogate_table_apply(0, 0);
    if (!og_postdev_applied) ogate_postdev_apply(0, 0);
    if (og_th > 2160 && !og_encpool_applied) ogate_encpool_apply(0, 0);
    if (og_th > 2160 && !og_canvas_applied)  ogate_canvas_apply(0, 0);
    if (og_lvl >= 51 && !og_lvl_applied && !og_encpool_applied) ogate_enclevel_apply(0, 0);
    if (og_th > 2160 && og_slot_mode == 2 && !og_sblob_applied)
        ogate_sensor_blob_apply(0, 0);
    if (og_th > 2160 && og_slot_mode != 2 && !og_slot_applied)
        ogate_slot0_apply(0, 0);
    og_applied_th = og_th;
    ogate_arm_mode_snapshot();
    ogate_verify(0, 0);
    if (og_th > 2160)
    {
        if ((og_sblob_applied || og_slot_applied) && og_imgh_applied &&
            og_scaler_applied && og_devpath_applied && og_postdev_applied &&
            og_encpool_applied)
            NotifyBox(4000, "Open Gate 3:2 ON: 3840x%d", og_th);
        else if (!og_sblob_pending && !og_slot_pending)
            NotifyBox(3500, "Open Gate partial - check OGATE.LOG");
    }
    else
    {
        if (og_pbidx_applied && og_enccls_applied && og_postdev_applied && og_encsz_applied)
            NotifyBox(3500, "Video Aspect ON: 3840x%d", og_th);
        else
            NotifyBox(3500, "Video Aspect partial - check OGATE.LOG");
    }
}

/* 1-click fallback if REC hits Err70 / H.264 MaxFS limit: bump level to 6.1.
 * Frees the 7-slot 0xE1F80BAC table first if needed to stay under MAX_PATCHES. */
static void ogate_level61_quick(void *priv, int delta)
{
    (void)priv;
    (void)delta;
    if (og_tbl_applied && num_patches + 15 > MAX_PATCHES)
    {
        ogate_unpatch_addrs(og_tbl_paddrs, og_tbl_np);
        og_tbl_np = 0;
        og_tbl_applied = 0;
        ogate_log("level61: freed table slot to fit MAX_PATCHES\n");
    }
    if (og_lvl < 61) og_lvl = 61;
    ogate_enclevel_apply(0, 0);
    ogate_verify(0, 0);
}

static struct menu_entry ogate_top_menu[] = {
    {
        .name   = "Open Gate",
        .select = menu_open_submenu,
        .update = ogate_status_upd,
        .help   = "4K 3:2 Open Gate (3840x2560) + Live View 3:2 + Playback.",
        .children = (struct menu_entry[]) {
            {
                .name   = "Enable Open Gate (8/10-bit 24-30p)",
                .select = ogate_apply_og32_video,
                .update = ogate_status_upd,
                .help   = "1-click 3840x2560 8-bit H.264 & 10-bit 4:2:2 HEVC (C-Log3/PQ).",
            },
            {
                .name   = "Enable Open Gate 50/60p (exp)",
                .select = ogate_apply_og32_hfr,
                .help   = "3840x2560 50/60p: col6->slot3 (10.84ms) + H264/HEVC L6.1.",
            },
            {
                .name   = "Disable / Revert all",
                .select = ogate_revert,
                .help   = "Undo all Open Gate patches cleanly without rebooting.",
            },
            {
                .name    = "Live View 3:2 full",
                .priv    = &og_lvfull,
                .min     = 0,
                .max     = 1,
                .choices = CHOICES("OFF (16:9)", "ON (3:2 full)"),
                .help    = "Expand LCD/EVF window to full 3:2 when Open Gate is ON.",
            },
            {
                .name   = "Widescreen presets",
                .select = menu_open_submenu,
                .help   = "Other 3840-wide cinema aspect ratios.",
                .children = (struct menu_entry[]) {
                    {
                        .name   = "DCI Cinema 1.90:1 (2024)",
                        .select = ogate_apply_dci_video,
                        .help   = "1-click 3840x2024 (1.90:1 DCI cinema video).",
                    },
                    {
                        .name   = "Univisium 2.00:1 (1920)",
                        .select = ogate_apply_univis_video,
                        .help   = "1-click 3840x1920 (2:1 Univisium video).",
                    },
                    {
                        .name   = "CinemaScope 2.39:1 (1608)",
                        .select = ogate_apply_scope_video,
                        .help   = "1-click 3840x1608 (2.39:1 CinemaScope video).",
                    },
                    {
                        .name   = "XPan Video 2.70:1 (1424)",
                        .select = ogate_apply_xpan_video,
                        .help   = "1-click 3840x1424 (65:24 XPan cinema video).",
                    },
                    MENU_EOL,
                },
            },
            {
                .name   = "Verify status (log)",
                .select = ogate_verify,
                .help   = "Write current Open Gate patch status to ML/LOGS/OGATE.LOG.",
            },
            MENU_EOL,
        },
    },
};

static unsigned int ogate_init(void)
{
    /* ZERO task_create() in MODULE_INIT. */
    menu_add("Movie", ogate_top_menu, COUNT(ogate_top_menu));
    {
        uint32_t sz = 0;
        if (FIO_GetFileSize("ML/SETTINGS/OGATE.RUN", &sz) == 0)
        {
            ogate_apply(0, 0);
            ogate_report(0, 0);
            ogate_table_apply(0, 0);
            ogate_table_report(0, 0);
            ogate_revert(0, 0);
            ogate_table_report(0, 0);
        }
        /* Separate hook: exercises the Canon aspect API. Kept apart from
         * OGATE.RUN so a regression in it cannot mask the patch tests. */
        /* CI: exercise the single-record path (the array-compaction bug lived here) */
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_PBIDX.RUN", &sz) == 0)
        {
            ogate_sizeindex_apply(0, 0);
            ogate_revert(0, 0);
        }
        /* Integration: apply every verified Open Gate group together (M0 + M5 + size
         * table + vsize), then revert. Proves the patches coexist on different pages
         * before any hardware attempt. */
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ALL.RUN", &sz) == 0)
        {
            ogate_log("all: begin\n");
            ogate_sizeindex_apply(0, 0);   /* M0: MVP_GetMovieSize 3840 x any */
            ogate_encsize_apply(0, 0);     /* M5: encoder size class */
            ogate_imgsize_apply(0, 0);     /* R1: OutImageSize 3496 -> 4120 */
            ogate_senwin_apply(0, 0);      /* R149: sensor window 3368 -> 4000 rows */
            ogate_table_apply(0, 0);       /* size table heights -> ogate.th */
            ogate_apply(0, 0);             /* vsize experiment */
            ogate_report(0, 0);
            ogate_table_report(0, 0);
            ogate_revert(0, 0);
            ogate_log("all: end\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_SBLOB.RUN", &sz) == 0)
        {
            ogate_sensor_blob_apply(0, 0);
            ogate_verify(0, 0);
            ogate_revert(0, 0);
            ogate_verify(0, 0);
            ogate_log("sblob-run: done\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ORCAP.RUN", &sz) == 0)
        {
            ogate_orcaparam_apply(0, 0);
            ogate_log("orcap-run: applied\n");
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCLIVE.RUN", &sz) == 0)
        {
            ogate_encsize_live_apply(0, 0);
            ogate_revert(0, 0);
            ogate_log("enclive-run: done\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCSZ.RUN", &sz) == 0)
        {
            ogate_encsize2_apply(0, 0);
            ogate_log("encsz-run: applied\n");
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_LEVEL.RUN", &sz) == 0)
        {
            ogate_enclevel_apply(0, 0);
            ogate_log("level-run: applied, now reverting for CI\n");
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_APPLY.RUN", &sz) == 0)
        {
            ogate_log("apply-run: begin (atomic R6-style apply)\n");
            ogate_enable_all(0, 0);
            ogate_log("apply-run: end - switch to Movie 4K and press REC\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_SLOT0.RUN", &sz) == 0)
        {
            ogate_log("slot0-run: start\n");
            og_th = 2560;
            ogate_slot0_apply(0, 0);
            ogate_verify(0, 0);
            ogate_revert(0, 0);
            ogate_verify(0, 0);
            ogate_log("slot0-run: done\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_DOT2.RUN", &sz) == 0)
        {
            ogate_log("dot2-run: start\n");
            og_th = 2560;
            og_inh = 0;
            ogate_enable_all(0, 0);
            ogate_revert(0, 0);
            ogate_verify(0, 0);
            ogate_log("dot2-run: done\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_VERIFY.RUN", &sz) == 0)
        {
            /* Self-check: apply all five groups, verify they read back as
             * PATCHED, revert, verify they read back as stock again. */
            ogate_log("verify-run: apply all\n");
            ogate_sizeindex_apply(0, 0);
            ogate_encsize_apply(0, 0);
            ogate_imgsize_apply(0, 0);
            ogate_senwin_apply(0, 0);
            ogate_table_apply(0, 0);
            ogate_verify(0, 0);
            ogate_log("verify-run: revert all\n");
            ogate_revert(0, 0);
            ogate_verify(0, 0);
            ogate_log("verify-run: done\n");
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_SENWIN.RUN", &sz) == 0)
        {
            ogate_senwin_apply(0, 0);
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_IMGSZ.RUN", &sz) == 0)
        {
            ogate_imgsize_apply(0, 0);
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ENCCLS.RUN", &sz) == 0)
        {
            ogate_encsize_apply(0, 0);
            ogate_revert(0, 0);
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ONEREC.RUN", &sz) == 0)
        {
            og_rec = 8;
            ogate_table_apply(0, 0);
            ogate_table_report(0, 0);
            ogate_revert(0, 0);
            og_rec = -1;
        }
        if (FIO_GetFileSize("ML/SETTINGS/OGATE_ASPECT.RUN", &sz) == 0)
        {
            ogate_log("aspect-test: start\n");
            ogate_aspect_test(0, 0);
            ogate_log("aspect-test: done\n");
        }
    }
    return 0;
}

static unsigned int ogate_deinit(void)
{
    /* Never yank 64 ROM/RAM patches out from under an active recording or live
     * Movie sensor stream on power-off (causes crash on shutdown; power-off resets RAM/MMU). */
    if (RECORDING || (is_movie_mode() && lv)) return 0;
    if (og_applied || og_tbl_applied || og_pbidx_applied || og_enccls_applied ||
        og_imgh_applied || og_senwin_applied || og_lvl_applied || og_scaler_applied ||
        og_encsz_applied || og_live_applied || og_enclive_applied || og_orcap_applied ||
        og_devpath_applied || og_orcactrl_applied || og_sblob_applied || og_ae_applied ||
        og_postdev_applied || og_encpool_applied || og_canvas_applied ||
        og_timing_applied || og_sapall_applied || og_mvraw_applied ||
        og_sapio_applied || og_obi_applied || og_shditg_applied || og_cshd_applied || og_mnav_applied ||
        og_live_armed || og_sblob_pending || og_slot_pending || og_slot_applied ||
        og_apply_pending || og_defer_revert)
    {
        ogate_revert_impl(1);
    }
    return 0;
}

MODULE_PROPHANDLERS_START()
    MODULE_PROPHANDLER(PROP_VIDEO_MODE)
MODULE_PROPHANDLERS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SECONDS_CLOCK, ogate_repatch_cbr, 0)
    MODULE_CBR(CBR_KEYPRESS_RAW,  ogate_keypress_cbr, 0)
MODULE_CBRS_END()

MODULE_INFO_START()
    MODULE_INIT(ogate_init)
    MODULE_DEINIT(ogate_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(og_value)
    MODULE_CONFIG(og_th)
    MODULE_CONFIG(og_lvl)
    MODULE_CONFIG(og_rec)
    MODULE_CONFIG(og_inh)
    MODULE_CONFIG(og_video_ar)
    MODULE_CONFIG(og_aspect)
    MODULE_CONFIG(og_lvfull)
    MODULE_CONFIG(og_slot_mode)
MODULE_CONFIGS_END()
