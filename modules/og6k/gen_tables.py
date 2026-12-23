#!/usr/bin/env python3
"""Generate og6k_tables.h from a Canon EOS R8 1.5.0 ROM dump.

    python3 gen_tables.py ROM1.BIN > og6k_tables.h

Every edit made by the og6k module is one line in the generated file:
address (or offset in a copied record), stock word, new word. This script is
the only place that knows where the new words come from. It stops if a stock
word or a stock record does not match the ROM, or if one of the geometry rules
does not reproduce Canon's own records first.
"""
import struct
import sys

BASE = 0xE0000000
ROM = open(sys.argv[1], "rb").read()

# ---------------------------------------------------------------- geometry
SIZES = ((3840, 2160), (4608, 2176), (5952, 2176))      # recorded pictures, menu order
IN_W, IN_H = 6000, 3374      # stock 16:9 4K readout after OB crop
DEV_W, DEV_H = IN_W, IN_H    # develop output: 1:1, no scaling; PostDevelop crops
E00_STRIDE = 15360           # CVrmCalc 0xE05E7620: 6000 wide, 10-bit 4:2:2, type 0
E00_ROWS = 3392              # DEV_H rounded up to 32, as Canon does (3084 -> 3104)
E00_SIZE = 0x031B0000        # E00_STRIDE * E00_ROWS
E01_REGION = 0x02640000      # Canon's three 4K YUV slots
MIB = 1 << 20


def rd(a):
    return struct.unpack_from("<I", ROM, a - BASE)[0]


def need(cond, msg):
    if not cond:
        sys.exit("gen_tables: " + msg)


# ---------------------------------------------------------- Thumb-2 helpers
def modimm(v):
    """12-bit modified immediate as (i, hw2 bits)."""
    if v < 256:
        return 0, v
    for rot in range(8, 32):
        x = ((v << rot) | (v >> (32 - rot))) & 0xFFFFFFFF
        if 0x80 <= x < 0x100:
            imm = (rot << 7) | (x & 0x7F)
            return imm >> 11, ((imm >> 8 & 7) << 12) | (imm & 0xFF)
    sys.exit("gen_tables: 0x%X is not a modified immediate" % v)


def movw_t(rd_, v):
    """mov.w rd, #v as (hw1, hw2)."""
    i, lo = modimm(v)
    return 0xF04F | (i << 10), lo | (rd_ << 8)


def cmpw_t(rn, v):
    i, lo = modimm(v)
    return 0xF1B0 | rn | (i << 10), lo | 0x0F00


# ---------------------------------------------------------------- ROM words
rom = {}


def word(a, stock, new, why):
    need(rd(a) == stock, "0x%08X is 0x%08X, expected 0x%08X (%s)" % (a, rd(a), stock, why))
    need(a not in rom, "0x%08X listed twice" % a)
    rom[a] = [stock, new, why]


def code(a, old, new, why):
    """Replace the halfwords `old` at address a (2-aligned) by `new`."""
    for k, (o, n) in enumerate(zip(old, new)):
        p = a + 2 * k
        got = struct.unpack_from("<H", ROM, p - BASE)[0]
        need(got == o, "0x%08X is 0x%04X, expected 0x%04X (%s)" % (p, got, o, why))
        if o == n:
            continue
        al, sh = p & ~3, (p & 2) * 8
        if al not in rom:
            rom[al] = [rd(al), rd(al), why]
        rom[al][1] = (rom[al][1] & ~(0xFFFF << sh)) | (n << sh)


NOP = 0xBF00


def al(v, n):
    return (v + n - 1) // n * n


def e01(w, h):
    """Stride and size of a YUV slot: CVrmCalc type 4, 10-bit 4:2:2, 1.5 bytes per pixel."""
    stride = al(w * 3 // 2, 1024)
    return stride, stride * h


def recorder_words(W, H):
    """ROM words for the encoder, writer and player. Memory is sized for the widest picture."""
    MAX_W, MAX_H = SIZES[-1]
    E01_SIZE = e01(MAX_W, MAX_H)[1]
    # Playback: accept the clip. Without the second pair Canon asserts in
    # MovPlayer.c line 0x1483 as soon as a 5952-wide clip is opened.
    code(0xE0B195CC, (0xD003,), (0xD203,), "MVP_GetMovieSize: width >= 3840")
    code(0xE0B195DE, (0xD107,), (NOP,), "MVP_GetMovieSize: any height")
    code(0xE0B15C9A, (0xD006,), (0xE006,), "mvpCheckCompatiTable: always OK")
    code(0xE0B19E58, (0xF5B0, 0x5FF0), cmpw_t(0, W), "MVP_GetMovieSizeIndex: 7680 -> W")
    code(0xE0B19E5C, (0xD013,), (0xD02B,), "MVP_GetMovieSizeIndex: W -> UHD case")
    code(0xE0B19EB8, (0xD007,), (0xE007,), "MVP_GetMovieSizeIndex: any height")

    # MP4 writer and sender width lists: 7680 becomes W.
    code(0xE06CAC88, (0xF5B0, 0x5FF0), cmpw_t(0, W), "FcsMaker width list")
    code(0xE06B4846, (0xF5B0, 0x5FF0), cmpw_t(0, W), "MP4 sender width list")

    # Encoder size class (EncDrvWrapperH26X): W x any height is "UHD", index 3.
    code(0xE05ADA70, (0xD024,), (0xD224,), "encoder size class: width >= 3840")
    code(0xE05ADABE, (0xD10E,), (NOP,), "encoder size class: any height")

    # EncDrvWrapper size getter: index 5 gets its own W x H body.
    word(0xE05CF0AC, 0x10230D23, 0x0D230D23, "EncDrvWrapper size: tbb")


    def pair_body(a, stock, why):
        """movw r0,#W ; str r0,[r1] ; movw r0,#H ; str r0,[r2] ; pop {r4,r5,r6,pc}"""
        def movw(v):
            return [0xF240 | (v >> 12) | ((v >> 11 & 1) << 10),
                    ((v >> 8 & 7) << 12) | (v & 0xFF)]
        code(a, stock, movw(W) + [0x6008] + movw(H) + [0x6010, 0xBD70], why)


    pair_body(0xE05CF0C4, (0xF44F, 0x5080, 0xE001, 0xF44F, 0x6070, 0x6008, 0x6014),
              "EncDrvWrapper size: W x H")

    # OrcaDS size getter (OrcaCtrlUtil), same idea; the 1080p/8K cases stay intact.
    word(0xE09D1C08, 0x17241224, 0x17240F24, "OrcaCtrlUtil size: tbb")
    pair_body(0xE09D1C22, (0xF44F, 0x5080, 0xE001, 0xF44F, 0x6070, 0x6008, 0x6013),
              "OrcaCtrlUtil size: W x H")

    # OrcaParam and MovieRecorder: the UHD case.
    code(0xE017E888, (0xF44F, 0x6107), movw_t(1, H), "OrcaParam height")
    code(0xE017E8B4, (0xF44F, 0x6270), movw_t(2, W), "OrcaParam width")
    code(0xE07BCDE0, (0xF44F, 0x6207), movw_t(2, H), "MovieRecorder #1 height")
    code(0xE07BCE14, (0xF44F, 0x6370), movw_t(3, W), "MovieRecorder #1 width")
    code(0xE07BD136, (0xF44F, 0x6207), movw_t(2, H), "MovieRecorder #2 height")
    code(0xE07BD16A, (0xF44F, 0x6370), movw_t(3, W), "MovieRecorder #2 width")

    # 3840x2160 records of the movie size table.
    for r in range(7, 14):
        a = 0xE1F80BAC + 20 * r
        word(a, 3840, W, "size table [%d] width" % r)
        word(a + 4, 2160, H, "size table [%d] height" % r)

    # CodecMgr image ring: size, 7 -> 5 pictures (as ogate at 24-30p), pools.
    RING = 5
    code(0xE0902C7E, (0xF44F, 0x082A), movw_t(8, 10 * 0x220000), "M2 CME pool")
    code(0xE0902D1E, (0x1A16,), (0x2116,), "ring: UHD uses the 8K slot")
    code(0xE0902D5E, (0xF44F, 0x5600), movw_t(6, W), "ring width")
    code(0xE0902D62, (0xF44F, 0x5787), movw_t(7, H), "ring height")
    code(0xE0902D7C, (0x2107,), (0x2100 | RING,), "ring depth (CodecMgr)")
    code(0xE053BBB4, (0x2107,), (0x2100 | RING,), "ring depth (MovRecState)")
    word(0xE09030D4, 0x05940000, RING * E01_SIZE, "M1 image pool")
    word(0xE09030D8, 0x00015180, 0x00019000, "M4 pool")
    # M1..M4 = 122.6 MiB: use Canon's 166 MiB variant of heap 5.
    word(0xE0770BCC, 0xFDDDF7FE, 0xFE7AF7FE, "heap 5: 166 MiB layout")

    # Encoder work buffers. Minimum sizes are what Canon checks in VCodecEnc.c
    # (0xE087A8BC, asserts 0x511/0x518/0x51F) for 10-bit 4:2:2.
    b1 = 2 * al(al(MAX_W * 2 + 7, 8) // 8 + MAX_W, 1024) * al(MAX_H, 64)
    b2 = 2 * al(MAX_W, 1024) * al(MAX_H, 64)
    b3 = 2 * al(MAX_W // 4, 1024) * al(MAX_H, 64)
    need((b1, b2, b3) == (0x2200000, 0x1980000, 0x880000), "B1..B3 changed")
    need(b2 // 2 >= b3, "B3 = B2/2 too small")
    code(0xE05AC2FE, (0xF04F, 0x70AA), movw_t(0, b1), "B1")
    code(0xE05AC304, (0xF04F, 0x7088), movw_t(0, b2), "B2")
    code(0xE05AC30C, (0x1080,), (0x1040,), "B3 = B2 / 2")
    stock_b = 0x1540000 + 0x1100000 + 0x440000
    extra = al(b1 + b2 + b2 // 2 - stock_b, MIB)
    word(0xE05AC4A0, 0x1B5BC8C0, 0x1B5BC8C0 - extra, "stream pool pays for B1..B3")
    word(0xE05AC4C0, 0x08677D40, 0x08677D40 - extra, "stream pool (second layout)")

    # HEVC 10-bit UHD rows, 24/25/30p: level 6.1, bit rate for 1.56 x the pixels.
    for i in range(106):
        a = 0xE222A00C + 48 * i
        size, fps, gop, light, chroma, prof, bits = struct.unpack_from("<7I", ROM, a - BASE)
        if size != 5 or bits != 10 or fps > 30000 or rd(a + 0x20) > 60:
            continue
        word(a + 0x20, rd(a + 0x20), 61, "HEVC row %d level" % i)
        if gop == 3:
            k = rd(a + 0x28)
            word(a + 0x28, k, k * 24 // 17, "HEVC row %d kbit/s" % i)

    heap5 = RING * E01_SIZE + 10 * 0x220000 + 0x5A0000 + 0x19000
    need(heap5 < 0x0A614000, "heap 5 overflow")


# Literals that select the copied tables; the new value is filled in at run time.
LIT = [
    (0xE021370C, 0xE22C3E80, "DEV", 0),
    (0xE02138A8, 0xE22D9D50, "MD", 0x20),
    (0xE074D6D8, 0xE1042D58, "PATH", 0),
    (0xE074DAD4, 0xE1042D58, "PATH", 0),
    (0xE0173154, 0xE104B228, "PATH", 0),
    (0xE01733A8, 0xE104B228, "PATH", 0),
]
LIT.sort()
for a, s, _, _ in LIT:
    need(rd(a) == s, "literal 0x%08X" % a)
need(ROM[0xE1042D58 - BASE:][:85 * 0x190] == ROM[0xE104B228 - BASE:][:85 * 0x190],
     "the two DevPath tables differ")


# ------------------------------------------------------------ develop rules
def scale(n_in, n_out):
    """Shared resampler fields: excess, step int part, 2*excess, 2^27/out."""
    k = n_in // n_out
    ex = n_in - k * n_out
    return n_in - n_out, k, 2 * ex, ((1 << 27) + n_out // 2) // n_out


def split(n_in, left, n_out, bias):
    """Output length of the first pipe and start phase of the second one."""
    ob0 = ((2 * left + bias) * n_out + n_in) // (2 * n_in)
    q, r = divmod((2 * ob0 + 1) * n_in - (2 * left + 1) * n_out, 2 * n_out)
    return ob0, q, r


def dev_v(b0, b1, out):
    ih = b0 + b1
    a, b = b0 // 8 + 4, (b1 + 36) // 8
    c, d = (a + 4) // 2, (b + 4) // 2
    l3 = ih // 256
    ob0, q, r = split(ih, b0, out, -1)
    ex, k, ex2, inv = scale(ih, out)
    neg = lambda v: -v & 0xFFFFFFFF
    t = {0x4C: b0, 0x50: b1, 0xBC: neg(1502 * a + 22), 0xC4: neg(1502 * b + 22),
         0xF8: neg(752 * c + 20), 0x100: neg(752 * d + 20),
         0x170: b0 + 23, 0x178: b1 + 23, 0x198: b0 + 23, 0x1A0: b1 + 23,
         0x1C8: b0 + 22, 0x1D8: b1 + 24, 0x1E8: b0 + 21, 0x1F0: b1 + 21,
         0x208: b0 + 21, 0x210: b1 + 21, 0x238: b0 + 21, 0x248: b1 + 21,
         0x2D0: a * 8 + 7, 0x2D8: b * 8 + 7, 0x300: b0 + 35, 0x310: b1 + 51,
         0x3BC: c * 2 + 1, 0x3C4: d * 2 + 1, 0x3EC: a + 4, 0x3FC: b + 8,
         0x4B8: c + 8, 0x4C8: d + 8, 0x4D0: (c - 8) & ~15, 0x4E0: c - 8,
         0x4F0: out, 0x4F4: ih, 0x500: out - ob0, 0x52C: ex, 0x534: 3 + q,
         0x538: r, 0x54C: k, 0x550: ex2, 0x554: inv, 0x560: out, 0x564: ih}
    for o in (0x134, 0x13C, 0x140):
        t[o] = neg(48 * (l3 + 1))
    for o in (0x150, 0x158, 0x468, 0x470):
        t[o] = l3
    for o in (0x488, 0x490):
        t[o] = b0 // 128 * 16 - 1
    for lo, hi, x, y in ((0xD8, 0xE0, a, b), (0x114, 0x11C, c, d), (0x258, 0x260, a, b),
                         (0x290, 0x298, a, b), (0x2B0, 0x2B8, a, b), (0x32C, 0x334, a, b),
                         (0x35C, 0x36C, a, b), (0x37C, 0x384, c, d), (0x39C, 0x3A4, c, d),
                         (0x418, 0x420, c, d), (0x448, 0x458, c, d)):
        t[lo], t[hi] = x, y
    return t, ob0


def dev_h(out):
    """Horizontal output width. Checked below against five of Canon's records."""
    ob0 = 4 * int((2 * 3008 + 1) * out / (2 * IN_W) / 4 + 0.5)
    q, r = divmod((2 * ob0 + 1) * IN_W - (2 * 3008 + 1) * out, 2 * out)
    k = IN_W // out
    ex = IN_W - k * out
    return ob0, q, r, k, ex, ((1 << 27) + out // 2) // out


def dev_rec(out_w, out_h, b0=1840, b1=1534):
    t, vob0 = dev_v(b0, b1, out_h)
    ob0, q, r, k, ex, inv = dev_h(out_w)
    t.update({0x34: out_w, 0x4E8: out_w, 0x4F8: ob0, 0x4FC: vob0 << 16 | (out_w - ob0),
              0x508: ex,
              0x51C: 6 + q, 0x520: r, 0x540: k, 0x544: 2 * ex, 0x548: inv, 0x558: out_w})
    return t


def md_rec(out_w, out_h, ih=IN_H):
    p1, p2, l3 = (ih + 7) // 8, (ih + 15) // 16, ih // 256
    ex, k, ex2, inv = scale(ih, out_h)
    ob0, q, r, hk, hex_, hinv = dev_h(out_w)
    t = {0x20: out_w, 0x3C: ih, 0x908: out_w, 0x910: out_h, 0x914: ih, 0x91C: ob0,
         0x920: out_h, 0x940: hex_, 0x958: ex, 0x960: hk, 0x964: 2 * hex_, 0x968: hinv,
         0x970: ex2, 0x974: inv, 0x97C: out_w - ob0, 0x980: out_h, 0x99C: 6 + q, 0x9A0: r,
         0x9B8: ex, 0x9C0: hk, 0x9C4: 2 * hex_, 0x9C8: hinv, 0x9D0: ex2, 0x9D4: inv,
         0x9D8: out_w, 0x9E0: out_h, 0x9E4: ih}
    up16 = (p2 + 15) // 16 * 16 - 1
    for off, v in (
        ((0xC8, 0x17C, 0x2FC, 0x334, 0x354, 0x3D0, 0x408, 0x680, 0x6B8, 0x6D8, 0x754, 0x78C), p1),
        ((0x104, 0x1B8, 0x420, 0x440, 0x4BC, 0x4F4, 0x7A4, 0x7C4, 0x840, 0x878), p2),
        ((0x140, 0x1F4, 0x50C, 0x890), l3),
        ((0x214, 0x23C, 0x28C, 0x2AC, 0x2E4, 0x598, 0x5C0, 0x610, 0x630, 0x668), ih + 5),
        ((0x274, 0x5F8), ih + 6), ((0x374, 0x6F8), ih + 9), ((0x3AC, 0x730), ih + 19),
        ((0x460, 0x7E4), p1 + 1), ((0x498, 0x81C), p1 + 4), ((0x52C, 0x8B0), up16),
        ((0x564,), p2 + 8), ((0x8E8,), p2 + 12)):
        for o in off:
            t[o] = v
    return t


def edits(name, rec, t_stock, t_new):
    out = []
    for o in sorted(t_stock):
        got = rd(rec + o)
        need(got == t_stock[o] & 0xFFFFFFFF,
             "%s +0x%X: rule gives 0x%X, ROM has 0x%X" % (name, o, t_stock[o], got))
        if t_new[o] != t_stock[o]:
            out.append((o, got, t_new[o] & 0xFFFFFFFF))
    return out


DEV0, DEVS = 0xE22C3E80, 0x57C
# Canon's own records with other output widths must follow the same width rule.
for r in (13, 19, 20, 21, 22):
    a = DEV0 + r * DEVS
    ow = rd(a + 0x4E8)
    ob0, q, rr, k, ex, inv = dev_h(ow)
    need((rd(a + 0x4F8), rd(a + 0x4FC) & 0xFFFF, rd(a + 0x558)) == (ob0, ow - ob0, ow),
         "width rule fails on develop record %d (%d)" % (r, ow))

dev = edits("develop[19]", DEV0 + 19 * DEVS, dev_rec(3840, 2160), dev_rec(DEV_W, DEV_H))
md = edits("multdirect[0]", 0xE22D9D60, md_rec(3840, 2160), md_rec(DEV_W, DEV_H))
# The result must be the 6000x3374 1:1 scaler block that Canon ships.
new = {o: n for o, _, n in dev}
for k in range(28):
    o = 0x4E8 + 4 * k
    need(new.get(o, rd(DEV0 + 19 * DEVS + o)) == rd(0xE22D4800 + 4 * k),
         "develop +0x%X is not Canon's 1:1 value" % o)

# DevPath: buffer strides and sizes of the 4K paths without Digital IS.
PSTOCK = {0x0C: 10240, 0x10: 2176, 0x68: 3840, 0x6C: 2160, 0x74: 3840, 0x78: 2160,
          0x94: 6144, 0x98: 2176, 0x130: 0x0138A980, 0x170: 0x00CC0000}


def path_edits(W, H):
    new = dict(PSTOCK)
    new.update({0x0C: E00_STRIDE, 0x10: E00_ROWS})
    if (W, H) != (3840, 2160):
        stride, size = e01(W, H)
        new.update({0x68: W, 0x6C: H, 0x74: W, 0x78: H, 0x94: stride, 0x98: H, 0x170: size})
    recs = [i for i in range(85)
            if all(rd(0xE1042D58 + 0x190 * i + o) == v for o, v in PSTOCK.items())]
    need(len(recs) == 4, "expected 4 DevPath records, got %d" % len(recs))
    return [(i * 0x190 + o, PSTOCK[o], new[o]) for i in recs for o in sorted(PSTOCK)
            if PSTOCK[o] != new[o]]


# PostDevelop: 6000x3374 in, W x H out, cropped 1:1. Start from Canon's 5484x3084 -> 3840x2160 crop record.
POST = 0xE22658C4
need((rd(POST + 0x10), rd(POST + 0xE4), rd(POST + 0x100), rd(POST + 0xF8), rd(POST + 0xFC))
     == (0, 0, 0, 0x0FFF0001, 12), "postdev template flags")
need([rd(rd(POST + 0xB4) + 4 * k) for k in range(3)] == [0xFFF0, 462 << 16 | 822, 0],
     "postdev offset table")
need([rd(0xE2263444 + 4 * k) for k in range(4)] == [0, 0, 3840, 2160], "crop table")


def view_edits(W, H):
    """PostDevelop record, crop table, LiveView windows, position of the crop."""
    X, Y = (DEV_W - W) // 2, (DEV_H - H) // 2 & ~1
    t = {0x14: (5484, DEV_W), 0x24: (1920, W // 2), 0x2C: (1920, W // 2),
         0x34: (1080, H // 2), 0x3C: (1080, H // 2),
         0x54: (5484, DEV_W), 0x58: (3084, DEV_H), 0x64: (5483, DEV_W - 1), 0x68: (3083, DEV_H - 1),
         0xC4: (457, 1), 0xCC: (500, 1), 0xC8: (12339, 1), 0xD0: (13496, 1),  # 1:1
         0xF4: (0x0C0B156B, (DEV_H - 1) << 16 | (DEV_W - 1))}
    for o, (old, _) in t.items():
        need(rd(POST + o) == old, "postdev +0x%X" % o)
    post = [(o, old, n) for o, (old, n) in sorted(t.items()) if old != n]
    crop = [x for x in ((0, 0, (W - 3840) // 2), (4, 0, (H - 2160) // 2)) if x[1] != x[2]]
    # LiveView window (LCD, EVF, EVF 2): height and top edge for the wide picture.
    win = []
    for a, ww, area, pad, sh, sy in ((0x22B84, 900, 600, 0, 506, 47),
                                     (0x22D64, 1024, 682, 0, 576, 53),
                                     (0x22F44, 900, 600, 84, 506, 131)):
        h = (ww * H + W // 2) // W & ~1
        win += [(a + 0x14, sh, h), (a + 0x1C, sh, h), (a + 0x2C, sy, pad + (area - h) // 2)]
    return post, crop, [x for x in win if x[1] != x[2]], Y << 16 | X


# ------------------------------------------------------------------- output
def merge(addrs, gap=0x100):
    n, end = 0, 0
    for a in addrs:
        if not n or a - end >= gap or a >> 16 != (end - 1) >> 16:
            n += 1
        end = a + 4
    return n


p = print


def words(name, doc, t):
    p("")
    p("/* %s */" % doc)
    p("static const struct og6k_word og6k_%s[] = {" % name)
    for o, old, new in t:
        need(old != new, "%s +0x%X unchanged" % (name, o))
        p("    { 0x%Xu, 0x%Xu, 0x%Xu }," % (o, old, new))
    p("};")


need(2 * E00_SIZE <= 0x07F50000 and E00_STRIDE * E00_ROWS == E00_SIZE, "e00 slots")
p("/* Generated by gen_tables.py from ROM 1.5.0. Do not edit. */")
p("#define OG6K_E00_SIZE 0x%08Xu  /* develop output, x 2 */" % E00_SIZE)
p("")
p("static const struct og6k_lit og6k_lits[] = {")
for a, old, t, o in LIT:
    p("    { 0x%08Xu, 0x%08Xu, OG6K_%s, 0x%Xu }," % (a, old, t, o))
p("};")
words("dev", "offsets in develop record 19", dev)
words("md", "offsets in MultDirect record 0", md)

row = []
for W, H in SIZES:
    n = "_%d" % W
    stock = (W, H) == (3840, 2160)
    rom.clear()
    if not stock:
        recorder_words(W, H)
    size = 0x00CC0000 if stock else e01(W, H)[1]
    count = E01_REGION // size
    need(count >= 2, "YUV slots of %d x %d" % (W, H))
    post, crop, win, ofs = view_edits(W, H)
    for a in rom:
        need(rom[a][0] != rom[a][1], "0x%08X unchanged" % a)
    addrs = sorted(list(rom) + [x[0] for x in LIT])
    sys.stderr.write("%d x %d: %d ROM words, %d patches, %d pages, %d YUV slots\n"
                     % (W, H, len(addrs), merge(addrs), len({a >> 16 for a in addrs}), count))
    if rom:
        p("")
        p("/* %d x %d: ROM words */" % (W, H))
        p("static const struct og6k_word og6k_rom%s[] = {" % n)
        for a in sorted(rom):
            p("    { 0x%08Xu, 0x%08Xu, 0x%08Xu }, /* %s */" % (a, *rom[a]))
        p("};")
    words("path" + n, "offsets in the DevPath table", path_edits(W, H))
    words("post" + n, "offsets in PostDevelop record 0x%08X" % POST, post)
    if crop:
        words("crop" + n, "offsets in crop table 0xE2263444", crop)
    if win:
        words("win" + n, "RAM addresses: LiveView windows", win)
    ref = lambda t, name: "WORDS(og6k_%s%s)" % (name, n) if t else "NULL, 0"
    row.append("    { %d, %d, 0x%08Xu, %d, 0x%08Xu,\n      %s, %s,\n      %s, %s,\n      %s },"
               % (W, H, size, count, ofs, ref(rom, "rom"), ref(1, "path"), ref(post, "post"),
                  ref(crop, "crop"), ref(win, "win")))
p("")
p("static const struct og6k_size og6k_sizes[] = {")
p("\n".join(row))
p("};")
