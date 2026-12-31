"""Talk to the EOS R8 over USB through Windows' own camera driver (WPD vendor commands).

    uv run --with comtypes python r8usb.py info
    ... status | ls ML/LOGS | get ML/LOGS/RAWHFR.LOG out.log | put new.mo ML/MODULES/mlv_lite.mo
    ... menu Movie "RAW video" 1 | getmenu Movie "RAW video" | rec | stop | button 12 | restart

Everything but "info" needs the module usbctl.mo in the camera.
"""
import ctypes, struct, sys, time, zlib
import comtypes, comtypes.client
from comtypes import GUID

comtypes.client.GetModule("PortableDeviceApi.dll")
comtypes.client.GetModule("PortableDeviceTypes.dll")
import comtypes.gen.PortableDeviceApiLib as api
import comtypes.gen.PortableDeviceTypesLib as types

MTP = "{4D545058-1A2E-4106-A357-771E0819FC56}"
COMMON = "{F0422A9C-5DC8-4440-B5BD-5DF28835658A}"
OP = 0x9C01
STATUS, PATH, STAT, READ, WRITE, COMMIT, DIR, JOB, TEXT, PEEK = range(1, 11)
CHUNK = 256 * 1024


def key(pid, fmt=MTP):
    k = api._tagpropertykey()
    k.fmtid, k.pid = GUID(fmt), pid
    return ctypes.pointer(k)


class UsbError(Exception):
    pass


class Camera:
    def __init__(self):
        mgr = comtypes.client.CreateObject(api.PortableDeviceManager, interface=api.IPortableDeviceManager)
        count = ctypes.c_ulong(0)
        mgr.GetDevices(ctypes.POINTER(ctypes.c_wchar_p)(), ctypes.pointer(count))
        ids = (ctypes.c_wchar_p * max(count.value, 1))()
        if count.value:
            mgr.GetDevices(ctypes.cast(ids, ctypes.POINTER(ctypes.c_wchar_p)), ctypes.pointer(count))
        found = [i for i in ids if i and "vid_04a9&pid_330c" in i.lower()]
        if not found:
            raise UsbError("no EOS R8 on USB")
        self.dev = comtypes.client.CreateObject(api.PortableDevice, interface=api.IPortableDevice)
        client = self.values()
        client.SetStringValue(key(2, "{204D9F0C-2292-4080-9F42-40664E70F859}"), "r8usb")
        self.dev.Open(found[0], client)

    @staticmethod
    def values():
        return comtypes.client.CreateObject(types.PortableDeviceValues, interface=api.IPortableDeviceValues)

    def send(self, pid, fill):
        v = self.values()
        v.SetGuidValue(key(1001, COMMON), ctypes.pointer(GUID(MTP)))
        v.SetUnsignedIntegerValue(key(1002, COMMON), pid)
        fill(v)
        r = self.dev.SendCommand(0, v)
        hr = r.GetErrorValue(key(1003, COMMON))
        if hr:
            raise UsbError("driver error 0x%08X" % (hr & 0xFFFFFFFF))
        return r

    @staticmethod
    def response(r):
        code = r.GetUnsignedIntegerValue(key(1003))
        out = []
        try:
            col = r.GetIPortableDevicePropVariantCollectionValue(key(1004))
            n = ctypes.c_ulong(0)
            col.GetCount(ctypes.pointer(n))
            for i in range(n.value):
                pv = api.tag_inner_PROPVARIANT()
                col.GetAt(i, ctypes.pointer(pv))
                out.append(ctypes.c_uint32.from_address(ctypes.addressof(pv) + 8).value)
        except comtypes.COMError:
            pass
        return code, out

    def op(self, code, params=(), data=None, read=False):
        def fill(v):
            v.SetUnsignedIntegerValue(key(1001), code)
            col = comtypes.client.CreateObject(types.PortableDevicePropVariantCollection,
                                               interface=api.IPortableDevicePropVariantCollection)
            for p in params:
                pv = api.tag_inner_PROPVARIANT()
                ctypes.c_uint16.from_address(ctypes.addressof(pv)).value = 19      # VT_UI4
                ctypes.c_uint32.from_address(ctypes.addressof(pv) + 8).value = p & 0xFFFFFFFF
                col.Add(ctypes.pointer(pv))
            v.SetIPortableDevicePropVariantCollectionValue(key(1002), col)
            if data is not None:
                v.SetUnsignedLargeIntegerValue(key(1007), len(data))

        got = b""
        if data is None and not read:
            return self.response(self.send(12, fill)) + (got,)
        r = self.send(14 if data is not None else 13, fill)
        ctx = r.GetStringValue(key(1006))
        end = lambda v: v.SetStringValue(key(1006), ctx)
        try:
            if data is not None:
                def body(v):
                    end(v)
                    buf = (ctypes.c_ubyte * len(data)).from_buffer_copy(data)
                    v.SetUnsignedIntegerValue(key(1010), len(data))
                    v.SetBufferValue(key(1012), buf, len(data))
                self.send(16, body)
            else:
                total = r.GetUnsignedLargeIntegerValue(key(1007))
                while len(got) < total:
                    n = min(total - len(got), CHUNK)
                    def body(v):
                        end(v)
                        v.SetUnsignedIntegerValue(key(1008), n)
                        v.SetBufferValue(key(1012), (ctypes.c_ubyte * n)(), n)
                    b = self.send(15, body)
                    ptr, size = b.GetBufferValue(key(1012))
                    part = ctypes.string_at(ptr, min(size, b.GetUnsignedIntegerValue(key(1009))))
                    if not part:
                        break
                    got += part
        finally:
            done = self.send(17, end)
        return self.response(done) + (got,)

    # commands of usbctl.mo
    ready = False

    def commands(self):
        d = self.op(0x1001, read=True)[2]
        o = 8
        o += 1 + 2 * d[o] + 2
        n, = struct.unpack_from("<I", d, o)
        return struct.unpack_from("<%dH" % n, d, o + 4)

    def ml(self, cmd, *params, **kw):
        # Before usbctl has loaded, a second unknown command crashes Canon's USB task (OperTrns.c:778)
        if not self.ready:
            if OP not in self.commands():
                raise UsbError("usbctl is not loaded (yet)")
            self.ready = True
        code, out, data = self.op(OP, (cmd,) + params, **kw)
        if code != 0x2001:
            raise UsbError("command %d refused: 0x%04X %s" % (cmd, code, out))
        return out, data

    def path(self, name):
        self.ml(PATH, data=name.encode("ascii") + b"\0")

    def get(self, name):
        self.path(name)
        size = self.ml(STAT)[0][0]
        out = b""
        while len(out) < size:
            part = self.ml(READ, len(out), min(CHUNK, size - len(out)), read=True)[1]
            if not part:
                raise UsbError("read stopped at %d of %d" % (len(out), size))
            out += part
        return out

    def put(self, name, data):
        self.path(name)
        for ofs in range(0, len(data), CHUNK):
            self.ml(WRITE, ofs, data=data[ofs:ofs + CHUNK])
        self.ml(COMMIT, len(data), zlib.crc32(data))

    def peek(self, address, size):
        return self.ml(PEEK, address, size, read=True)[1]

    def text(self):
        return self.ml(TEXT, read=True)[1].split(b"\0")[0].decode("ascii", "replace")

    def restart(self, wait=35):
        """Canon's own restart; the camera comes back with Magic Lantern loaded."""
        up = self.ml(STATUS)[0][4]
        self.path("-")
        self.ml(JOB, 6)
        end = time.time() + wait
        time.sleep(3)
        while time.time() < end:
            try:
                self.__init__()
                self.ready = False
                now = self.ml(STATUS)[0][4]
                if now < up:
                    return "restarted, up %d s" % now
            except Exception:
                pass
            time.sleep(1)
        return "no sign of a restart after %d s" % wait

    def job(self, kind, args="", wait=30):
        self.path(args or "-")
        before = self.ml(STATUS)[0][3]
        self.ml(JOB, kind)
        end = time.time() + wait
        while time.time() < end:
            if self.ml(STATUS)[0][3] != before:
                return self.text()
            time.sleep(0.2)
        raise UsbError("no answer from the camera task")


def main(a):
    cam = Camera()
    if a[0] == "info":
        code, _, d = cam.op(0x1001, read=True)
        ops = []
        o = 8
        o += 1 + 2 * d[o] + 2
        n, = struct.unpack_from("<I", d, o)
        ops = struct.unpack_from("<%dH" % n, d, o + 4)
        print("response 0x%04X, %d bytes, %d commands; usbctl: %s" % (code, len(d), n, "yes" if OP in ops else "no"))
    elif a[0] == "status":
        s = cam.ml(STATUS)[0]
        print("usbctl %d, LiveView %d, movie %d, RAW stream %d, %dp, jobs done %d, up %d s" %
              (s[0], s[1] & 1, s[1] >> 1 & 1, s[1] >> 2 & 1, s[2], s[3], s[4] // 1000))
    elif a[0] == "ls":
        cam.path(a[1]); print(cam.ml(DIR, read=True)[1].split(b"\0")[0].decode("ascii", "replace"))
    elif a[0] == "get":
        d = cam.get(a[1]); open(a[2], "wb").write(d); print(len(d), "bytes")
    elif a[0] == "put":
        d = open(a[1], "rb").read(); cam.put(a[2], d)
        print("ok" if cam.get(a[2]) == d else "MISMATCH")
    elif a[0] == "menu":
        print(cam.job(1, "\n".join(a[1:4])))
    elif a[0] == "getmenu":
        print(cam.job(2, "\n".join(a[1:3])))
    elif a[0] == "rec":
        print(cam.job(3))
    elif a[0] == "stop":
        print(cam.job(4))
    elif a[0] == "restart":
        print(cam.restart())
    elif a[0] == "button":
        print(cam.job(5, a[1]))
    else:
        print(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:] or ["help"])
