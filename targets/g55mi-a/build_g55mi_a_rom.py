#!/usr/bin/env python3
"""Build a 16 MiB OpenIPC SPI NOR ROM for Huawei G55MI-A (GK7205V300 + SC403J + Hi3881).

Keep CMCC-V2 (build_rom.py / release/openipc_cmcc_v2_8m.bin) intact.

Flash layout (16 MiB = 16,777,216 bytes):
  0x000000 .. 0x040000 ( 256 KiB): U-Boot (u-boot-gk7205v300-nor.bin)
  0x040000 .. 0x050000 (  64 KiB): U-Boot environment (CRC32-protected)
  0x050000 .. 0x230000 (1920 KiB): uImage (OpenIPC gk7205v300 lite, padded to 64 KiB boundary)
  0x230000 .. end                  : SquashFS rootfs + kernel-split JFFS2 rootfs_data overlay

MTD partition string passed to Linux:
  sfc:256k(boot),64k(env),-(firmware)
With CONFIG_MTD_SPLIT_FIRMWARE=y in OpenIPC gk7205v300 kernel, Linux splits `firmware`
dynamically into `rootfs` (starting at hsqs) and `rootfs_data` (JFFS2 to end of 16 MiB chip).
"""

from __future__ import annotations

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
from pathlib import Path
from typing import Iterable, Optional

REPO_ROOT = Path(__file__).resolve().parents[2]
TARGET_DIR = Path(__file__).resolve().parent
OVERLAY_DIR = TARGET_DIR / "rootfs_overlay"
SENSOR_INI = TARGET_DIR / "sensor_sc403j" / "sc403j_i2c_4M.ini"
DEFAULT_WIFI_CFG = TARGET_DIR / "hi3881" / "wifi_cfg"

UBOOT_URL = "https://github.com/OpenIPC/firmware/releases/download/latest/u-boot-gk7205v300-nor.bin"
LITE_TGZ_URL = "https://github.com/OpenIPC/firmware/releases/download/latest/openipc.gk7205v300-nor-lite-split.tgz"

FLASH_SIZE = 16 * 1024 * 1024
UBOOT_OFFSET = 0x000000
UBOOT_MAX = 0x040000
ENV_OFFSET = 0x040000
ENV_SIZE = 0x010000
FW_OFFSET = 0x050000
FW_MAX = FLASH_SIZE - FW_OFFSET  # 0xFB0000

KERNEL_RELEASE = "4.9.37"
EXPECTED_VERMAGIC = b"vermagic=4.9.37 mod_unload ARMv7 p2v8 "
ELF_ARM_MACHINE = 40

OTP_FORBIDDEN_MARKERS = (
    b"hw_auth",
    b"efuse_otp",
    b"device_key_hash",
)


def find_tool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    for prefix in ("/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"):
        cand = Path(prefix) / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise FileNotFoundError(f"Required host tool not found in PATH: {name}")


def run(cmd: Iterable[str]) -> None:
    cmd_list = [str(x) for x in cmd]
    print("+", " ".join(cmd_list))
    subprocess.run(cmd_list, check=True)


def download_if_missing(url: str, dst: Path) -> Path:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file() and dst.stat().st_size > 0:
        return dst
    tmp = dst.with_suffix(dst.suffix + ".part")
    print(f"+ Downloading {url} -> {dst}")
    req = urllib.request.Request(url, headers={"User-Agent": "openipc-g55mi-a-builder/1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp, open(tmp, "wb") as f:
        shutil.copyfileobj(resp, f)
    tmp.replace(dst)
    return dst


def verify_arm32_elf(path: Path, role: str) -> bytes:
    data = path.read_bytes()
    if len(data) < 20 or data[:4] != b"\x7fELF":
        raise ValueError(f"{role} ({path}) is not a valid ELF file")
    ei_class = data[4]
    ei_data = data[5]
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if ei_class != 1 or ei_data != 1 or e_machine != ELF_ARM_MACHINE:
        raise ValueError(
            f"{role} ({path}) is not ARM32 little-endian ELF "
            f"(class={ei_class}, data={ei_data}, machine={e_machine})"
        )
    return data


def write_wlan_conf(path: Path, ssid: str, password: str) -> tuple[str, str]:
    ssid_bytes = ssid.encode("utf-8")
    ssid_hex = ssid_bytes.hex()
    if not password:
        key_line = "key_mgmt=NONE"
        psk_desc = "<open>"
    elif len(password) == 64 and all(c in "0123456789abcdefABCDEF" for c in password):
        key_line = f"psk={password.lower()}"
        psk_desc = password.lower()[:8] + "..."
    else:
        psk = hashlib.pbkdf2_hmac("sha1", password.encode("utf-8"), ssid_bytes, 4096, 32).hex()
        key_line = f"psk={psk}"
        psk_desc = psk[:8] + "..."

    content = (
        "ctrl_interface=/var/run/wpa_supplicant\n"
        "ap_scan=1\n"
        "network={\n"
        f"\tssid={ssid_hex}\n"
        "\tscan_ssid=1\n"
        f"\t{key_line}\n"
        "}\n"
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    os.chmod(path, 0o600)
    return ssid_hex, psk_desc


def build_uboot_env() -> bytes:
    """Build CRC32-protected 64 KiB U-Boot environment block for G55MI-A."""
    entries = {
        "arch": "arm",
        "baudrate": "115200",
        "baseaddr": "0x42000000",
        "board": "gk7205v300",
        "bootcmd": "run bootflash",
        "bootdelay": "1",
        "bootlimit": "2",
        "bootargs": (
            "mem=128M console=ttyAMA0,115200 panic=20 root=/dev/mtdblock3 "
            "rootfstype=squashfs init=/init mtdparts=${mtdparts} "
            "dtoverlay=${dtoverlay} mmz_allocator=cma mmz=anonymous,0,0x44000000,64M ${extras}"
        ),
        "bootflash": (
            "run fwrecovery; setenv setargs setenv bootargs ${bootargs}; run setargs; "
            "if run loadkernel; then bootm ${baseaddr}; reset; fi; "
            "echo \"*** The kernel did not load: staying at the prompt ***\""
        ),
        "altbootcmd": (
            "setenv stdout serial,nc; setenv stderr serial,nc; "
            "echo \"*** Boot limit exceeded -- entering FAILSAFE ***\"; "
            "setenv setargs setenv bootargs ${bootargs} failsafe; run setargs; "
            "if sf probe 0 && sf read ${baseaddr} ${kernaddr} ${kernsize}; then bootm ${baseaddr}; fi"
        ),
        "cpu": "armv7",
        "fwfile": "firmware.bin.gk7205v300",
        "fwrecovery": "if env exists bootfail; then run fwupd; sleep 5; reset; fi",
        "fwsize": f"0x{FW_MAX:x}",
        "fwwrite": (
            "itest ${filesize} -gt 0 && itest ${filesize} -le ${fwsize} && "
            "sf probe 0 && sf erase ${kernaddr} ${fwsize} && sf write ${baseaddr} ${kernaddr} ${filesize}"
        ),
        "fwupd": "if ${source} ${baseaddr} ${fwfile} && run fwwrite; then true; else run ur; run uk; fi",
        "gatewayip": "192.168.1.1",
        "ipaddr": "192.168.1.10",
        "kernaddr": f"0x{FW_OFFSET:x}",
        "kernsize": "0x200000",
        "loadaddr": "0x42000000",
        "loadkernel": "sf probe 0; sf read ${baseaddr} ${kernaddr} ${kernsize}",
        "mtdids": "sfc",
        "mtdparts": "sfc:256k(boot),64k(env),-(firmware)",
        "netmask": "255.255.255.0",
        "netretry": "no",
        "osmem": "64M",
        "sensor": "sc403j",
        "sensor_mclk": "27",
        "serverip": "192.168.1.107",
        "soc": "gk7205v300",
        "source": "tftpboot",
        "totalmem": "128M",
        "ubfile": "u-boot-gk7205v300-nor.bin",
        "ubwrite": (
            "if itest ${filesize} -gt 0 && itest ${filesize} -le 0x40000; then "
            "sf probe 0 && sf erase 0x0 0x40000 && sf write ${baseaddr} 0x0 ${filesize}; fi"
        ),
        "ub": "${source} ${baseaddr} ${ubfile} && run ubwrite",
        "ukwrite": (
            "if itest ${filesize} -gt 0 && itest ${filesize} -le ${kernsize}; then "
            "sf probe 0 && sf erase ${kernaddr} ${kernsize} && sf write ${baseaddr} ${kernaddr} ${filesize}; fi"
        ),
        "uk": "if ${source} ${baseaddr} uImage.${soc}; then run ukwrite; fi",
        "urfile": "rootfs.squashfs.gk7205v300",
        "urwrite": (
            "echo \"Use sysupgrade or firmware.bin with -(firmware) split layout\""
        ),
        "ur": "${source} ${baseaddr} ${urfile} && run urwrite",
        "vendor": "goke",
        "wlandev": "hi3881-g55mi-a",
    }

    encoded = b"\x00".join(f"{k}={v}".encode("ascii") for k, v in entries.items()) + b"\x00\x00"
    data_len = ENV_SIZE - 4
    if len(encoded) > data_len:
        raise RuntimeError(f"U-Boot env too large: {len(encoded)} > {data_len}")

    payload = encoded + b"\x00" * (data_len - len(encoded))
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    return struct.pack("<I", crc) + payload


def extract_lite_firmware(tgz_path: Path) -> bytes:
    with tarfile.open(tgz_path, "r:gz") as tf:
        for member in tf.getmembers():
            if member.isfile() and member.name.endswith("firmware.bin.gk7205v300"):
                fobj = tf.extractfile(member)
                if fobj is None:
                    break
                return fobj.read()
    raise FileNotFoundError(f"firmware.bin.gk7205v300 not found in {tgz_path}")


def copy_overlay(src_dir: Path, dst_rootfs: Path) -> None:
    for root, dirs, files in os.walk(src_dir):
        rel_root = Path(root).relative_to(src_dir)
        for d in dirs:
            (dst_rootfs / rel_root / d).mkdir(parents=True, exist_ok=True)
        for fname in files:
            src_file = Path(root) / fname
            dst_file = dst_rootfs / rel_root / fname
            dst_file.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_file, dst_file)
            mode = 0o755 if os.access(src_file, os.X_OK) else 0o644
            os.chmod(dst_file, mode)


def patch_wireless_sdio(rootfs_dir: Path) -> None:
    sdio_path = rootfs_dir / "etc" / "wireless" / "sdio"
    txt = sdio_path.read_text(encoding="utf-8")
    anchor = "\nexit 1"
    if anchor not in txt:
        raise RuntimeError("Trailing 'exit 1' anchor not found in /etc/wireless/sdio")
    block = (
        '\nif [ "$1" = "hi3881-g55mi-a" ]; then\n'
        '\texec /usr/sbin/g55_wifi_sdio\n'
        'fi\n'
    )
    if 'hi3881-g55mi-a' not in txt:
        pos = txt.rfind(anchor)
        txt = txt[:pos] + block + txt[pos:]
        sdio_path.write_text(txt, encoding="utf-8")
    os.chmod(sdio_path, 0o755)


def verify_output_rom(img: bytes, expect_complete: bool) -> None:
    if len(img) != FLASH_SIZE:
        raise RuntimeError(f"Image size {len(img)} != {FLASH_SIZE}")
    crc_stored = struct.unpack_from("<I", img, ENV_OFFSET)[0]
    crc_calc = zlib.crc32(img[ENV_OFFSET + 4:ENV_OFFSET + ENV_SIZE]) & 0xFFFFFFFF
    if crc_stored != crc_calc:
        raise RuntimeError(f"U-Boot env CRC mismatch: {crc_stored:#x} != {crc_calc:#x}")
    uimage_magic = struct.unpack_from(">I", img, FW_OFFSET)[0]
    if uimage_magic != 0x27051956:
        raise RuntimeError(f"Missing uImage magic at {FW_OFFSET:#x}: {uimage_magic:#x}")
    hsqs_pos = img.find(b"hsqs", FW_OFFSET)
    if hsqs_pos == -1 or (hsqs_pos % 0x10000) != 0:
        raise RuntimeError(f"Invalid SquashFS superblock offset: {hsqs_pos:#x}")
    for forbidden in OTP_FORBIDDEN_MARKERS:
        if forbidden in img:
            raise RuntimeError(f"Unexpected forbidden marker {forbidden!r} in output image")
    if expect_complete:
        print("OK: Complete 16 MiB ROM image verified.")
    else:
        print("OK: Bring-up 16 MiB ROM image verified (UART/microSD/U-Boot safe baseline).")


def main() -> int:
    parser = argparse.ArgumentParser(description="Build 16 MiB OpenIPC ROM for Huawei G55MI-A")
    parser.add_argument("--cache-dir", type=Path, default=REPO_ROOT / ".cache" / "g55mi-a")
    parser.add_argument("--out-dir", type=Path, default=REPO_ROOT / "release")
    parser.add_argument("--ssid", default="OpenIPC", help="Fallback Wi-Fi SSID (default: OpenIPC)")
    parser.add_argument("--pass", dest="password", default="12345678", help="Fallback Wi-Fi password")
    parser.add_argument("--ptzd", type=Path, default=None, help="Compiled ARM ptzd binary")
    parser.add_argument("--sns-lib", type=Path, default=None, help="Compiled ARM libsns_sc403j.so")
    parser.add_argument("--hi3881-ko", type=Path, default=None, help="Compiled ARM hi3881.ko")
    parser.add_argument("--hi3881-fw", type=Path, default=None, help="Matching hi3881_fw.bin")
    parser.add_argument("--wifi-cfg", type=Path, default=DEFAULT_WIFI_CFG, help="Matching wifi_cfg")

    mode_grp = parser.add_mutually_exclusive_group(required=True)
    mode_grp.add_argument(
        "--require-complete",
        action="store_true",
        help="Require ptzd, libsns_sc403j.so, hi3881.ko and hi3881_fw.bin; emit openipc_g55mi_a_16m.bin",
    )
    mode_grp.add_argument(
        "--allow-bringup",
        action="store_true",
        help="Allow building openipc_g55mi_a_16m_bringup.bin without Linux cross-compiled artifacts",
    )
    args = parser.parse_args()

    unsquashfs = find_tool("unsquashfs")
    mksquashfs = find_tool("mksquashfs")

    if not OVERLAY_DIR.is_dir():
        raise FileNotFoundError(f"Missing overlay directory: {OVERLAY_DIR}")
    if not SENSOR_INI.is_file():
        raise FileNotFoundError(f"Missing SC403J INI: {SENSOR_INI}")

    artifacts = {
        "ptzd": args.ptzd,
        "libsns_sc403j.so": args.sns_lib,
        "hi3881.ko": args.hi3881_ko,
        "hi3881_fw.bin": args.hi3881_fw,
    }
    missing = [name for name, p in artifacts.items() if p is None or not p.is_file()]
    if args.require_complete and missing:
        raise FileNotFoundError(
            "Complete ROM build requires Linux cross-compiled artifacts; missing: "
            + ", ".join(missing)
        )

    is_complete = not missing

    # Validate ELF / kernel vermagic whenever cross-compiled artifacts are provided.
    if args.ptzd and args.ptzd.is_file():
        verify_arm32_elf(args.ptzd, "ptzd")
    if args.sns_lib and args.sns_lib.is_file():
        sns_bytes = verify_arm32_elf(args.sns_lib, "libsns_sc403j.so")
        if b"stSnsSc403jObj" not in sns_bytes:
            raise ValueError(f"{args.sns_lib} does not export stSnsSc403jObj")
    if args.hi3881_ko and args.hi3881_ko.is_file():
        ko_bytes = verify_arm32_elf(args.hi3881_ko, "hi3881.ko")
        if EXPECTED_VERMAGIC not in ko_bytes:
            raise ValueError(
                f"{args.hi3881_ko} does not contain expected kernel vermagic {EXPECTED_VERMAGIC!r}"
            )

    cache_dir = args.cache_dir.resolve()
    uboot_path = download_if_missing(UBOOT_URL, cache_dir / "u-boot-gk7205v300-nor.bin")
    lite_tgz_path = download_if_missing(
        LITE_TGZ_URL, cache_dir / "openipc.gk7205v300-nor-lite-split.tgz"
    )

    uboot_bytes = uboot_path.read_bytes()
    if len(uboot_bytes) > UBOOT_MAX:
        raise RuntimeError(f"U-Boot exceeds {UBOOT_MAX}: {len(uboot_bytes)}")

    fw_bytes = extract_lite_firmware(lite_tgz_path)
    hsqs_off = fw_bytes.find(b"hsqs")
    if hsqs_off <= 0 or (hsqs_off % 0x10000) != 0:
        raise RuntimeError(f"Unexpected hsqs offset in lite firmware: {hsqs_off:#x}")
    uimage_padded = fw_bytes[:hsqs_off]
    orig_sqsh = fw_bytes[hsqs_off:]

    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    rom_name = "openipc_g55mi_a_16m.bin" if is_complete else "openipc_g55mi_a_16m_bringup.bin"
    out_rom = out_dir / rom_name
    sha_name = "SHA256SUMS_g55mi_a.txt" if out_dir == (REPO_ROOT / "release") else "SHA256SUMS.txt"
    out_sha = out_dir / sha_name
    out_rootfs = out_dir / "rootfs.squashfs.g55mi_a"

    with tempfile.TemporaryDirectory(prefix="openipc_g55mi_a_") as tmpdir_str:
        tmpdir = Path(tmpdir_str)
        orig_sqsh_path = tmpdir / "orig_rootfs.sqsh"
        orig_sqsh_path.write_bytes(orig_sqsh)

        rootfs_dir = tmpdir / "rootfs"
        run([unsquashfs, "-f", "-d", str(rootfs_dir), str(orig_sqsh_path)])

        copy_overlay(OVERLAY_DIR, rootfs_dir)
        patch_wireless_sdio(rootfs_dir)

        # Install SC403J INI
        ini_dst = rootfs_dir / "etc" / "sensors" / "sc403j_i2c_4M.ini"
        ini_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(SENSOR_INI, ini_dst)
        os.chmod(ini_dst, 0o644)

        # Fallback Wi-Fi credentials
        ssid_hex, psk_desc = write_wlan_conf(
            rootfs_dir / "etc" / "wlan.conf", args.ssid, args.password
        )

        # Optional / complete cross-compiled artifacts
        if args.sns_lib and args.sns_lib.is_file():
            sns_dst = rootfs_dir / "usr" / "lib" / "sensors" / "libsns_sc403j.so"
            sns_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(args.sns_lib, sns_dst)
            os.chmod(sns_dst, 0o755)

        if args.ptzd and args.ptzd.is_file():
            ptzd_dst = rootfs_dir / "usr" / "sbin" / "ptzd"
            ptzd_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(args.ptzd, ptzd_dst)
            os.chmod(ptzd_dst, 0o755)

        if args.hi3881_ko and args.hi3881_ko.is_file():
            mod_dir = rootfs_dir / "lib" / "modules" / KERNEL_RELEASE
            extra_dir = mod_dir / "extra"
            extra_dir.mkdir(parents=True, exist_ok=True)
            ko_dst = extra_dir / "hi3881.ko"
            shutil.copy2(args.hi3881_ko, ko_dst)
            os.chmod(ko_dst, 0o644)

            mod_dep_path = mod_dir / "modules.dep"
            mod_dep = mod_dep_path.read_text(encoding="utf-8") if mod_dep_path.is_file() else ""
            if "extra/hi3881.ko:" not in mod_dep:
                if mod_dep and not mod_dep.endswith("\n"):
                    mod_dep += "\n"
                mod_dep += "extra/hi3881.ko:\n"
                mod_dep_path.write_text(mod_dep, encoding="utf-8")

        if args.hi3881_fw and args.hi3881_fw.is_file():
            fw_dir = rootfs_dir / "vendor" / "firmware" / "hisilicon"
            fw_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(args.hi3881_fw, fw_dir / "hi3881_fw.bin")
            os.chmod(fw_dir / "hi3881_fw.bin", 0o644)
            if args.wifi_cfg.is_file():
                shutil.copy2(args.wifi_cfg, fw_dir / "wifi_cfg")
                os.chmod(fw_dir / "wifi_cfg", 0o644)

        busybox_path = rootfs_dir / "bin" / "busybox"
        if busybox_path.is_file():
            os.chmod(busybox_path, 0o4755)

        for rel in (
            "etc/wireless/sdio",
            "etc/rc.local",
            "etc/init.d/S37g55_hw",
            "etc/init.d/S39wifi_sd",
            "etc/init.d/S40network",
            "etc/init.d/S95majestic",
            "etc/init.d/S96ptzd",
            "usr/sbin/g55_wifi_sdio",
        ):
            run(["/bin/sh", "-n", str(rootfs_dir / rel)])

        if out_rootfs.exists():
            out_rootfs.unlink()

        mksq_cmd = [
            mksquashfs,
            str(rootfs_dir),
            str(out_rootfs),
            "-comp", "xz",
            "-b", "131072",
            "-no-xattrs",
            "-all-root",
            "-pseudo-override",
            "-noappend",
        ]
        if (rootfs_dir / "var" / "www").exists():
            mksq_cmd.extend(["-p", "var/www m 755 33 33"])
        if busybox_path.is_file():
            mksq_cmd.extend(["-p", "bin/busybox m 4755 0 0"])
        run(mksq_cmd)

    rootfs_bytes = out_rootfs.read_bytes()
    fw_total = len(uimage_padded) + len(rootfs_bytes)
    if fw_total > FW_MAX:
        raise RuntimeError(f"Combined kernel+rootfs exceeds 16 MiB slot: {fw_total} > {FW_MAX}")

    env_bytes = build_uboot_env()

    img = bytearray(b"\xff" * FLASH_SIZE)
    img[UBOOT_OFFSET:UBOOT_OFFSET + len(uboot_bytes)] = uboot_bytes
    img[ENV_OFFSET:ENV_OFFSET + ENV_SIZE] = env_bytes
    img[FW_OFFSET:FW_OFFSET + len(uimage_padded)] = uimage_padded
    img[FW_OFFSET + len(uimage_padded):FW_OFFSET + fw_total] = rootfs_bytes

    raw = bytes(img)
    verify_output_rom(raw, is_complete)
    out_rom.write_bytes(raw)

    sha = hashlib.sha256(raw).hexdigest()
    out_sha.write_text(f"{sha}  {rom_name}\n", encoding="utf-8")

    overlay_free_kib = (FLASH_SIZE - ((FW_OFFSET + fw_total + 0xFFFF) & ~0xFFFF)) // 1024
    print(f"Built      : {out_rom} ({len(raw)} bytes, mode={'complete' if is_complete else 'bring-up'})")
    print(f"Kernel pad : {len(uimage_padded)} bytes @ {FW_OFFSET:#x}")
    print(f"SquashFS   : {len(rootfs_bytes)} bytes @ {FW_OFFSET + len(uimage_padded):#x}")
    print(f"JFFS2 free : ~{overlay_free_kib} KiB")
    print(f"Fallback   : SSID={args.ssid!r} (hex={ssid_hex}), psk={psk_desc}")
    print(f"SHA256     : {sha}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
