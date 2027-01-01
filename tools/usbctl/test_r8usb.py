"""Offline unit tests for tools/usbctl/r8usb.py (libusb backend, descriptor parsing, guards)."""
import struct
import sys

import r8usb


def _if_desc(iface_num, iface_class, num_eps=2):
    return struct.pack("<BBBBBBBBB", 9, 4, iface_num, 0, num_eps, iface_class, 1, 1, 0)


def _ep_desc(addr, attrs, mps):
    return struct.pack("<BBBBHB", 7, 5, addr, attrs, mps, 0)


def test_parse_ptp_interface():
    # USB 2.0 High-Speed (512 B)
    cfg_usb2 = _if_desc(0, 6) + _ep_desc(0x81, 2, 512) + _ep_desc(0x02, 2, 512) + _ep_desc(0x83, 3, 64)
    assert r8usb.parse_ptp_interface(cfg_usb2) == (0, 0x81, 512, 0x02, 512)

    # USB 3.x SuperSpeed (1024 B)
    cfg_usb3 = _if_desc(1, 6) + _ep_desc(0x81, 2, 1024) + _ep_desc(0x02, 2, 1024)
    assert r8usb.parse_ptp_interface(cfg_usb3) == (1, 0x81, 1024, 0x02, 1024)

    # Multi-interface: class 6 followed by class 3 (HID) must keep class 6
    cfg_multi = (
        _if_desc(0, 6)
        + _ep_desc(0x81, 2, 512)
        + _ep_desc(0x02, 2, 512)
        + _if_desc(1, 3, 1)
        + _ep_desc(0x84, 2, 64)
        + _ep_desc(0x05, 2, 64)
    )
    assert r8usb.parse_ptp_interface(cfg_multi) == (0, 0x81, 512, 0x02, 512)


class _MockLibUsb(r8usb._LibUsbTransport):
    def __init__(self, mps=512):
        super().__init__(_connect=False)
        self.ep_in_mps = mps
        self.ep_out_mps = mps
        self.out_calls = []
        self.in_queue = []

    def _bulk_out(self, data, timeout=15000):
        self.out_calls.append(bytes(data))
        return len(data)

    def _bulk_in(self, length, timeout=15000):
        assert length % self.ep_in_mps == 0, "bulk IN size %d not multiple of MPS %d" % (length, self.ep_in_mps)
        assert self.in_queue, "unexpected bulk IN read"
        return self.in_queue.pop(0)


def test_command_only():
    t = _MockLibUsb(512)
    t.in_queue = [r8usb.ptp_container(r8usb.PTP_TYPE_RESPONSE, 0x2001, 1)]
    rc, params, data = t.op(0x9114, (1,))
    assert rc == 0x2001 and params == [] and data == b""
    assert t.out_calls == [r8usb.ptp_container(r8usb.PTP_TYPE_COMMAND, 0x9114, 1, struct.pack("<I", 1))]


def test_data_out_exact_mps_sends_zlp():
    t = _MockLibUsb(64)
    payload = b"A" * (64 - 12)  # container length == 64 == exact multiple of MPS
    t.in_queue = [r8usb.ptp_container(r8usb.PTP_TYPE_RESPONSE, 0x2001, 1)]
    rc, _, _ = t.op(r8usb.OP, (r8usb.WRITE, 0), data=payload)
    assert rc == 0x2001
    assert len(t.out_calls) == 3
    assert len(t.out_calls[1]) == 64
    assert t.out_calls[2] == b"", "expected terminating ZLP"


def test_data_in_multipacket_zlp_and_event():
    t = _MockLibUsb(64)
    body = bytes(range(150))  # total container = 162 bytes
    data_container = r8usb.ptp_container(r8usb.PTP_TYPE_DATA, r8usb.OP, 1, body)
    ev_container = r8usb.ptp_container(r8usb.PTP_TYPE_EVENT, 0x4002, 0, struct.pack("<I", 0x99))
    resp_container = r8usb.ptp_container(r8usb.PTP_TYPE_RESPONSE, 0x2001, 1, struct.pack("<II", 150, 42))
    t.in_queue = [
        b"",  # stray leading ZLP
        data_container[:64],
        data_container[64:128],
        data_container[128:],
        ev_container,
        resp_container,
    ]
    rc, params, got = t.op(r8usb.OP, (r8usb.READ, 0, 150), read=True)
    assert rc == 0x2001
    assert params == [150, 42]
    assert got == body


def _make_devinfo(ops):
    # Standard header (8 bytes) + manufacturer string len (1 byte = 0) + vendor ext desc (2 bytes = 0) + ops
    return bytes(8) + b"\x00" + b"\x00\x00" + struct.pack("<I", len(ops)) + struct.pack("<%dH" % len(ops), *ops)


def test_ml_guard_blocks_before_usbctl_loaded():
    sent = []

    class FakeTransport:
        def op(self, code, params=(), data=None, read=False):
            sent.append(code)
            if code == r8usb.PTP_OC_GET_DEVICE_INFO:
                return 0x2001, [], _make_devinfo([0x1001, 0x1002])
            raise AssertionError("must not send 0x%04X when usbctl is absent" % code)

        def close(self):
            pass

    cam = r8usb.Camera(transport=FakeTransport())
    try:
        cam.ml(r8usb.STATUS)
        raise AssertionError("expected UsbError")
    except r8usb.UsbError as exc:
        assert "not loaded" in str(exc)
    assert sent == [r8usb.PTP_OC_GET_DEVICE_INFO]


def test_restart_closes_old_transport_and_reports_seconds():
    closed = []
    status_calls = [0]

    class FakeTransport:
        def __init__(self, tag):
            self.tag = tag

        def op(self, code, params=(), data=None, read=False):
            if code == r8usb.PTP_OC_GET_DEVICE_INFO:
                return 0x2001, [], _make_devinfo([0x1001, r8usb.OP])
            if code == r8usb.OP and params[0] == r8usb.STATUS:
                status_calls[0] += 1
                up_ms = 50000 if status_calls[0] == 1 else 8400
                return 0x2001, [8, 0, 50, 0, up_ms], b""
            return 0x2001, [], b""

        def close(self):
            closed.append(self.tag)

    orig_sleep = r8usb.time.sleep
    orig_open = r8usb.Camera._open
    try:
        r8usb.time.sleep = lambda _s: None
        cam = r8usb.Camera(transport=FakeTransport("old"))

        def fake_open(self):
            self.close()
            self.ready = False
            self._transport = FakeTransport("new")

        r8usb.Camera._open = fake_open
        msg = cam.restart(wait=5)
        assert closed == ["old"], "expected old transport closed, got %r" % (closed,)
        assert msg == "restarted, up 8 s", msg
    finally:
        r8usb.time.sleep = orig_sleep
        r8usb.Camera._open = orig_open


def test_libusb_loads_on_macos():
    if sys.platform == "darwin":
        lib = r8usb._load_libusb()
        assert lib is not None


if __name__ == "__main__":
    test_parse_ptp_interface()
    test_command_only()
    test_data_out_exact_mps_sends_zlp()
    test_data_in_multipacket_zlp_and_event()
    test_ml_guard_blocks_before_usbctl_loaded()
    test_restart_closes_old_transport_and_reports_seconds()
    test_libusb_loads_on_macos()
    print("r8usb tests ok")
