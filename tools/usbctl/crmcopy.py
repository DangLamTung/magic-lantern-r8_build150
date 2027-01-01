"""Copies a short .CRM clip on the card to a name Canon lists (usbctl 8): crmcopy.py M30-2338.CRM MVI_5605.CRM [100CANON]
The original stays. Restarts the camera afterwards, so that Canon sees the new file. Do not open the copy in Canon's playback, see docs/USB_CONTROL.md"""
import r8usb, sys
if len(sys.argv) not in (3, 4): sys.exit(__doc__)
old, new = sys.argv[1:3]; folder = sys.argv[3] if len(sys.argv) == 4 else '100CANON'
c = r8usb.Camera(); s = c.ml(r8usb.STATUS)[0]
if s[0] < 8: sys.exit('usbctl 8 needed')
if s[1] & 5: sys.exit('live view or RAW is on')
result = c.job(10, 'B:/DCIM/%s/%s\n%s' % (folder, old, new), wait=80)
print(result)
if result != 'copied': sys.exit(1)
print(c.restart())
