"""Canon's own temperature values on the R8 (firmware 1.5.0), read only: temp.py [seconds to watch] [seconds between]

TemperatureSvc (ROM 0xE02F7BA4) polls six channels into a table at 0xEC328, 12 bytes each: reader function, signed
16-bit temperature in 1/16 degree C, value of the channel's property (whole degrees + 128). 0x7FFF = no reading.
From them it computes the degrees left before the camera cuts out. The status code (ROM 0xE02FDF72, structure pointer
at 0x61D4) goes to 3 at 0 degrees left, to 1 below the warning limit, to 5 when channel 3 reaches its own limit."""
import struct,sys,time

TABLE,CHANNELS,STATUS_POINTER=0xEC328,6,0x61D4
START_LEFT,STOP_LEFT=8,5           # degrees left before Canon's cut-out: needed to start a clip, and where one is ended
START_BELOW_LIMIT,STOP_BELOW_LIMIT=12,8   # the same for channel 3 and its limit

class Heat:
    def __init__(self,channels,state):
        self.channels=[None if t==0x7FFF else t/16 for t in (struct.unpack_from('<h',channels,i*12+4)[0] for i in range(CHANNELS))]
        self.status=struct.unpack_from('<I',state,0x0C)[0]
        self.limit=min(struct.unpack_from('<2h',state,0x10))/16
        self.left,self.main=(v/16 for v in struct.unpack_from('<2h',state,0x18))
    def valid(self): return 40<=self.limit<=90 and -20<self.main<120 and -20<self.left<120 and any(t is not None for t in self.channels)
    def problem(self,start):
        """Why no clip may start (start) or go on, or None. Unreadable values count as a problem."""
        left,below=(START_LEFT,START_BELOW_LIMIT) if start else (STOP_LEFT,STOP_BELOW_LIMIT)
        if not self.valid(): return 'temperature not readable'
        if self.status: return 'Canon temperature status %d'%self.status
        if self.left<left: return 'only %.1f C left before the cut-out'%self.left
        if self.limit-self.main<below: return 'main sensor %.1f C, limit %.0f C'%(self.main,self.limit)
    def __str__(self):
        return '%.1f C left before the cut-out, hottest %.1f C, status %d  [%s]'%(self.left,max(t for t in self.channels if t is not None) if any(t is not None for t in self.channels) else float('nan'),self.status,' '.join('-' if t is None else '%.1f'%t for t in self.channels))

def read(camera):
    state=struct.unpack('<I',camera.peek(STATUS_POINTER,4))[0]
    return Heat(camera.peek(TABLE,CHANNELS*12),camera.peek(state,0x3C))

if __name__=='__main__':
    import r8usb
    c=r8usb.Camera(); end=time.time()+(int(sys.argv[1]) if len(sys.argv)>1 else 0); gap=int(sys.argv[2]) if len(sys.argv)>2 else 10
    while True:
        print(time.strftime('%H:%M:%S'),read(c),flush=True)
        if time.time()>=end: break
        time.sleep(gap)
