#!/usr/bin/env python3
"""Set Magic Lantern / Canon BOOTDISK and EOS_DEVELOP flags on an ExFAT SD card.

Matches Magic Lantern src/bootflags.c (exFAT Main + Backup VBR + VBRChecksum).
Does not modify any files or partition contents; only updates the VBR boot flags
and recomputes the mandatory ExFAT sector-11 / sector-23 VBR checksums.
"""

import argparse
import os
import re
import stat
import struct
import subprocess
import sys

SECTOR_SIZE = 512
VBR_SECTORS = 12
VBR_SIZE = SECTOR_SIZE * VBR_SECTORS
TOTAL_SIZE = VBR_SIZE * 2

OFF_BOOTDISK = 122      # 0x7A
OFF_EOS_DEVELOP = 130   # 0x82
BOOTDISK_MAGIC = b"BOOTDISK"
EOS_DEV_MAGIC = b"EOS_DEVELOP"


def exfat_vbr_checksum(region: bytes) -> int:
    """Compute ExFAT VBRChecksum over sectors 0..10 (5632 bytes), matching bootflags.c."""
    if len(region) < SECTOR_SIZE * 11:
        raise ValueError(f"Expected >= {SECTOR_SIZE * 11} bytes, got {len(region)}")
    csum = 0
    for idx in range(SECTOR_SIZE * 11):
        if idx in (106, 107, 112):
            continue
        csum = (((csum << 31) & 0xFFFFFFFF) | (csum >> 1)) + region[idx]
        csum &= 0xFFFFFFFF
    return csum


def parse_diskutil_info(dev_path: str) -> dict:
    """Query macOS diskutil info for a /dev/disk* node."""
    out = subprocess.check_output(["diskutil", "info", dev_path], text=True)
    info = {}
    for line in out.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            info[k.strip()] = v.strip()
    return info


def normalize_macos_dev(target: str):
    """Return (is_dev, diskutil_dev, raw_dev) for a target path."""
    m = re.fullmatch(r"/dev/r?(disk\d+s\d+)", target)
    if m:
        name = m.group(1)
        return True, f"/dev/{name}", f"/dev/r{name}"
    if target.startswith("/dev/"):
        raise SystemExit(
            f"Refusing ambiguous device path {target!r}; pass a partition like /dev/disk4s1."
        )
    return False, target, target


def inspect_vbr(buf: bytes) -> list:
    """Validate ExFAT Main and Backup VBR signatures and report flag/checksum state."""
    if len(buf) < TOTAL_SIZE:
        raise ValueError(f"Read {len(buf)} bytes, expected {TOTAL_SIZE}")

    results = []
    for label, base in (("Main VBR", 0), ("Backup VBR", VBR_SIZE)):
        vbr = buf[base : base + VBR_SIZE]
        if vbr[3:11] != b"EXFAT   ":
            raise ValueError(f"{label}: missing 'EXFAT   ' signature (got {vbr[3:11]!r})")
        if vbr[510:512] != b"\x55\xAA":
            raise ValueError(f"{label}: missing 0x55AA boot signature (got {vbr[510:512].hex()})")

        expected_sum = exfat_vbr_checksum(vbr)
        sec11 = vbr[SECTOR_SIZE * 11 : VBR_SIZE]
        stored_words = struct.unpack("<128I", sec11)
        sum_ok = all(w == expected_sum for w in stored_words)
        bootdisk_bytes = vbr[OFF_BOOTDISK : OFF_BOOTDISK + len(BOOTDISK_MAGIC)]
        eos_dev_bytes = vbr[OFF_EOS_DEVELOP : OFF_EOS_DEVELOP + len(EOS_DEV_MAGIC)]

        results.append(
            {
                "label": label,
                "base": base,
                "bootdisk": bootdisk_bytes == BOOTDISK_MAGIC,
                "eos_develop": eos_dev_bytes == EOS_DEV_MAGIC,
                "bootdisk_raw": bootdisk_bytes,
                "eos_develop_raw": eos_dev_bytes,
                "expected_sum": expected_sum,
                "stored_sum": stored_words[0],
                "sum_ok": sum_ok,
            }
        )
    return results


def patch_vbr(buf: bytearray) -> bytes:
    """Write BOOTDISK, EOS_DEVELOP, and updated checksums into Main and Backup VBR."""
    out = bytearray(buf)
    for base in (0, VBR_SIZE):
        out[base + OFF_BOOTDISK : base + OFF_BOOTDISK + len(BOOTDISK_MAGIC)] = BOOTDISK_MAGIC
        out[base + OFF_EOS_DEVELOP : base + OFF_EOS_DEVELOP + len(EOS_DEV_MAGIC)] = EOS_DEV_MAGIC
        csum = exfat_vbr_checksum(out[base : base + VBR_SIZE])
        sec11 = struct.pack("<I", csum) * 128
        out[base + SECTOR_SIZE * 11 : base + VBR_SIZE] = sec11
    return bytes(out)


def print_status(prefix: str, status: list) -> None:
    for item in status:
        print(
            f"[{prefix}] {item['label']}: "
            f"BOOTDISK={'YES' if item['bootdisk'] else 'NO'} "
            f"EOS_DEVELOP={'YES' if item['eos_develop'] else 'NO'} "
            f"checksum={'OK' if item['sum_ok'] else 'BAD'} "
            f"(0x{item['stored_sum']:08x} vs expected 0x{item['expected_sum']:08x})"
        )


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Check or set Canon ExFAT BOOTDISK + EOS_DEVELOP flags safely."
    )
    ap.add_argument("target", help="ExFAT partition (e.g. /dev/disk4s1) or VBR image file")
    ap.add_argument("--check", action="store_true", help="Read-only check; do not modify")
    ap.add_argument("--eject", action="store_true", help="Eject whole disk after verifying")
    args = ap.parse_args()

    is_dev, diskutil_dev, raw_path = normalize_macos_dev(args.target)
    whole_disk = None
    unmounted = False
    ok = False

    if is_dev:
        if os.geteuid() != 0:
            print("Error: reading/writing raw /dev/rdisk* on macOS requires sudo.", file=sys.stderr)
            return 1
        info = parse_diskutil_info(diskutil_dev)
        removable = info.get("Removable Media", "")
        fs_type = info.get("File System Personality", "")
        whole_id = info.get("Part of Whole", "")
        if removable != "Removable":
            print(
                f"Refusing {diskutil_dev}: Removable Media is {removable!r} (expected 'Removable').",
                file=sys.stderr,
            )
            return 1
        if fs_type != "ExFAT":
            print(
                f"Refusing {diskutil_dev}: File System is {fs_type!r} (expected 'ExFAT').",
                file=sys.stderr,
            )
            return 1
        whole_disk = f"/dev/{whole_id}" if whole_id else None
        subprocess.run(["diskutil", "unmount", diskutil_dev], check=True)
        unmounted = True
    elif not os.path.exists(raw_path):
        print(f"Error: target not found: {raw_path}", file=sys.stderr)
        return 1
    else:
        st = os.stat(raw_path)
        if (stat.S_ISBLK(st.st_mode) or stat.S_ISCHR(st.st_mode)) and os.geteuid() != 0:
            print("Error: device target requires sudo.", file=sys.stderr)
            return 1

    try:
        mode = os.O_RDONLY if args.check else os.O_RDWR
        fd = os.open(raw_path, mode)
        try:
            buf = os.read(fd, TOTAL_SIZE)
            status = inspect_vbr(buf)
            print_status("BEFORE", status)

            if args.check:
                all_set = all(s["bootdisk"] and s["eos_develop"] and s["sum_ok"] for s in status)
                print(f"[CHECK] status={'OK' if all_set else 'NOT_BOOTABLE'}")
                ok = True
                return 0 if all_set else 2

            patched = patch_vbr(bytearray(buf))
            os.lseek(fd, 0, os.SEEK_SET)
            written = os.write(fd, patched)
            if written != TOTAL_SIZE:
                raise IOError(f"Short write: {written} != {TOTAL_SIZE}")
            os.fsync(fd)

            os.lseek(fd, 0, os.SEEK_SET)
            verify_buf = os.read(fd, TOTAL_SIZE)
            after = inspect_vbr(verify_buf)
            print_status("AFTER", after)
            if not all(s["bootdisk"] and s["eos_develop"] and s["sum_ok"] for s in after):
                raise RuntimeError("Post-write verification failed!")
            print("[OK] ExFAT Main + Backup VBR updated and verified.")
            ok = True
        finally:
            os.close(fd)
    finally:
        if unmounted:
            if args.eject and ok and whole_disk:
                subprocess.run(["diskutil", "eject", whole_disk], check=True)
                print(f"[OK] Safely ejected {whole_disk}.")
            else:
                subprocess.run(["diskutil", "mount", diskutil_dev], check=False)

    return 0


if __name__ == "__main__":
    sys.exit(main())
