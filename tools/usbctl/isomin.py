"""Lowest ISO of Canon's movie ISO range over USB (usbctl 7): isomin.py [FHD ISO] [4K ISO]   (no arguments: only show it)"""
import r8usb, sys, math
c = r8usb.Camera(); s = c.ml(r8usb.STATUS)[0]
if s[0] < 7: sys.exit('usbctl 7 needed')
if s[1] & 4: sys.exit('RAW is on')
iso = lambda dx: round(100 * 2 ** ((dx - 0xF00) / 0x300))
dx = lambda i: 0xF00 + round(math.log2(i / 100) * 3) * 0x100
def show(t):
    v = [int(x) for x in t.split()]
    print('FHD %d-%d, 4K %d-%d, raw %s' % (iso(v[4]), iso(v[3]), iso(v[6]), iso(v[5]), v)); return v
show(c.job(9, '?'))
if len(sys.argv) == 3:
    want = [dx(int(a)) for a in sys.argv[1:]]
    now = show(c.job(9, '%d\n%d' % tuple(want)))
    if [now[4], now[6]] != want: sys.exit('refused')
