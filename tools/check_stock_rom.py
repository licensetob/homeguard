#!/usr/bin/env python3
"""
Pre-flash safety & integrity inspector for CMCC-V2 (MSC313E 8 MiB)
and Huawei G55MI-A (XM72050300 / GK7205V300 16 MiB) NOR flash images.

Usage:
  python3 tools/check_stock_rom.py <image.bin>
"""

import argparse
import hashlib
import os
import struct
import sys
import zlib

FLASH_8M = 8 * 1024 * 1024
FLASH_16M = 16 * 1024 * 1024
ENV_OFFSET = 0x40000
ENV_SIZE = 0x10000
FW_OFFSET = 0x50000
UIMAGE_MAGIC = 0x27051956


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def inspect_uboot_env(buf: bytes) -> tuple[bool, dict[str, str]]:
    if len(buf) != ENV_SIZE:
        return False, {}
    stored_crc = struct.unpack_from("<I", buf, 0)[0]
    calc_crc = zlib.crc32(buf[4:]) & 0xFFFFFFFF
    if stored_crc != calc_crc:
        return False, {}
    vars_dict = {}
    pos = 4
    while pos < len(buf):
        if buf[pos] == 0:
            break
        end = buf.find(b"\x00", pos)
        if end == -1 or end == pos:
            break
        entry = buf[pos:end].decode("utf-8", errors="replace")
        if "=" in entry:
            k, v = entry.split("=", 1)
            vars_dict[k] = v
        pos = end + 1
    return True, vars_dict


def detect_goke_otp_uboot(data: bytes) -> list[str]:
    markers = []
    boot = data[:ENV_OFFSET]
    if boot[:4] == b"MBSB":
        markers.append("MBSB signed/encrypted stock bootloader header at 0x000000")
    for needle, label in [
        (b"write rootkey", "OTP rootkey write logic"),
        (b"enable secure boot", "OTP secure boot lock"),
        (b"secboot_disable_jtag", "OTP JTAG disable"),
        (b"HiBurn", "Huawei/Hisilicon stock SPL/U-Boot"),
        (b"Huawei", "Huawei bootloader string"),
    ]:
        if needle in boot:
            markers.append(label)
    header_window = data[: min(len(data), 0x300000)]
    for needle, label in [
        (b"Huawei Code Signing Certificate Authority", "Huawei Code Signing Certificate chain"),
        (b"Huawei Root CA", "Huawei Root CA signature"),
    ]:
        if needle in header_window:
            markers.append(label)
    return markers


def main() -> int:
    parser = argparse.ArgumentParser(description="Inspect SPI NOR dump or OpenIPC ROM image before flashing")
    parser.add_argument("image", help="Path to 8 MiB or 16 MiB SPI NOR image (.bin)")
    parser.add_argument(
        "--expect-openipc",
        action="store_true",
        help="Fail with non-zero exit if image lacks valid OpenIPC layout or contains OTP markers",
    )
    args = parser.parse_args()

    if not os.path.isfile(args.image):
        print(f"ERROR: file not found: {args.image}", file=sys.stderr)
        return 2

    with open(args.image, "rb") as f:
        data = f.read()

    size = len(data)
    digest = sha256_file(args.image)
    print(f"File   : {args.image}")
    print(f"Size   : {size} bytes ({size / (1024 * 1024):.2f} MiB)")
    print(f"SHA256 : {digest}")

    if size == FLASH_8M:
        print("Type   : 8 MiB NOR image (CMCC-V2 / MSC313E class)")
    elif size == FLASH_16M:
        print("Type   : 16 MiB NOR image (G55MI-A / ZB25VQ128 class)")
    else:
        print(f"WARNING: Unexpected image size ({size} bytes; expected 8 MiB or 16 MiB)")

    otp_markers = detect_goke_otp_uboot(data)
    if otp_markers:
        print("\n[DANGER] Stock Huawei/OTP-locking bootloader detected in first 256 KiB:")
        for m in otp_markers:
            print(f"  - {m}")
        print("STOP: Do NOT power a fresh GK7205V300 with this stock flash content! It will permanently lock OTP.")

    if size == FLASH_16M and b"BoardCfg_DevID" in data:
        print("[INFO] Stock Huawei rootfs/app partition signature found.")

    env_ok = False
    if len(data) >= FW_OFFSET:
        env_ok, env_vars = inspect_uboot_env(data[ENV_OFFSET : ENV_OFFSET + ENV_SIZE])
        if env_ok:
            print("\n[OK] OpenIPC U-Boot environment at 0x040000 CRC32 valid:")
            for k in ("soc", "vendor", "totalmem", "osmem", "mtdparts", "sensor", "wlandev", "fwsize"):
                if k in env_vars:
                    print(f"  {k}={env_vars[k]}")
        else:
            print("\n[WARN] U-Boot env at 0x040000 has no valid CRC32 (stock dump or uninitialized env).")

    uimage_ok = False
    if len(data) >= FW_OFFSET + 64:
        magic, _hcrc, _ts, ksize, _load, _ep, _dcrc = struct.unpack_from(">IIIIIII", data, FW_OFFSET)
        kname = data[FW_OFFSET + 32 : FW_OFFSET + 64].split(b"\x00", 1)[0].decode("ascii", "replace")
        if magic == UIMAGE_MAGIC:
            uimage_ok = True
            print(f"\n[OK] uImage @ 0x050000: '{kname}', payload={ksize} bytes")
        else:
            print(f"\n[INFO] No uImage magic at 0x050000 (found 0x{magic:08x}).")

    hsqs_offsets = []
    pos = 0
    while True:
        idx = data.find(b"hsqs", pos)
        if idx == -1:
            break
        hsqs_offsets.append(idx)
        pos = idx + 4

    if hsqs_offsets:
        print("\nSquashFS superblocks found:")
        for off in hsqs_offsets:
            inodes, bytes_used = (
                struct.unpack_from("<I", data, off + 4)[0],
                struct.unpack_from("<Q", data, off + 40)[0],
            )
            print(f"  - offset 0x{off:06x}: inodes={inodes}, size={bytes_used} bytes")

    if otp_markers:
        return 10
    if args.expect_openipc:
        if size not in (FLASH_8M, FLASH_16M) or not uimage_ok or not hsqs_offsets:
            print("[FAIL] --expect-openipc failed: invalid image size, missing uImage, or missing SquashFS.", file=sys.stderr)
            return 11
        if size == FLASH_16M and not env_ok:
            print("[FAIL] --expect-openipc failed: 16 MiB image lacks valid OpenIPC U-Boot env at 0x040000.", file=sys.stderr)
            return 11
    return 0


if __name__ == "__main__":
    sys.exit(main())
