"""Canon's "Video system" over USB (usbctl 6): ntsc.py [pal|ntsc]   (no argument: only show it)"""
import r8usb,sys
c=r8usb.Camera(); s=c.ml(r8usb.STATUS)[0]
if s[0]<6: sys.exit('usbctl 6 needed')
if s[1]&4: sys.exit('RAW is on')
print('before:',c.job(7,'?')); 
if len(sys.argv)>1: print('after:',c.job(7,{'ntsc':'0','pal':'1'}[sys.argv[1]]))
