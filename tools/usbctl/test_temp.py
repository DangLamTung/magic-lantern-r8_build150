"""Host test of the heat guard: test_temp.py"""
import struct,temp
def heat(left,main,status=0,limit=66,channel=40):
    t=b''.join(struct.pack('<IhHI',0,int(channel*16),0,0) for _ in range(6)); s=bytearray(0x3C)
    struct.pack_into('<I2h',s,0x0C,status,int(limit*16),int(limit*16)); struct.pack_into('<2h',s,0x18,int(left*16),int(main*16))
    return temp.Heat(t,bytes(s))
assert heat(15,38.6).problem(True) is None and heat(15,38.6).problem(False) is None
assert heat(7,40).problem(True) and heat(7,40).problem(False) is None
assert heat(4.9,40).problem(False)
assert heat(15,55).problem(True) and heat(15,55).problem(False) is None and heat(15,59).problem(False)
for status in (1,3,5): assert heat(15,38,status).problem(False)
assert heat(15,38,limit=0).problem(False) and heat(200,38).problem(True)
print('heat guard ok')
