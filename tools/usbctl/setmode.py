"""Canon's movie mode over USB, as EOS Utility sets it: setmode.py [fhd|4k] [25|50, with NTSC 24|30|60]   (no arguments: only show it)
Sends only values from the list that the camera itself offers, without crop, and never while RAW is on."""
import r8usb, struct, sys, time
c = r8usb.Camera(); PROP = 0xD20D
def read(tries=4):
    v = a = None
    for _ in range(tries):
        d = c.op(0x9116, read=True)[2] or b''; o = 0
        while o + 8 <= len(d):
            n, t = struct.unpack_from('<II', d, o)
            if n < 8: break
            b = d[o + 8:o + n]
            if t in (0xC189, 0xC18A) and struct.unpack_from('<I', b)[0] == PROP:
                if t == 0xC189: v = b[4:44]
                else: a = [b[12 + 40 * i:52 + 40 * i] for i in range(struct.unpack_from('<I', b, 8)[0])]
            o += n
        time.sleep(.2)
    return v, a
show = lambda b: struct.unpack('<10I', b) if b else None
c.op(0x9114, (1,)); c.op(0x9115, (1,))
now, offered = read(); print('now', show(now)); st = c.ml(r8usb.STATUS)[0]; print('ML: %dp, flags %d' % (st[2], st[1]))
if len(sys.argv) == 3:
    if st[1] & 4: sys.exit('RAW is on')
    size, fps = {'fhd': 0, '4k': 5}[sys.argv[1]], {'60':5994,'30':2997,'24':2398}.get(sys.argv[2]) or int(sys.argv[2]) * 100
    pick = [b for b in offered or [] if show(b)[1:3] == (fps, size) and show(b)[5] == 0]
    if len(pick) != 1: sys.exit('not offered')
    print('set', show(pick[0]), 'answer 0x%04X' % c.op(0x9110, data=struct.pack('<II', 48, PROP) + pick[0])[0])
    time.sleep(3); v, _ = read(); st = c.ml(r8usb.STATUS)[0]
    print('after', show(v) or 'no change reported', '| ML: %dp, flags %d' % (st[2], st[1]))
