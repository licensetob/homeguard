#!/usr/bin/env python3
"""Build OpenIPC firmware for Xiaomi MJSXJ09CM (2025 IPC029B03 revision).

Hardware:
  SoC   : SigmaStar SSC323 (I6B0 / infinity6b0, 64MB internal DDR2)
  Flash : cFeon/ESMT EN25QX128A-104HIP (16 MiB 3.3V SPI NOR, SOP-8 wide)
  Sensor: SmartSens SC3338 (I2C1 0x60, 2304x1296)
  Wi-Fi : SigmaStar SSW101B (USB 1b20:8888, reset GPIO 14)

IMPORTANT:
  This repo NEVER ships proprietary Xiaomi bootloaders or factory partitions.
  Each user must dump their own 16 MiB stock flash twice, verify SHA-256 match,
  and pass it via --stock so boot (0x000000..0x04efff) and factory
  (0xfe0000..0xffffff, containing unique mac/did/key) are preserved verbatim.
  Use --overlay-only to produce sanitized split artifacts without stock data.
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import tarfile
import tempfile
import urllib.request
import zlib

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
OVERLAY_DIR = os.path.join(BASE_DIR, "rootfs_overlay")

OPENIPC_TGZ_URL = (
    "https://github.com/OpenIPC/builder/releases/download/latest/"
    "ssc333_lite_tp-link-tapo-c210-v2-nor-split.tgz"
)

FLASH_SIZE = 16 * 1024 * 1024  # 16 MiB
VENDOR_ENV_OFFSET = 0x04F000
VENDOR_ENV_SIZE = 0x1000
KERNEL_OFFSET = 0x050000
KERNEL_MAX = 0x200000          # 2048 KiB
ROOTFS_OFFSET = 0x250000
ROOTFS_MAX = 0x760000          # 7552 KiB
ROOTFS_DATA_OFFSET = 0x9B0000
ROOTFS_DATA_SIZE = 0x620000    # 6272 KiB
MTD4_ENV_OFFSET = 0xFD0000
MTD4_ENV_SIZE = 0x10000        # 64 KiB
FACTORY_OFFSET = 0xFE0000
FACTORY_SIZE = 0x20000         # 128 KiB

UIMAGE_MAGIC = 0x27051956

SSW101B_HANDLER = '''if [ "$1" = "ssw101b-mjsxj09cm-b03" ]; then
\t# MJSXJ09CM (IPC029B03): GPIO 14 powers/resets SSW101B USB Wi-Fi
\tset_gpio 14 0
\tset_gpio 14 1
\tsleep 2
\tmodprobe ssw101b_wifi_usb || exit 1
\ti=0
\twhile [ ! -e /sys/class/net/wlan0 ] && [ $i -lt 15 ]; do
\t\tsleep 1
\t\ti=$((i + 1))
\tdone
\t[ -e /sys/class/net/wlan0 ] || exit 1
\tfactory=$(awk -F: '/"(factory|FACTORY)"/ {print $1}' /proc/mtd)
\tmac=$([ -n "$factory" ] && tr '\\0' '\\n' < "/dev/$factory" | sed -n 's/^mac=//p' | head -n 1)
\tif [ -n "$mac" ]; then
\t\tip link set dev wlan0 address "$mac" 2>/dev/null || true
\tfi
\tiwpriv wlan0 fwcmd cfo,1 2>/dev/null || true
\texit 0
fi
'''


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def encode_uboot_env(kv: list[tuple[str, str]], size: int) -> bytes:
    payload = b"".join(f"{k}={v}\x00".encode("ascii") for k, v in kv) + b"\x00"
    if len(payload) > size - 4:
        raise ValueError(f"U-Boot env too large: {len(payload)} > {size - 4}")
    body = payload.ljust(size - 4, b"\x00")
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return struct.pack("<I", crc) + body


def parse_uboot_env(buf: bytes) -> list[tuple[str, str]]:
    if len(buf) < 8:
        raise ValueError("Vendor env buffer too short")
    stored = struct.unpack_from("<I", buf, 0)[0]
    calc = zlib.crc32(buf[4:]) & 0xFFFFFFFF
    if stored != calc:
        raise ValueError(f"Vendor env CRC mismatch: stored=0x{stored:08x} calc=0x{calc:08x}")
    raw = buf[4:].split(b"\x00\x00", 1)[0]
    items: list[tuple[str, str]] = []
    for entry in raw.split(b"\x00"):
        if not entry:
            continue
        k, sep, v = entry.decode("latin1").partition("=")
        if sep:
            items.append((k, v))
    return items


def build_wlan_conf(ssid: str, password: str) -> str:
    ssid_bytes = ssid.encode("utf-8")
    if not (1 <= len(ssid_bytes) <= 32):
        raise ValueError("Wi-Fi SSID must be 1..32 UTF-8 bytes")
    ssid_hex = ssid_bytes.hex()
    if not password:
        return f"network={{\n\tssid={ssid_hex}\n\tscan_ssid=1\n\tkey_mgmt=NONE\n\tpriority=20\n}}\n"
    if len(password) == 64 and all(c in "0123456789abcdefABCDEF" for c in password):
        psk_hex = password.lower()
    else:
        if not (8 <= len(password) <= 63):
            raise ValueError("WPA2 password must be 8..63 characters (or 64 hex PSK)")
        psk_hex = hashlib.pbkdf2_hmac("sha1", password.encode("utf-8"), ssid_bytes, 4096, 32).hex()
    return f"network={{\n\tssid={ssid_hex}\n\tscan_ssid=1\n\tpsk={psk_hex}\n\tpriority=20\n}}\n"


def extract_openipc_split(tgz_path: str) -> tuple[bytes, bytes]:
    with tarfile.open(tgz_path, "r:gz") as tf:
        fw_bytes = None
        uimage = None
        rootfs = None
        for m in tf.getmembers():
            if not m.isfile():
                continue
            name = os.path.basename(m.name)
            if name == "firmware.bin.ssc333":
                fw_bytes = tf.extractfile(m).read()
            elif name == "uImage.ssc333":
                uimage = tf.extractfile(m).read()
            elif name == "rootfs.squashfs.ssc333":
                rootfs = tf.extractfile(m).read()

    if uimage is not None and rootfs is not None:
        return uimage, rootfs
    if fw_bytes is None:
        raise RuntimeError("Could not find firmware.bin.ssc333 or uImage+rootfs in archive")
    if struct.unpack_from(">I", fw_bytes, 0)[0] != UIMAGE_MAGIC:
        raise RuntimeError("firmware.bin.ssc333 does not start with uImage magic")
    k_payload = struct.unpack_from(">I", fw_bytes, 12)[0]
    uimage = fw_bytes[: 64 + k_payload]
    rfs_off = None
    for off in range(0x100000, len(fw_bytes) - 64, 0x1000):
        if fw_bytes[off : off + 4] == b"hsqs":
            rfs_off = off
            break
    if rfs_off is None:
        raise RuntimeError("Could not locate SquashFS superblock inside firmware.bin.ssc333")
    rfs_len = struct.unpack_from("<Q", fw_bytes, rfs_off + 40)[0]
    rootfs = fw_bytes[rfs_off : rfs_off + rfs_len]
    return uimage, rootfs


def inject_ssw101b_handler(usb_script_path: str) -> None:
    text = open(usb_script_path, "r", encoding="utf-8").read()
    if "ssw101b-mjsxj09cm-b03" in text:
        return
    idx = text.rfind("exit 1")
    if idx == -1:
        text = text.rstrip() + "\n\n" + SSW101B_HANDLER + "\nexit 1\n"
    else:
        text = text[:idx] + SSW101B_HANDLER + "\n" + text[idx:]
    open(usb_script_path, "w", encoding="utf-8").write(text)
    os.chmod(usb_script_path, 0o755)


def copy_overlay(dst_root: str) -> None:
    for root, _, files in os.walk(OVERLAY_DIR):
        rel = os.path.relpath(root, OVERLAY_DIR)
        target_dir = dst_root if rel == "." else os.path.join(dst_root, rel)
        os.makedirs(target_dir, exist_ok=True)
        for fname in files:
            src = os.path.join(root, fname)
            dst = os.path.join(target_dir, fname)
            shutil.copy2(src, dst)
            if rel.startswith(("etc/init.d", "usr/bin", "usr/share/openipc")) or fname == "rc.local":
                os.chmod(dst, 0o755)


def repack_rootfs(base_rootfs: bytes, ssid: str | None, password: str, work_dir: str) -> bytes:
    in_sq = os.path.join(work_dir, "in.squashfs")
    fs_dir = os.path.join(work_dir, "fs")
    out_sq = os.path.join(work_dir, "out.squashfs")
    with open(in_sq, "wb") as f:
        f.write(base_rootfs)
    subprocess.run(["unsquashfs", "-no-progress", "-d", fs_dir, in_sq], check=True)
    copy_overlay(fs_dir)
    usb_path = os.path.join(fs_dir, "etc", "wireless", "usb")
    if os.path.exists(usb_path):
        inject_ssw101b_handler(usb_path)
    if ssid:
        wlan_conf = os.path.join(fs_dir, "etc", "wlan.conf")
        with open(wlan_conf, "w", encoding="utf-8") as f:
            f.write(build_wlan_conf(ssid, password))
        os.chmod(wlan_conf, 0o600)
    subprocess.run(
        [
            "mksquashfs",
            fs_dir,
            out_sq,
            "-comp",
            "xz",
            "-b",
            "131072",
            "-no-xattrs",
            "-all-root",
            "-noappend",
            "-no-progress",
        ],
        check=True,
    )
    data = open(out_sq, "rb").read()
    if len(data) > ROOTFS_MAX:
        raise RuntimeError(f"Custom rootfs exceeds 7552 KiB slot: {len(data)} > {ROOTFS_MAX}")
    return data


def build_mtd4_env() -> bytes:
    return encode_uboot_env(
        [
            ("sensor", "sc3338"),
            ("soc", "ssc333"),
            ("wlandev", "ssw101b-mjsxj09cm-b03"),
        ],
        MTD4_ENV_SIZE,
    )


def patch_vendor_env(stock_env: bytes, mma_size: str) -> bytes:
    items = parse_uboot_env(stock_env)
    bootargs = (
        f"console=ttyS0,115200 root=/dev/mtdblock2 rootfstype=squashfs ro init=/init "
        f"LX_MEM=0x3fe0000 mma_heap=mma_heap_name0,miu=0,sz={mma_size} mma_memblock_remove=1 "
        f"mtdparts=NOR_FLASH:320k(boot)ro,2048k(kernel),7552k(rootfs),6272k(rootfs_data),"
        f"64k(env),128k(factory)ro panic=20"
    )
    updates = {"bootdelay": "3", "bootargs": bootargs}
    seen = set()
    new_items: list[tuple[str, str]] = []
    for k, v in items:
        if k in updates:
            new_items.append((k, updates[k]))
            seen.add(k)
        else:
            new_items.append((k, v))
    for k, v in updates.items():
        if k not in seen:
            new_items.append((k, v))
    return encode_uboot_env(new_items, VENDOR_ENV_SIZE)


def main() -> None:
    p = argparse.ArgumentParser(description="Build OpenIPC firmware for Xiaomi MJSXJ09CM (IPC029B03)")
    p.add_argument("--stock", help="Path to your own verified 16 MiB stock flash dump")
    p.add_argument("--openipc-tgz", help="Local path to ssc333_lite_tp-link-tapo-c210-v2-nor-split.tgz")
    p.add_argument("--ssid", default=None, help="Optional Wi-Fi SSID to preconfigure in /etc/wlan.conf")
    p.add_argument("--pass", dest="password", default="", help="Optional WPA2 password (empty for open network)")
    p.add_argument("--mma-size", default="0x1400000", help="SigmaStar MMA heap size (default 0x1400000 = 20MB)")
    p.add_argument("--overlay-only", action="store_true", help="Output sanitized split artifacts without --stock")
    p.add_argument("--out-dir", default="dist/mjsxj09cm-b03", help="Output directory")
    args = p.parse_args()

    if not args.overlay_only and not args.stock:
        p.error("Provide --stock <16MB_dump.bin> or use --overlay-only")

    for tool in ("unsquashfs", "mksquashfs"):
        if shutil.which(tool) is None:
            raise SystemExit(f"Missing required tool: {tool} (install squashfs-tools)")

    os.makedirs(args.out_dir, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mjsxj09cm_") as work:
        tgz_path = args.openipc_tgz
        if not tgz_path:
            tgz_path = os.path.join(work, "c210.tgz")
            print(f"[*] Downloading {OPENIPC_TGZ_URL} ...")
            urllib.request.urlretrieve(OPENIPC_TGZ_URL, tgz_path)

        uimage, base_rootfs = extract_openipc_split(tgz_path)
        if len(uimage) > KERNEL_MAX:
            raise RuntimeError(f"uImage exceeds 2048 KiB slot: {len(uimage)} > {KERNEL_MAX}")
        print(f"[*] Extracted uImage ({len(uimage)} B) and base rootfs ({len(base_rootfs)} B)")

        custom_rootfs = repack_rootfs(base_rootfs, args.ssid, args.password, work)
        mtd4_env = build_mtd4_env()
        print(f"[*] Built custom rootfs ({len(custom_rootfs)} B) and mtd4 env ({len(mtd4_env)} B)")

        checksums: list[str] = []
        layout_path = os.path.join(args.out_dir, "flash.layout")
        with open(layout_path, "w", encoding="ascii") as f:
            f.write("0004f000:00fdffff openipc_rw\n")

        if args.overlay_only:
            artifacts = {
                "uImage.ssc333": uimage,
                "rootfs_custom.squashfs": custom_rootfs,
                "mtd4_env.bin": mtd4_env,
            }
            for name, data in artifacts.items():
                out_path = os.path.join(args.out_dir, name)
                with open(out_path, "wb") as f:
                    f.write(data)
                checksums.append(f"{sha256_bytes(data)}  {name}")
        else:
            stock = open(args.stock, "rb").read()
            if len(stock) != FLASH_SIZE:
                raise RuntimeError(f"Stock dump must be exactly 16 MiB ({FLASH_SIZE} B), got {len(stock)}")
            if struct.unpack_from(">I", stock, KERNEL_OFFSET)[0] != UIMAGE_MAGIC:
                raise RuntimeError("Stock dump kernel at 0x050000 is missing uImage magic")
            factory = stock[FACTORY_OFFSET:]
            if b"mac=" not in factory:
                print("[!] Warning: factory partition at 0xfe0000 does not contain 'mac='; verify your backup!")

            out = bytearray(b"\xff" * FLASH_SIZE)
            # Preserve device-unique IPL/U-Boot and factory verbatim
            out[0:VENDOR_ENV_OFFSET] = stock[0:VENDOR_ENV_OFFSET]
            out[FACTORY_OFFSET:FLASH_SIZE] = factory
            # Patch vendor ENV (CRC32 checked)
            out[VENDOR_ENV_OFFSET : VENDOR_ENV_OFFSET + VENDOR_ENV_SIZE] = patch_vendor_env(
                stock[VENDOR_ENV_OFFSET : VENDOR_ENV_OFFSET + VENDOR_ENV_SIZE],
                args.mma_size,
            )
            # Write OpenIPC kernel, custom rootfs, and initialized mtd4 env
            out[KERNEL_OFFSET : KERNEL_OFFSET + len(uimage)] = uimage
            out[ROOTFS_OFFSET : ROOTFS_OFFSET + len(custom_rootfs)] = custom_rootfs
            out[MTD4_ENV_OFFSET : MTD4_ENV_OFFSET + MTD4_ENV_SIZE] = mtd4_env

            out_name = "openipc_mjsxj09cm_b03_16m.bin"
            out_path = os.path.join(args.out_dir, out_name)
            with open(out_path, "wb") as f:
                f.write(out)
            os.chmod(out_path, 0o600)
            checksums.append(f"{sha256_bytes(bytes(out))}  {out_name}")
            print(f"[OK] Wrote {out_path} ({len(out)} B, mode 0600 — contains your unique factory data, do NOT share!)")

        sums_path = os.path.join(args.out_dir, "SHA256SUMS.txt")
        with open(sums_path, "w", encoding="ascii") as f:
            f.write("\n".join(checksums) + "\n")
        print(f"[OK] Wrote {sums_path} and {layout_path}")


if __name__ == "__main__":
    main()
