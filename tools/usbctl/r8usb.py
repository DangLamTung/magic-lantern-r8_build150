"""Talk to the EOS R8 over USB (macOS/Linux via libusb-1.0, Windows via WPD vendor commands).

    macOS / Linux (needs libusb-1.0, e.g. `brew install libusb`):
        python3 r8usb.py info
    Windows:
        uv run --with comtypes python r8usb.py info

    Commands:
        info | status | ls ML/LOGS | get ML/LOGS/RAWHFR.LOG out.log | put new.mo ML/MODULES/mlv_lite.mo
        menu Movie "RAW video" 1 | getmenu Movie "RAW video" | rec | stop | button 12 | peek 0xEC328 72 | restart

Everything but "info" needs the module usbctl.mo in the camera.
Set R8USB_BACKEND=libusb on Windows to force the libusb backend, or LIBUSB_PATH to override the library path.
"""
import ctypes
import ctypes.util
import os
import struct
import subprocess
import sys
import time
import zlib

CANON_VID = 0x04A9
EOS_R8_PID = 0x330C
OP = 0x9C01
STATUS, PATH, STAT, READ, WRITE, COMMIT, DIR, JOB, TEXT, PEEK = range(1, 11)
CHUNK = 256 * 1024

PTP_TYPE_COMMAND = 1
PTP_TYPE_DATA = 2
PTP_TYPE_RESPONSE = 3
PTP_TYPE_EVENT = 4

PTP_OC_GET_DEVICE_INFO = 0x1001
PTP_OC_OPEN_SESSION = 0x1002
PTP_OC_CLOSE_SESSION = 0x1003

PTP_RC_OK = 0x2001
PTP_RC_DEVICE_BUSY = 0x2019
PTP_RC_SESSION_ALREADY_OPEN = 0x201E

LIBUSB_ERROR_ACCESS = -3


class UsbError(Exception):
    pass


def _use_wpd():
    return sys.platform == "win32" and os.environ.get("R8USB_BACKEND") != "libusb"


def ptp_container(kind, code, txn, body=b""):
    return struct.pack("<IHHI", 12 + len(body), kind, code, txn) + body


def parse_ptp_interface(raw):
    """Find the first complete PTP (class 6) interface and its bulk IN/OUT endpoints + wMaxPacketSize."""
    cur_iface = cur_class = None
    ep_in = ep_in_mps = None
    ep_out = ep_out_mps = None
    i = 0
    while i + 2 <= len(raw):
        blen = raw[i]
        btype = raw[i + 1]
        if blen == 0 or i + blen > len(raw):
            break
        if btype == 4 and blen >= 9:  # INTERFACE descriptor
            cur_iface = raw[i + 2]
            cur_class = raw[i + 5]
            ep_in = ep_in_mps = None
            ep_out = ep_out_mps = None
        elif btype == 5 and blen >= 7 and cur_class == 6:  # ENDPOINT descriptor
            addr = raw[i + 2]
            attrs = raw[i + 3]
            if (attrs & 3) == 2:  # bulk transfer
                mps = struct.unpack_from("<H", raw, i + 4)[0] & 0x7FF
                if not mps:
                    mps = 512
                if addr & 0x80:
                    ep_in, ep_in_mps = addr, mps
                else:
                    ep_out, ep_out_mps = addr, mps
                if ep_in is not None and ep_out is not None:
                    return cur_iface, ep_in, ep_in_mps, ep_out, ep_out_mps
        i += blen
    raise UsbError("no PTP (class 6) interface with bulk IN/OUT endpoints found")


class _DeviceDescriptor(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8),
        ("bDescriptorType", ctypes.c_uint8),
        ("bcdUSB", ctypes.c_uint16),
        ("bDeviceClass", ctypes.c_uint8),
        ("bDeviceSubClass", ctypes.c_uint8),
        ("bDeviceProtocol", ctypes.c_uint8),
        ("bMaxPacketSize0", ctypes.c_uint8),
        ("idVendor", ctypes.c_uint16),
        ("idProduct", ctypes.c_uint16),
        ("bcdDevice", ctypes.c_uint16),
        ("iManufacturer", ctypes.c_uint8),
        ("iProduct", ctypes.c_uint8),
        ("iSerialNumber", ctypes.c_uint8),
        ("bNumConfigurations", ctypes.c_uint8),
    ]


def _load_libusb():
    env_path = os.environ.get("LIBUSB_PATH")
    candidates = [
        env_path,
        ctypes.util.find_library("usb-1.0"),
        "/opt/homebrew/lib/libusb-1.0.dylib",
        "/usr/local/lib/libusb-1.0.dylib",
        "libusb-1.0.so.0",
        "libusb-1.0.dylib",
        "libusb-1.0.dll",
    ]
    tried = []
    for name in candidates:
        if not name:
            continue
        try:
            lib = ctypes.CDLL(name)
            _bind_libusb(lib)
            return lib
        except OSError as exc:
            tried.append("%s: %s" % (name, exc))
    hint = "brew install libusb" if sys.platform == "darwin" else "apt install libusb-1.0-0"
    raise UsbError("libusb-1.0 not found (%s). Tried: %s" % (hint, "; ".join(tried)))


def _bind_libusb(lib):
    lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    lib.libusb_init.restype = ctypes.c_int
    lib.libusb_exit.argtypes = [ctypes.c_void_p]
    lib.libusb_exit.restype = None
    lib.libusb_get_device_list.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))]
    lib.libusb_get_device_list.restype = ctypes.c_ssize_t
    lib.libusb_free_device_list.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_int]
    lib.libusb_free_device_list.restype = None
    lib.libusb_get_device_descriptor.argtypes = [ctypes.c_void_p, ctypes.POINTER(_DeviceDescriptor)]
    lib.libusb_get_device_descriptor.restype = ctypes.c_int
    lib.libusb_open.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    lib.libusb_open.restype = ctypes.c_int
    lib.libusb_close.argtypes = [ctypes.c_void_p]
    lib.libusb_close.restype = None
    lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_claim_interface.restype = ctypes.c_int
    lib.libusb_release_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_release_interface.restype = ctypes.c_int
    lib.libusb_detach_kernel_driver.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_detach_kernel_driver.restype = ctypes.c_int
    lib.libusb_bulk_transfer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_ubyte,
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_int),
        ctypes.c_uint,
    ]
    lib.libusb_bulk_transfer.restype = ctypes.c_int
    lib.libusb_control_transfer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_ubyte,
        ctypes.c_ubyte,
        ctypes.c_uint16,
        ctypes.c_uint16,
        ctypes.c_void_p,
        ctypes.c_uint16,
        ctypes.c_uint,
    ]
    lib.libusb_control_transfer.restype = ctypes.c_int
    if hasattr(lib, "libusb_set_auto_detach_kernel_driver"):
        lib.libusb_set_auto_detach_kernel_driver.argtypes = [ctypes.c_void_p, ctypes.c_int]
        lib.libusb_set_auto_detach_kernel_driver.restype = ctypes.c_int


class _LibUsbTransport:
    def __init__(self, _connect=True):
        self.lib = None
        self.ctx = None
        self.handle = None
        self.iface = None
        self.claimed = False
        self.ep_in = None
        self.ep_in_mps = 512
        self.ep_out = None
        self.ep_out_mps = 512
        self.session_open = False
        self.txn = 0
        if _connect:
            self._open()

    def _open(self):
        lib = _load_libusb()
        self.lib = lib
        ctx = ctypes.c_void_p()
        rc = lib.libusb_init(ctypes.byref(ctx))
        if rc != 0:
            raise UsbError("libusb_init failed: %d" % rc)
        self.ctx = ctx

        try:
            handle = self._open_r8_device()
            self.handle = handle

            raw = ctypes.create_string_buffer(4096)
            n = lib.libusb_control_transfer(handle, 0x80, 0x06, 0x0200, 0, raw, 4096, 5000)
            if n < 0:
                raise UsbError("read USB config descriptor failed: %d" % n)
            self.iface, self.ep_in, self.ep_in_mps, self.ep_out, self.ep_out_mps = parse_ptp_interface(raw.raw[:n])

            if hasattr(lib, "libusb_set_auto_detach_kernel_driver"):
                lib.libusb_set_auto_detach_kernel_driver(handle, 1)
            lib.libusb_detach_kernel_driver(handle, self.iface)

            rc = lib.libusb_claim_interface(handle, self.iface)
            if rc == LIBUSB_ERROR_ACCESS and sys.platform == "darwin":
                subprocess.run(
                    ["killall", "PTPCamera", "ptpcamerad"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                time.sleep(0.3)
                rc = lib.libusb_claim_interface(handle, self.iface)
            if rc != 0:
                if rc == LIBUSB_ERROR_ACCESS:
                    raise UsbError("interface busy — close Photos, Image Capture, or EOS Utility and retry")
                raise UsbError("libusb_claim_interface(%d) failed: %d" % (self.iface, rc))
            self.claimed = True

            self.txn = 0
            code, _, _ = self._op_with_txn(PTP_OC_OPEN_SESSION, (1,), txn=0)
            if code == PTP_RC_DEVICE_BUSY:
                try:
                    self._op_with_txn(PTP_OC_CLOSE_SESSION, (), txn=0)
                except UsbError:
                    pass
                code, _, _ = self._op_with_txn(PTP_OC_OPEN_SESSION, (1,), txn=0)
            if code not in (PTP_RC_OK, PTP_RC_SESSION_ALREADY_OPEN):
                raise UsbError("OpenSession failed: 0x%04X" % code)
            self.session_open = True
        except Exception:
            self.close()
            raise

    def _open_r8_device(self):
        lib = self.lib
        lst = ctypes.POINTER(ctypes.c_void_p)()
        n = lib.libusb_get_device_list(self.ctx, ctypes.byref(lst))
        if n < 0:
            raise UsbError("libusb_get_device_list failed: %d" % n)
        try:
            for i in range(n):
                dev = lst[i]
                desc = _DeviceDescriptor()
                if lib.libusb_get_device_descriptor(dev, ctypes.byref(desc)) != 0:
                    continue
                if desc.idVendor == CANON_VID and desc.idProduct == EOS_R8_PID:
                    handle = ctypes.c_void_p()
                    rc = lib.libusb_open(dev, ctypes.byref(handle))
                    if rc != 0:
                        if rc == LIBUSB_ERROR_ACCESS:
                            raise UsbError(
                                "cannot open EOS R8 (access denied) — close Photos, Image Capture, or EOS Utility"
                            )
                        raise UsbError("libusb_open failed: %d" % rc)
                    return handle
        finally:
            lib.libusb_free_device_list(lst, 1)
        raise UsbError("no EOS R8 on USB")

    def _bulk_out(self, data, timeout=15000):
        buf = ctypes.create_string_buffer(data, len(data)) if data else ctypes.create_string_buffer(1)
        sent = ctypes.c_int(0)
        rc = self.lib.libusb_bulk_transfer(
            self.handle, self.ep_out, buf, len(data), ctypes.byref(sent), timeout
        )
        if rc != 0:
            raise UsbError("bulk OUT failed: %d" % rc)
        return sent.value

    def _bulk_in(self, length, timeout=15000):
        buf = ctypes.create_string_buffer(length)
        got = ctypes.c_int(0)
        rc = self.lib.libusb_bulk_transfer(
            self.handle, self.ep_in, buf, length, ctypes.byref(got), timeout
        )
        if rc != 0:
            raise UsbError("bulk IN failed: %d" % rc)
        return buf.raw[:got.value]

    def _write(self, payload, timeout=15000):
        off = 0
        while off < len(payload):
            sent = self._bulk_out(payload[off:], timeout)
            if sent <= 0:
                raise UsbError("bulk OUT stalled at %d of %d bytes" % (off, len(payload)))
            off += sent
        # Exact multiple of wMaxPacketSize requires a terminating ZLP in PTP bulk transport.
        if payload and len(payload) % self.ep_out_mps == 0:
            self._bulk_out(b"", timeout)

    def _read_container(self, timeout=15000):
        # Always request a multiple of ep_in_mps to avoid LIBUSB_ERROR_OVERFLOW (-8).
        first = b""
        for _ in range(5):
            first = self._bulk_in(self.ep_in_mps, timeout)
            if first:
                break
        if not first:
            raise UsbError("bulk IN returned 0 bytes")
        buf = bytearray(first)
        while len(buf) < 12:
            part = self._bulk_in(self.ep_in_mps, timeout)
            if not part:
                raise UsbError("bulk IN ended inside PTP header (%d bytes)" % len(buf))
            buf.extend(part)
        length, kind, rcode, rtxn = struct.unpack_from("<IHHI", buf, 0)
        if length < 12:
            raise UsbError("bad PTP container length %d" % length)
        while len(buf) < length:
            rem = length - len(buf)
            req = min(65536, ((rem + self.ep_in_mps - 1) // self.ep_in_mps) * self.ep_in_mps)
            part = self._bulk_in(req, timeout)
            if not part:
                raise UsbError("bulk IN ended early (%d of %d bytes)" % (len(buf), length))
            buf.extend(part)
        return kind, rcode, rtxn, bytes(buf[12:length])

    def _op_with_txn(self, code, params=(), data=None, read=False, txn=0, timeout=15000):
        pbody = b"".join(struct.pack("<I", p & 0xFFFFFFFF) for p in params)
        self._write(ptp_container(PTP_TYPE_COMMAND, code, txn, pbody), timeout)
        if data is not None:
            self._write(ptp_container(PTP_TYPE_DATA, code, txn, data), timeout)
        received = bytearray()
        while True:
            kind, rcode, rtxn, body = self._read_container(timeout)
            if kind == PTP_TYPE_EVENT:
                continue
            if rtxn != txn:
                raise UsbError("PTP transaction mismatch: got %d, want %d" % (rtxn, txn))
            if kind == PTP_TYPE_DATA:
                received.extend(body)
                continue
            if kind == PTP_TYPE_RESPONSE:
                nparams = len(body) // 4
                rparams = list(struct.unpack("<%dI" % nparams, body[:nparams * 4])) if nparams else []
                return rcode, rparams, bytes(received)
            raise UsbError("unexpected PTP container type %d" % kind)

    def op(self, code, params=(), data=None, read=False, timeout=15000):
        self.txn += 1
        return self._op_with_txn(code, params=params, data=data, read=read, txn=self.txn, timeout=timeout)

    def close(self):
        if self.session_open and self.handle and self.lib:
            try:
                self._op_with_txn(PTP_OC_CLOSE_SESSION, (), txn=0, timeout=2000)
            except Exception:
                pass
        self.session_open = False
        if self.handle and self.lib:
            if self.claimed and self.iface is not None:
                try:
                    self.lib.libusb_release_interface(self.handle, self.iface)
                except Exception:
                    pass
            try:
                self.lib.libusb_close(self.handle)
            except Exception:
                pass
        self.claimed = False
        self.handle = None
        if self.ctx and self.lib:
            try:
                self.lib.libusb_exit(self.ctx)
            except Exception:
                pass
        self.ctx = None


class _WpdTransport:
    MTP = "{4D545058-1A2E-4106-A357-771E0819FC56}"
    COMMON = "{F0422A9C-5DC8-4440-B5BD-5DF28835658A}"

    def __init__(self):
        import comtypes
        import comtypes.client
        from comtypes import GUID

        comtypes.client.GetModule("PortableDeviceApi.dll")
        comtypes.client.GetModule("PortableDeviceTypes.dll")
        import comtypes.gen.PortableDeviceApiLib as api
        import comtypes.gen.PortableDeviceTypesLib as types

        self._comtypes = comtypes
        self._GUID = GUID
        self._api = api
        self._types = types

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
        client = self._values()
        client.SetStringValue(self._key(2, "{204D9F0C-2292-4080-9F42-40664E70F859}"), "r8usb")
        self.dev.Open(found[0], client)

    def _key(self, pid, fmt=None):
        k = self._api._tagpropertykey()
        k.fmtid, k.pid = self._GUID(fmt or self.MTP), pid
        return ctypes.pointer(k)

    def _values(self):
        return self._comtypes.client.CreateObject(
            self._types.PortableDeviceValues, interface=self._api.IPortableDeviceValues
        )

    def _send(self, pid, fill):
        v = self._values()
        v.SetGuidValue(self._key(1001, self.COMMON), ctypes.pointer(self._GUID(self.MTP)))
        v.SetUnsignedIntegerValue(self._key(1002, self.COMMON), pid)
        fill(v)
        r = self.dev.SendCommand(0, v)
        hr = r.GetErrorValue(self._key(1003, self.COMMON))
        if hr:
            raise UsbError("driver error 0x%08X" % (hr & 0xFFFFFFFF))
        return r

    def _response(self, r):
        code = r.GetUnsignedIntegerValue(self._key(1003))
        out = []
        try:
            col = r.GetIPortableDevicePropVariantCollectionValue(self._key(1004))
            n = ctypes.c_ulong(0)
            col.GetCount(ctypes.pointer(n))
            for i in range(n.value):
                pv = self._api.tag_inner_PROPVARIANT()
                col.GetAt(i, ctypes.pointer(pv))
                out.append(ctypes.c_uint32.from_address(ctypes.addressof(pv) + 8).value)
        except self._comtypes.COMError:
            pass
        return code, out

    def op(self, code, params=(), data=None, read=False):
        def fill(v):
            v.SetUnsignedIntegerValue(self._key(1001), code)
            col = self._comtypes.client.CreateObject(
                self._types.PortableDevicePropVariantCollection,
                interface=self._api.IPortableDevicePropVariantCollection,
            )
            for p in params:
                pv = self._api.tag_inner_PROPVARIANT()
                ctypes.c_uint16.from_address(ctypes.addressof(pv)).value = 19  # VT_UI4
                ctypes.c_uint32.from_address(ctypes.addressof(pv) + 8).value = p & 0xFFFFFFFF
                col.Add(ctypes.pointer(pv))
            v.SetIPortableDevicePropVariantCollectionValue(self._key(1002), col)
            if data is not None:
                v.SetUnsignedLargeIntegerValue(self._key(1007), len(data))

        got = b""
        if data is None and not read:
            return self._response(self._send(12, fill)) + (got,)
        r = self._send(14 if data is not None else 13, fill)
        ctx = r.GetStringValue(self._key(1006))
        end = lambda v: v.SetStringValue(self._key(1006), ctx)
        try:
            if data is not None:
                def body(v):
                    end(v)
                    buf = (ctypes.c_ubyte * len(data)).from_buffer_copy(data)
                    v.SetUnsignedIntegerValue(self._key(1010), len(data))
                    v.SetBufferValue(self._key(1012), buf, len(data))
                self._send(16, body)
            else:
                total = r.GetUnsignedLargeIntegerValue(self._key(1007))
                while len(got) < total:
                    n = min(total - len(got), CHUNK)

                    def body(v):
                        end(v)
                        v.SetUnsignedIntegerValue(self._key(1008), n)
                        v.SetBufferValue(self._key(1012), (ctypes.c_ubyte * n)(), n)

                    b = self._send(15, body)
                    ptr, size = b.GetBufferValue(self._key(1012))
                    part = ctypes.string_at(ptr, min(size, b.GetUnsignedIntegerValue(self._key(1009))))
                    if not part:
                        break
                    got += part
        finally:
            done = self._send(17, end)
        return self._response(done) + (got,)

    def close(self):
        if getattr(self, "dev", None) is not None:
            try:
                self.dev.Close()
            except Exception:
                pass
            self.dev = None


class Camera:
    def __init__(self, transport=None):
        self._transport = None
        self.ready = False
        if transport is not None:
            self._transport = transport
        else:
            self._open()

    def _open(self):
        self.close()
        self.ready = False
        self._transport = _WpdTransport() if _use_wpd() else _LibUsbTransport()

    def close(self):
        if self._transport is not None:
            try:
                self._transport.close()
            finally:
                self._transport = None
        self.ready = False

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def op(self, code, params=(), data=None, read=False):
        return self._transport.op(code, params=params, data=data, read=read)

    def commands(self):
        d = self.op(PTP_OC_GET_DEVICE_INFO, read=True)[2]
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
        if code != PTP_RC_OK:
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
        self.close()
        end = time.time() + wait
        time.sleep(3)
        while time.time() < end:
            try:
                self._open()
                now = self.ml(STATUS)[0][4]
                if now < up:
                    return "restarted, up %d s" % (now // 1000)
            except Exception:
                self.close()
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


def _hexdump(base, data):
    lines = []
    for off in range(0, len(data), 16):
        chunk = data[off:off + 16]
        hexpart = " ".join("%02X" % b for b in chunk)
        ascpart = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append("0x%08X: %-47s  %s" % (base + off, hexpart, ascpart))
    return "\n".join(lines)


def main(a):
    if a[0] in ("help", "-h", "--help"):
        print(__doc__)
        return
    cam = Camera()
    try:
        if a[0] == "info":
            code, _, d = cam.op(PTP_OC_GET_DEVICE_INFO, read=True)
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
            cam.path(a[1])
            print(cam.ml(DIR, read=True)[1].split(b"\0")[0].decode("ascii", "replace"))
        elif a[0] == "get":
            d = cam.get(a[1])
            open(a[2], "wb").write(d)
            print(len(d), "bytes")
        elif a[0] == "put":
            d = open(a[1], "rb").read()
            cam.put(a[2], d)
            print("ok" if cam.get(a[2]) == d else "MISMATCH")
        elif a[0] == "peek":
            addr, size = int(a[1], 0), int(a[2], 0)
            print(_hexdump(addr, cam.peek(addr, size)))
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
    finally:
        cam.close()


if __name__ == "__main__":
    main(sys.argv[1:] or ["help"])
