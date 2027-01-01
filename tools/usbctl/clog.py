"""Canon Log over USB (usbctl 7): clog.py [off|3]   (no argument: only show it)"""
import r8usb, sys
c = r8usb.Camera(); s = c.ml(r8usb.STATUS)[0]
if s[0] < 7: sys.exit('usbctl 7 needed')
if s[1] & 4: sys.exit('RAW is on')
print('before:', c.job(8, '?'))
if len(sys.argv) > 1: print('after:', c.job(8, {'off': '0', '3': '3'}[sys.argv[1]]))
