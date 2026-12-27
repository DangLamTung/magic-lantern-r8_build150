#!/usr/bin/env python3
"""Build a local Canon-style Magic Lantern RBF v3 font (text + icons + page digits)
from the user's own EOS R8 1.5.0 ROM dump.

DO NOT commit or publish the generated .rbf file or preview image — the ROM fonts
and vector shapes carry Canon's copyright notice. Commit only this script.

Usage:
  python3 tools/make_canon_menu_font.py --rom gang100.bin --out canon40.rbf [--preview glyphs.png]
"""
import argparse
import io
import math
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter, ImageFont

# EOS R8 1.5.0 ROM virtual base & resource addresses
ROM_BASE = 0xE0000000
CUD_GOTHIC_ADDR = 0xE3B0DBC0   # TrueType UI font (CUD Gothic)
ICP2GAIJI_ADDR  = 0xE3A85898   # TrueType symbol font (ICP2gaijiVer6)

# Canon "Jedi" 0x000C9999 OpenVG vector sprites: bold narrow page digits '1'..'9'
DIGIT_SPRITES = {
    129: 0xE387B0B4,  # 1
    130: 0xE3881A84,  # 2
    131: 0xE38890C0,  # 3
    132: 0xE388E190,  # 4
    133: 0xE3893D88,  # 5
    134: 0xE389A254,  # 6
    135: 0xE389DD58,  # 7
    136: 0xE38A42C4,  # 8
    137: 0xE38A8888,  # 9
}

# Canon "Jedi" 0x000C9999 OpenVG vector sprites: top-bar tab icons (code, addr, dw, dh, adv)
TAB_SPRITES = [
    (138, 0xE3954B84, 50, 38, 52),  # Shoot
    (139, 0xE39543BC, 47, 36, 48),  # AF
    (140, 0xE395482C, 47, 36, 48),  # Play
    (141, 0xE395492C, 47, 36, 48),  # Setup wrench
    (142, 0xE39544F0, 47, 36, 48),  # C.Fn / Modules
    (143, 0xE395474C, 47, 36, 48),  # My Menu star
]

# ICP2gaijiVer6 symbol font glyphs for ML-only tabs (code, unicode_cp)
GAIJI_ICONS = [
    (144, 0xE69B),  # Movie / Open Gate
    (145, 0xE5A3),  # RAW
    (146, 0xE691),  # Expo
    (147, 0xE696),  # Overlay
    (148, 0xE682),  # Audio
    (149, 0xE5B5),  # Film
    (150, 0xE5BE),  # Display / Live
    (151, 0xE0AA),  # Gyro
    (152, 0xE02F),  # Help
    (153, 0xE6EB),  # Modified
]

# RBF v3 geometry (single file fits inside ML's last dynamic font slot)
RBF_MAGIC1 = 0x0DF00EE0
RBF_MAGIC2 = 0x00000003
EM = 40
XSCALE = 0.90
H = 40
MAX_W = 56          # multiple of 8
ROW_BYTES = MAX_W // 8
CHAR_SIZE = ROW_BYTES * H   # 280 bytes/glyph
CHAR_FIRST = 32
CHAR_LAST = 254     # 223 glyphs, 62 KB
SMALL = 128         # added to an ASCII code: the same character at SMALL_EM px
SMALL_EM = 30       # for names and values that are too long at EM px
ASC = int(EM * 0.80)        # 32 px baseline inside 40 px cell
SS = 8              # supersampling factor


def extract_ttf(rom, vaddr):
    off = vaddr - ROM_BASE
    hdr = rom[off:off + 12]
    if hdr[:4] not in (b"\x00\x01\x00\x00", b"OTTO", b"true"):
        raise ValueError(f"No TTF/SFNT header at 0x{vaddr:08X}")
    num_tables = struct.unpack_from(">H", hdr, 4)[0]
    end = 12 + num_tables * 16
    for i in range(num_tables):
        _tag, _csum, toff, tlen = struct.unpack_from(">4sIII", rom, off + 12 + i * 16)
        end = max(end, toff + ((tlen + 3) & ~3))
    data = bytearray(rom[off:off + end])
    # Disable bytecode hinting tables so FreeType renders unhinted outlines cleanly
    for i in range(num_tables):
        o = 12 + i * 16
        if bytes(data[o:o + 4]) in (b"fpgm", b"prep", b"cvt "):
            data[o:o + 1] = b"X"
    return bytes(data)


def _build_path_edges(ops, sc):
    """Port of r8_build_path() from qemu-eos-master/hw/arm/r8.c (OpenVG 1.1 subset)."""
    edges = []
    k = 0
    nsc = len(sc)
    x = y = sx = sy = 0.0
    have = False

    def add(x0, y0, x1, y1):
        if y0 != y1:
            edges.append((x0, y0, x1, y1))

    for op in ops:
        rel = op & 1
        cmd = op & 0xFE
        if cmd == 0x00:  # CLOSE
            if have:
                add(x, y, sx, sy)
                x, y = sx, sy
                have = False
        elif cmd == 0x02:  # MOVE_TO
            if k + 2 > nsc:
                break
            nx, ny = sc[k] / 4.0, sc[k + 1] / 4.0
            k += 2
            if rel:
                nx += x
                ny += y
            if have:
                add(x, y, sx, sy)
            x = sx = nx
            y = sy = ny
            have = True
        elif cmd == 0x04:  # LINE_TO
            if k + 2 > nsc:
                break
            nx, ny = sc[k] / 4.0, sc[k + 1] / 4.0
            k += 2
            if rel:
                nx += x
                ny += y
            if have:
                add(x, y, nx, ny)
            x, y = nx, ny
        elif cmd == 0x06:  # HLINE_TO
            if k + 1 > nsc:
                break
            nx = sc[k] / 4.0
            k += 1
            if rel:
                nx += x
            if have:
                add(x, y, nx, y)
            x = nx
        elif cmd == 0x08:  # VLINE_TO
            if k + 1 > nsc:
                break
            ny = sc[k] / 4.0
            k += 1
            if rel:
                ny += y
            if have:
                add(x, y, x, ny)
            y = ny
        elif cmd == 0x0A:  # QUAD_TO
            if k + 4 > nsc:
                break
            qx, qy, ex, ey = [sc[k + j] / 4.0 for j in range(4)]
            k += 4
            if rel:
                qx += x
                qy += y
                ex += x
                ey += y
            px, py = x, y
            for s in range(1, 17):
                t = s / 16.0
                mt = 1.0 - t
                nx = mt * mt * px + 2.0 * mt * t * qx + t * t * ex
                ny = mt * mt * py + 2.0 * mt * t * qy + t * t * ey
                if have:
                    add(x, y, nx, ny)
                x, y = nx, ny
            x, y = ex, ey
        elif cmd == 0x0C:  # CUBIC_TO
            if k + 6 > nsc:
                break
            c1x, c1y, c2x, c2y, ex, ey = [sc[k + j] / 4.0 for j in range(6)]
            k += 6
            if rel:
                c1x += x
                c1y += y
                c2x += x
                c2y += y
                ex += x
                ey += y
            px, py = x, y
            for s in range(1, 17):
                t = s / 16.0
                mt = 1.0 - t
                nx = (mt ** 3) * px + 3 * (mt ** 2) * t * c1x + 3 * mt * (t ** 2) * c2x + (t ** 3) * ex
                ny = (mt ** 3) * py + 3 * (mt ** 2) * t * c1y + 3 * mt * (t ** 2) * c2y + (t ** 3) * ey
                if have:
                    add(x, y, nx, ny)
                x, y = nx, ny
            x, y = ex, ey
        else:
            break
    if have:
        add(x, y, sx, sy)
    return edges


def rasterize_jedi_sprite(rom, vaddr, dst_w, dst_h):
    """Port of r8_zico_draw_sprite() -> grayscale L image (dst_w x dst_h)."""
    off = vaddr - ROM_BASE
    hdr = struct.unpack_from("<16I", rom, off)
    if hdr[0] != 0x000C9999:
        raise ValueError(f"Sprite at 0x{vaddr:08X} has bad magic 0x{hdr[0]:08X}")
    size = hdr[1]
    cw = hdr[9] >> 18
    ch = hdr[10] >> 18
    if not (0 < cw <= 4096 and 0 < ch <= 4096):
        cw, ch = hdr[4], hdr[5]
    blob = rom[off:off + size]

    paints = []
    paths = []
    cur = -1
    otx = oty = 0.0
    osx = osy = 1.0
    shapes = []

    p = 0x48
    while p + 4 <= size:
        tag, val = struct.unpack_from("<HH", blob, p)
        if tag == 0xBBB0 and val >= 8 and p + val <= size:
            q = p + 6
            end = p + val
            while q + 4 <= end:
                t2, v2 = struct.unpack_from("<HH", blob, q)
                if t2 == 0xBBB1 and q + 8 <= end:
                    paints.append(struct.unpack_from("<I", blob, q + 4)[0])
                    q += v2 if v2 >= 8 else 8
                elif t2 == 0xBBB2 and v2 >= 4 and q + v2 <= end:
                    paints.append(0x808080FF)
                    q += v2
                else:
                    q += 2
            p += val
        elif tag == 0xBBB1 and p + 8 <= size:
            paints.append(struct.unpack_from("<I", blob, p + 4)[0])
            p += val if val >= 8 else 8
        elif tag == 0xAAA0 and p + 6 <= size:
            cnt = struct.unpack_from("<H", blob, p + 4)[0]
            if p + 6 + cnt <= size:
                ops = list(blob[p + 6:p + 6 + cnt])
                paths.append((ops, []))
                cur = len(paths) - 1
            else:
                cur = -1
            p += val if val >= 6 else 6
        elif tag == 0xAAA1 and p + 6 <= size:
            cnt = struct.unpack_from("<H", blob, p + 4)[0]
            if cur >= 0:
                sc = [struct.unpack_from("<h", blob, p + 6 + i * 2)[0]
                      for i in range(cnt) if p + 6 + i * 2 + 2 <= size]
                ops, _ = paths[cur]
                paths[cur] = (ops, sc)
            p += val if val >= 6 else 6
        elif tag == 0x2222:
            end = p + val if (val >= 4 and p + val <= size) else p + 12
            otx = oty = 0.0
            osx = osy = 1.0
            if p + 12 <= end:
                flags = struct.unpack_from("<H", blob, p + 8)[0]
                q = p + 12
                if (flags & 0x0004) and q + 4 <= end:
                    osx = struct.unpack_from("<f", blob, q)[0]
                    q += 4
                if (flags & 0x0020) and q + 4 <= end:
                    osy = struct.unpack_from("<f", blob, q)[0]
                    q += 4
                if (flags & 0x0040) and q + 2 <= end:
                    otx = struct.unpack_from("<h", blob, q)[0] / 4.0
                    q += 2
                if (flags & 0x0080) and q + 2 <= end:
                    oty = struct.unpack_from("<h", blob, q)[0] / 4.0
                    q += 2
            p += val if val >= 4 else 4
        elif tag == 0xEEEE:
            otx = oty = 0.0
            osx = osy = 1.0
            p += val if val >= 4 else 4
        elif tag in (0xCC20, 0xCC21, 0xCCC0, 0x2220, 0xFFFF):
            p += val if val >= 4 else 4
        elif tag == 0xAAAC and p + 12 <= size:
            stroke_id, paint_id, path_id, nine_slice = struct.unpack_from("<HHHH", blob, p + 4)
            if stroke_id == 0 and 1 <= paint_id <= len(paints) and 1 <= path_id <= len(paths):
                ops, sc = paths[path_id - 1]
                shapes.append((ops, sc, otx, oty, osx, osy, nine_slice))
            p += val if val >= 4 else 4
        else:
            p += 2

    if not shapes:
        raise ValueError(f"No fillable shapes found in sprite 0x{vaddr:08X}")

    # Rasterize at SSx supersampling with even-odd scanline fill
    hi_w, hi_h = dst_w * SS, dst_h * SS
    k = min(hi_w / float(cw), hi_h / float(ch))
    cdx = (hi_w - cw * k) * 0.5
    cdy = (hi_h - ch * k) * 0.5

    img = Image.new("L", (hi_w, hi_h), 0)
    draw = ImageDraw.Draw(img)

    # Combine every shape into an even-odd mask (or XOR per shape matching white-on-transparent icon silhouettes)
    for ops, sc, otx, oty, osx, osy, _ns in shapes:
        edges = _build_path_edges(ops, sc)
        if len(edges) < 2:
            continue
        xs_all = [e[0] for e in edges] + [e[2] for e in edges]
        ys_all = [e[1] for e in edges] + [e[3] for e in edges]
        ox = cw * 0.5 if min(xs_all) < 0.0 else 0.0
        oy = ch * 0.5 if min(ys_all) < 0.0 else 0.0

        tedges = []
        by0, by1 = 1e9, -1e9
        for x0, y0, x1, y1 in edges:
            tx0 = cdx + (x0 * osx + otx + ox) * k
            ty0 = cdy + (y0 * osy + oty + oy) * k
            tx1 = cdx + (x1 * osx + otx + ox) * k
            ty1 = cdy + (y1 * osy + oty + oy) * k
            if ty0 != ty1:
                tedges.append((tx0, ty0, tx1, ty1))
                by0 = min(by0, ty0, ty1)
                by1 = max(by1, ty0, ty1)

        lo = max(0, int(math.floor(by0)))
        hi = min(hi_h - 1, int(math.ceil(by1)))
        for y in range(lo, hi + 1):
            yf = y + 0.5
            ixs = []
            for x0, y0, x1, y1 in tedges:
                if (y0 <= yf < y1) or (y1 <= yf < y0):
                    t = (yf - y0) / (y1 - y0)
                    ixs.append(x0 + t * (x1 - x0))
            if len(ixs) >= 2:
                ixs.sort()
                for j in range(0, len(ixs) - 1, 2):
                    xa = max(0, int(math.floor(ixs[j] + 0.5)))
                    xb = min(hi_w, int(math.floor(ixs[j + 1] + 0.5)))
                    if xb > xa:
                        draw.line([(xa, y), (xb - 1, y)], fill=255)

    return img.resize((dst_w, dst_h), Image.BOX)


def pack_bitmap(gray_img, cell_w=MAX_W, cell_h=H, x_off=0, y_off=0):
    buf = bytearray(CHAR_SIZE)
    gw, gh = gray_img.size
    px = gray_img.load()
    for y in range(gh):
        dy = y + y_off
        if dy < 0 or dy >= cell_h:
            continue
        for x in range(gw):
            dx = x + x_off
            if dx < 0 or dx >= cell_w:
                continue
            if px[x, y] >= 128:
                buf[dy * ROW_BYTES + (dx >> 3)] |= 1 << (dx & 7)
    return bytes(buf)


def build_font(rom_path, out_path, preview_path=None):
    rom = open(rom_path, "rb").read()
    cud_ttf = extract_ttf(rom, CUD_GOTHIC_ADDR)
    gaiji_ttf = extract_ttf(rom, ICP2GAIJI_ADDR)

    f_cud = ImageFont.truetype(io.BytesIO(cud_ttf), EM * SS)
    f_small = ImageFont.truetype(io.BytesIO(cud_ttf), SMALL_EM * SS)
    f_gaiji = ImageFont.truetype(io.BytesIO(gaiji_ttf), EM * SS * 2)

    count = CHAR_LAST - CHAR_FIRST + 1
    widths = [0] * count
    bitmaps = [bytes(CHAR_SIZE)] * count

    def set_glyph(code, adv_w, bmp):
        idx = code - CHAR_FIRST
        widths[idx] = max(1, min(MAX_W, int(adv_w)))
        bitmaps[idx] = bmp

    # 1. ASCII 32..126 from CUD Gothic at 40 px, 90% horizontal scale, and at 30 px in 160..254
    for c, ch, font in [(c, chr(c), f_cud) for c in range(32, 127)] + \
                       [(c + SMALL, chr(c), f_small) for c in range(32, 127)]:
        adv = max(1, min(MAX_W, round(font.getlength(ch) * XSCALE / SS)))
        if ch == " ":
            set_glyph(c, adv, bytes(CHAR_SIZE))
            continue
        raw_w = int(MAX_W / XSCALE * SS) + SS * 2
        im = Image.new("L", (raw_w, H * SS), 0)
        ImageDraw.Draw(im).text((0, ASC * SS), ch, font=font, fill=255, anchor="ls")
        im_scaled = im.resize((max(1, round(im.width * XSCALE / SS)), H), Image.BOX)
        set_glyph(c, adv, pack_bitmap(im_scaled))

    # 2. Bold narrow page digits '0'..'9' at 128..137 (30 px high)
    # '0' synthesized from bolded CUD Gothic '0' squeezed to 15x30 px to match '1'..'9' sprites
    im0 = Image.new("L", (EM * SS, H * SS), 0)
    d0 = ImageDraw.Draw(im0)
    d0.text((0, ASC * SS), "0", font=f_cud, fill=255, anchor="ls")
    im0 = im0.filter(ImageFilter.MaxFilter(5))  # light weight match to sprite digits 1..9
    bb0 = im0.getbbox()
    if bb0:
        im0 = im0.crop(bb0).resize((15, 30), Image.BOX)
    else:
        im0 = Image.new("L", (15, 30), 0)
    set_glyph(128, 16, pack_bitmap(im0, x_off=0, y_off=(H - 30) // 2))

    for code, addr in DIGIT_SPRITES.items():
        # drawn large, then without the sprite's margin scaled to 30 px, the height in Canon's menu
        di = rasterize_jedi_sprite(rom, addr, 120, 240)
        di = di.crop(di.getbbox())
        di = di.resize((max(1, round(di.width * 30 / di.height)), 30), Image.BOX)
        set_glyph(code, di.width, pack_bitmap(di, x_off=0, y_off=(H - 30) // 2))

    # 3. Canon ROM vector tab icons at 138..143
    for code, addr, dw, dh, adv in TAB_SPRITES:
        ic = rasterize_jedi_sprite(rom, addr, dw, dh)
        x_off = max(0, (adv - dw) // 2)
        y_off = max(0, (H - dh) // 2)
        set_glyph(code, adv, pack_bitmap(ic, x_off=x_off, y_off=y_off))

    # 4. ICP2gaijiVer6 symbol font icons at 144..153 (scaled uniformly to fit 44x34 inside 48x40)
    for code, cp in GAIJI_ICONS:
        ch = chr(cp)
        bb = f_gaiji.getbbox(ch)
        if not bb:
            raise ValueError(f"Empty ICP2gaiji glyph U+{cp:04X}")
        cw_g = bb[2] - bb[0]
        ch_g = bb[3] - bb[1]
        canvas = Image.new("L", (cw_g + 8, ch_g + 8), 0)
        ImageDraw.Draw(canvas).text((4 - bb[0], 4 - bb[1]), ch, font=f_gaiji, fill=255)
        scale = min(44.0 / canvas.width, 34.0 / canvas.height)
        tw = max(1, round(canvas.width * scale))
        th = max(1, round(canvas.height * scale))
        scaled = canvas.resize((tw, th), Image.BOX)
        adv = 48
        set_glyph(code, adv, pack_bitmap(scaled, x_off=(adv - tw) // 2, y_off=(H - th) // 2))

    # Pack ML RBF v3 header (116 bytes) + width table + bitmap table
    hdr_name = b"Canon CUD40 + Icons".ljust(64, b"\x00")
    wmap_addr = struct.calcsize("<II64s9I") + 8  # 116 bytes (including descent + intline)
    cmap_addr = wmap_addr + count
    hdr = struct.pack(
        "<II64s9Iii",
        RBF_MAGIC1, RBF_MAGIC2, hdr_name,
        CHAR_SIZE, EM, H, MAX_W,
        CHAR_FIRST, CHAR_LAST, 32,
        wmap_addr, cmap_addr,
        8, 0,
    )
    assert len(hdr) == wmap_addr == 116
    with open(out_path, "wb") as f:
        f.write(hdr)
        f.write(bytes(widths))
        for bm in bitmaps:
            f.write(bm)

    total = len(hdr) + count + count * CHAR_SIZE
    print(f"Wrote {out_path}: {total} bytes (chars {CHAR_FIRST}..{CHAR_LAST}, {MAX_W}x{H}, charSize={CHAR_SIZE})")

    if preview_path:
        save_preview(widths, bitmaps, preview_path)


def save_preview(widths, bitmaps, preview_path):
    scale = 1
    pad = 8
    label_h = 18
    cols = 12
    codes = list(range(32, 127)) + list(range(128, 154)) + list(range(160, 255))
    rows = (len(codes) + cols - 1) // cols
    cw = MAX_W * scale + pad
    ch = H * scale + label_h + pad
    im = Image.new("RGB", (cols * cw + pad, rows * ch + pad), (24, 24, 28))
    draw = ImageDraw.Draw(im)
    for idx, c in enumerate(codes):
        r, col = divmod(idx, cols)
        x0 = pad + col * cw
        y0 = pad + r * ch
        gi = c - CHAR_FIRST
        w = widths[gi]
        bm = bitmaps[gi]
        draw.rectangle([x0, y0, x0 + MAX_W, y0 + H], fill=(40, 40, 46))
        draw.line([(x0 + w, y0), (x0 + w, y0 + H)], fill=(180, 60, 60))
        for y in range(H):
            for x in range(MAX_W):
                if bm[y * ROW_BYTES + (x >> 3)] & (1 << (x & 7)):
                    im.putpixel((x0 + x, y0 + y), (242, 242, 242))
        lbl = f"{c}:{chr(c)}" if 32 <= c < 127 else f"{c}"
        draw.text((x0 + 2, y0 + H + 2), lbl, fill=(180, 200, 220))
    im.save(preview_path)
    print(f"Wrote preview {preview_path}: {im.size}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rom", required=True, help="Path to Canon EOS R8 1.5.0 ROM dump (gang100.bin)")
    ap.add_argument("--out", required=True, help="Output RBF file path (e.g. ML/FONTS/CANON40.RBF)")
    ap.add_argument("--preview", help="Optional local glyph preview PNG (do not commit)")
    args = ap.parse_args()
    build_font(args.rom, args.out, args.preview)


if __name__ == "__main__":
    main()
