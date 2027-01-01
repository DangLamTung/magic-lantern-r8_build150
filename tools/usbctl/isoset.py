"""ISO over USB, as EOS Utility sets it: isoset.py [100|200|...]   (no argument: only show it)
Sends only values from the list that the camera itself offers. Canon sends that list once per connection."""
import r8usb, struct, sys, time
CODE = {100: 0x48, 125: 0x4B, 160: 0x4D, 200: 0x50, 250: 0x53, 320: 0x55, 400: 0x58, 500: 0x5B, 640: 0x5D, 800: 0x60, 1000: 0x63,
        1250: 0x65, 1600: 0x68, 2000: 0x6B, 2500: 0x6D, 3200: 0x70, 4000: 0x73, 5000: 0x75, 6400: 0x78, 8000: 0x7B, 10000: 0x7D, 12800: 0x80,
        16000: 0x83, 20000: 0x85, 25600: 0x88}
NAME = {0: 'auto', **{v: k for k, v in CODE.items()}}
c = r8usb.Camera(); PROP = 0xD103; value = None; offered = []
def poll(tries=4):
    global value, offered
    for _ in range(tries):
        d = c.op(0x9116, read=True)[2] or b''; o = 0
        while o + 8 <= len(d):
            n, t = struct.unpack_from('<II', d, o)
            if n < 8: break
            b = d[o + 8:o + n]
            if t in (0xC189, 0xC18A) and struct.unpack_from('<I', b)[0] == PROP:
                if t == 0xC189: value, = struct.unpack_from('<I', b, 4)
                else: offered = list(struct.unpack_from('<%dI' % struct.unpack_from('<I', b, 8)[0], b, 12))
            o += n
        time.sleep(.2)
name = lambda v: NAME.get(v, 'unknown' if v is None else hex(v))
if c.ml(r8usb.STATUS)[0][1] & 4: sys.exit('RAW is on')
c.op(0x9114, (1,)); c.op(0x9115, (1,)); poll()
print('ISO', name(value), 'offered', *map(name, offered))
if len(sys.argv) > 1:
    want = CODE[int(sys.argv[1])]
    if want not in offered: sys.exit('not offered')
    print('answer 0x%04X' % c.op(0x9110, data=struct.pack('<III', 12, PROP, want))[0])
    poll(); print('ISO', name(value))
    if value != want: sys.exit('not changed')
