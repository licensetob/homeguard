#!/usr/bin/env python3
"""Build a sanitized, ready-to-flash 8MB OpenIPC NOR firmware image for CMCC-V2
(SigmaStar MSC313E + GC2063 + RTL8188FU + XM25QH64C).

Integrated features:
  - Patched kernel supporting XM25QH64C 8MB SPI NOR flash
  - RTL8188FU Wi-Fi driver + GPIO16 power-enable + watchdog
  - TF-card /wifi.txt auto-provisioning (S39wifi_sd) + default hotspot fallback
  - GC2063 sensor driver + calibrated day/night IR-cut & anti-red ISP IQ hook (libcmcc_iq.so)
  - Pure userspace PTZ stepper HTTP daemon (ptzd on port 8085)
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import tempfile

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
BLOBS_DIR = os.path.join(BASE_DIR, "blobs")
SRC_PTZ_DIR = os.path.join(BASE_DIR, "src", "ptz")
SRC_IQ_DIR = os.path.join(BASE_DIR, "src", "iq")

UBOOT_BIN = os.path.join(BLOBS_DIR, "u-boot-msc313e-nor.bin")
UIMAGE_BIN = os.path.join(BLOBS_DIR, "uImage.msc313e.xm25qh64c")
OPENIPC_ROOTFS = os.path.join(BLOBS_DIR, "rootfs.squashfs.msc313e")
OPENIPC_8188FU_KO = os.path.join(BLOBS_DIR, "8188fu.msc313e.ko")
GC2063_SO = os.path.join(BLOBS_DIR, "libdrv_ms_cus_gc2063.so")
GC2063_IQ_MZ = os.path.join(BLOBS_DIR, "gc2063_iqfile.bin.mz")

PTZD_BIN = os.path.join(SRC_PTZ_DIR, "ptzd")
CMCC_IQ_SO = os.path.join(SRC_IQ_DIR, "libcmcc_iq.so")
IQ_DAY_BIN = os.path.join(SRC_IQ_DIR, "day.bin")
IQ_NIGHT_BIN = os.path.join(SRC_IQ_DIR, "night.bin")

FLASH_SIZE = 8 * 1024 * 1024  # 8,388,608 bytes
UBOOT_OFFSET = 0x000000
UBOOT_MAX = 0x040000          # 256 KiB
UIMAGE_OFFSET = 0x050000
UIMAGE_MAX = 0x200000         # 2048 KiB
ROOTFS_OFFSET = 0x250000
ROOTFS_MAX = 0x500000         # 5120 KiB

USB_CMCC_BLOCK = '''if [ "$1" = "rtl8188fu-cmcc-v2" ]; then
\tif [ ! -d /sys/class/gpio/gpio16 ]; then
\t\techo 16 > /sys/class/gpio/export 2>/dev/null || true
\tfi
\techo out > /sys/class/gpio/gpio16/direction 2>/dev/null || true
\techo 0 > /sys/class/gpio/gpio16/value 2>/dev/null || true
\tsleep 1
\tmodprobe usb-common 2>/dev/null || true
\tmodprobe usbcore 2>/dev/null || true
\tmodprobe ehci-hcd 2>/dev/null || true
\tmodprobe cfg80211 2>/dev/null || true
\tsleep 2
\tmodprobe 8188fu 2>/dev/null || insmod /lib/modules/3.18.30/extra/8188fu.ko || exit 1
\ti=0
\twhile [ ! -e /sys/class/net/wlan0 ] && [ $i -lt 20 ]; do
\t\tsleep 1
\t\ti=$((i + 1))
\tdone
\t[ -e /sys/class/net/wlan0 ]
\texit $?
fi

'''

S39_WIFI_SD = '''#!/bin/sh
# Auto-provision Wi-Fi from TF card root /wifi.txt before S40network starts.
# Supported format (CRLF or LF):
#   SSID=YourWiFiName
#   PASS=YourWiFiPassword

MOUNT_DIR=/tmp/sd_wifi

import_wifi_txt() {
	for mod in mmc_core mmc_block kdrv_sdmmc fat vfat; do
		modprobe "$mod" 2>/dev/null || true
	done

	dev=""
	i=0
	while [ $i -lt 6 ]; do
		if [ -b /dev/mmcblk0p1 ]; then
			dev=/dev/mmcblk0p1
			break
		elif [ -b /dev/mmcblk0 ]; then
			dev=/dev/mmcblk0
			break
		fi
		sleep 0.5
		i=$((i + 1))
	done
	[ -n "$dev" ] || return 0

	mkdir -p "$MOUNT_DIR"
	if ! mount -o ro "$dev" "$MOUNT_DIR" 2>/dev/null; then
		rmdir "$MOUNT_DIR" 2>/dev/null || true
		return 0
	fi

	cfg="$MOUNT_DIR/wifi.txt"
	if [ -r "$cfg" ]; then
		ssid=""
		pass=""
		while IFS= read -r line || [ -n "$line" ]; do
			line=$(printf '%s' "$line" | tr -d '\\r')
			case "$line" in
				""|\\#*) continue ;;
				SSID=*|ssid=*)
					ssid=$(printf '%s' "$line" | cut -d= -f2-)
					;;
				PASS=*|pass=*|PASSWORD=*|password=*)
					pass=$(printf '%s' "$line" | cut -d= -f2-)
					;;
			esac
		done < "$cfg"

		if [ -n "$ssid" ]; then
			if [ -x /usr/sbin/wlan_conf ]; then
				umask 077
				if /usr/sbin/wlan_conf "$ssid" "$pass" > /tmp/sd_wlan_net.conf 2>/dev/null; then
					{
						echo "ctrl_interface=/var/run/wpa_supplicant"
						echo "ap_scan=1"
						cat /tmp/sd_wlan_net.conf
					} > /etc/wlan.conf.tmp
					chmod 600 /etc/wlan.conf.tmp
					mv /etc/wlan.conf.tmp /etc/wlan.conf
					rm -f /tmp/sd_wlan_net.conf
					if command -v fw_setenv >/dev/null 2>&1; then
						fw_setenv wlanssid "$ssid" >/dev/null 2>&1 || true
						fw_setenv wlanpass "$pass" >/dev/null 2>&1 || true
					fi
					sync
					logger -t wifi_sd "Applied Wi-Fi credentials from TF card /wifi.txt (SSID=$ssid)" 2>/dev/null || true
				else
					rm -f /tmp/sd_wlan_net.conf
					logger -t wifi_sd "Failed to generate wpa_supplicant config from /wifi.txt" 2>/dev/null || true
				fi
			fi
		fi
	fi

	umount "$MOUNT_DIR" 2>/dev/null || true
	rmdir "$MOUNT_DIR" 2>/dev/null || true
}

case "$1" in
	start)
		import_wifi_txt
		;;
	stop)
		;;
	*)
		echo "Usage: $0 {start|stop}"
		exit 1
		;;
esac
exit 0
'''

WLAN0_IFACE = '''iface wlan0 inet dhcp
    udhcpc_opts -b -t 10 -T 2 -A 5
    pre-up ip link set dev wlan0 up
    pre-up umask 077; ssid=$(fw_printenv -n wlanssid 2>/dev/null); if [ -n "$ssid" ]; then wlan_conf "$ssid" "$(fw_printenv -n wlanpass)"; else cat /etc/wlan.conf; fi > /tmp/wpa_supplicant.conf
    pre-up wpa_supplicant -B -i wlan0 -D nl80211,wext -c /tmp/wpa_supplicant.conf
    pre-up i=0; while [ $i -lt 12 ]; do ip link show wlan0 2>/dev/null | grep -q LOWER_UP && break; sleep 1; i=$((i+1)); done
    post-down killall -q wpa_supplicant
'''

RC_LOCAL = '''#!/bin/sh

(
\tsleep 10
\twhile :; do
\t\tif [ ! -e /sys/class/net/wlan0 ] && [ -r /etc/wlandev ]; then
\t\t\tdev=$(cat /etc/wlandev)
\t\t\t[ -n "$dev" ] && /etc/wireless/usb "$dev" >/dev/null 2>&1 || true
\t\tfi
\t\tif [ -e /sys/class/net/wlan0 ]; then
\t\t\tip link set dev wlan0 up 2>/dev/null || true
\t\t\tif ! pidof wpa_supplicant >/dev/null 2>&1; then
\t\t\t\tif [ ! -s /tmp/wpa_supplicant.conf ] && [ -r /etc/wlan.conf ]; then
\t\t\t\t\tumask 077
\t\t\t\t\tcp /etc/wlan.conf /tmp/wpa_supplicant.conf
\t\t\t\tfi
\t\t\t\t[ -s /tmp/wpa_supplicant.conf ] && wpa_supplicant -B -i wlan0 -D nl80211,wext -c /tmp/wpa_supplicant.conf >/dev/null 2>&1 || true
\t\t\tfi
\t\t\tif ! ip -4 addr show dev wlan0 2>/dev/null | grep -q "inet "; then
\t\t\t\tup_pid=$(cat /var/run/udhcpc.wlan0.pid 2>/dev/null)
\t\t\t\tif [ -z "$up_pid" ] || ! kill -0 "$up_pid" 2>/dev/null; then
\t\t\t\t\tudhcpc -i wlan0 -b -t 5 -T 3 -A 10 -p /var/run/udhcpc.wlan0.pid >/dev/null 2>&1 || true
\t\t\t\tfi
\t\t\tfi
\t\tfi
\t\tsleep 20
\tdone
) </dev/null >/dev/null 2>&1 &

exit 0
'''

S96_PTZD = '''#!/bin/sh

DAEMON=/usr/sbin/ptzd
PIDFILE=/var/run/ptzd.pid

start() {
\techo -n "Starting ptzd: "
\t[ -x "$DAEMON" ] || { echo "FAIL (missing)"; return 1; }
\tstart-stop-daemon -S -q -b -m -p "$PIDFILE" -x "$DAEMON"
\techo "OK"
}

stop() {
\techo -n "Stopping ptzd: "
\tstart-stop-daemon -K -q -p "$PIDFILE" -x "$DAEMON" 2>/dev/null || killall ptzd 2>/dev/null || true
\trm -f "$PIDFILE"
\techo "OK"
}

case "$1" in
\tstart) start ;;
\tstop) stop ;;
\trestart) stop; sleep 1; start ;;
\t*) echo "Usage: $0 {start|stop|restart}"; exit 1 ;;
esac
exit 0
'''

MAJESTIC_YAML = '''nightMode:
  irCutPin1: 78
  irCutPin2: 19
  backlightPin: 36
  backlightInvert: false
  colorToGray: true
  lightMonitor: true
'''

SENSOR_DB_CFG = '''; SigmaStar infinity3 sensor config for CMCC-V2 (GC2063)

[I2C]
BUS_TYPE=ISP_I2C_EXTERNAL_1

[SENSOR1]
LIB=/usr/lib/sensors/libdrv_ms_cus_gc2063.so
IQ_FILE_NAME=gc2063_iqfile.bin.mz
F_NUMBER=18
MIRROR=0
FLIP=0
CROP_START_X = 0
CROP_START_Y = 0
ISP_CLK=86
SENSOR_IO_PAD=6
MCLK=ISP_27M
'''


def find_tool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    for prefix in ("/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"):
        candidate = os.path.join(prefix, name)
        if os.path.isfile(candidate) and os.access(candidate, os.X_OK):
            return candidate
    raise FileNotFoundError(f"Required tool not found: {name} (install squashfs-tools)")


def run(cmd):
    subprocess.run(cmd, check=True)


def write_wlan_conf(path: str, ssid: str, password: str) -> tuple[str, str]:
    ssid_hex = ssid.encode("utf-8").hex()
    if not password:
        key_block = "\tkey_mgmt=NONE\n"
        psk_desc = "(open)"
    else:
        if not (8 <= len(password.encode("utf-8")) <= 63):
            raise ValueError("WPA passphrase must be 8 to 63 bytes (or empty for open network)")
        psk_hex = hashlib.pbkdf2_hmac(
            "sha1", password.encode("utf-8"), ssid.encode("utf-8"), 4096, 32
        ).hex()
        key_block = (
            "\tproto=WPA RSN\n"
            "\tkey_mgmt=WPA-PSK\n"
            "\tpairwise=CCMP TKIP\n"
            "\tgroup=CCMP TKIP\n"
            f"\tpsk={psk_hex}\n"
        )
        psk_desc = psk_hex

    with open(path, "w", encoding="utf-8") as f:
        f.write(
            "ctrl_interface=/var/run/wpa_supplicant\n"
            "ap_scan=1\n"
            "network={\n"
            f"\tssid={ssid_hex}\n"
            "\tscan_ssid=1\n"
            + key_block
            + "}\n"
        )
    os.chmod(path, 0o600)
    return ssid_hex, psk_desc


def main():
    parser = argparse.ArgumentParser(description="Build OpenIPC 8MB NOR ROM for CMCC-V2")
    parser.add_argument("--ssid", default="OpenIPC", help="Default fallback Wi-Fi SSID (default: OpenIPC)")
    parser.add_argument("--pass", "--password", dest="password", default="12345678", help="Default fallback Wi-Fi password (default: 12345678)")
    parser.add_argument("--out-dir", default=os.path.join(BASE_DIR, "release"), help="Output directory")
    parser.add_argument("--keep-rootfs", action="store_true", help="Keep intermediate rootfs.squashfs.cmcc_v2")
    args = parser.parse_args()

    unsquashfs = find_tool("unsquashfs")
    mksquashfs = find_tool("mksquashfs")

    required_files = (
        UBOOT_BIN, UIMAGE_BIN, OPENIPC_ROOTFS, OPENIPC_8188FU_KO,
        GC2063_SO, GC2063_IQ_MZ, PTZD_BIN, CMCC_IQ_SO, IQ_DAY_BIN, IQ_NIGHT_BIN,
    )
    for path in required_files:
        if not os.path.isfile(path):
            raise FileNotFoundError(f"Missing required input: {path}")

    os.makedirs(args.out_dir, exist_ok=True)
    out_rootfs = os.path.join(args.out_dir, "rootfs.squashfs.cmcc_v2")
    out_full = os.path.join(args.out_dir, "openipc_cmcc_v2_8m.bin")
    out_sha = os.path.join(args.out_dir, "SHA256SUMS.txt")

    with tempfile.TemporaryDirectory(prefix="openipc_cmcc_v2_") as workdir:
        rootfs_dir = os.path.join(workdir, "rootfs")
        run([unsquashfs, "-f", "-d", rootfs_dir, OPENIPC_ROOTFS])

        # 1. Trim unused kernel drivers & unrelated sensors to stay within 5120 KiB.
        for rel in (
            "lib/modules/3.18.30/kernel/drivers/staging/rtl8188eu",
            "lib/modules/3.18.30/kernel/drivers/net/wireless/rtlwifi",
            "lib/modules/3.18.30/kernel/drivers/mtd",
            "lib/modules/3.18.30/kernel/drivers/mstar/spinand",
            "lib/modules/3.18.30/kernel/net/mac80211",
            "lib/modules/3.18.30/kernel/drivers/staging/android",
        ):
            target = os.path.join(rootfs_dir, rel)
            if os.path.exists(target):
                shutil.rmtree(target)

        for rel in (
            "etc/sensors/iqfile/f22_iqfile.bin.mz",
            "etc/sensors/iqfile/imx307_iqfile.bin.mz",
            "etc/sensors/iqfile/imx323_iqfile.bin.mz",
            "etc/sensors/iqfile/sc2235_iqfile.bin.mz",
            "usr/lib/sensors/libdrv_ms_cus_JXF22.so",
            "usr/lib/sensors/libdrv_ms_cus_imx307_MIPI.so",
            "usr/lib/sensors/libdrv_ms_cus_imx323.so",
            "usr/lib/sensors/libdrv_ms_cus_imx323_fpga.so",
            "usr/lib/sensors/libdrv_ms_cus_ov2735_MIPI.so",
            "usr/lib/sensors/libdrv_ms_cus_sc2235.so",
            "usr/lib/sensors/libdrv_ms_cus_sc2235_2.so",
        ):
            target = os.path.join(rootfs_dir, rel)
            if os.path.exists(target):
                os.remove(target)

        # 2. Inject RTL8188FU kernel module & update modules.dep.
        extra_dir = os.path.join(rootfs_dir, "lib/modules/3.18.30/extra")
        os.makedirs(extra_dir, exist_ok=True)
        ko_dst = os.path.join(extra_dir, "8188fu.ko")
        shutil.copy2(OPENIPC_8188FU_KO, ko_dst)
        os.chmod(ko_dst, 0o644)

        mod_dep_path = os.path.join(rootfs_dir, "lib/modules/3.18.30/modules.dep")
        mod_dep = open(mod_dep_path, "r", encoding="utf-8").read()
        dep_line = "extra/8188fu.ko: kernel/net/wireless/cfg80211.ko kernel/drivers/usb/core/usbcore.ko kernel/drivers/usb/common/usb-common.ko\n"
        if "extra/8188fu.ko:" not in mod_dep:
            if mod_dep and not mod_dep.endswith("\n"):
                mod_dep += "\n"
            mod_dep += dep_line
            with open(mod_dep_path, "w", encoding="utf-8") as f:
                f.write(mod_dep)

        # 3. Patch /etc/wireless/usb with rtl8188fu-cmcc-v2 GPIO16 power-enable handler.
        usb_script_path = os.path.join(rootfs_dir, "etc/wireless/usb")
        usb_script = open(usb_script_path, "r", encoding="utf-8").read()
        anchor = 'if [ "$1" = "aic8800-generic" ]; then'
        if anchor not in usb_script:
            raise RuntimeError("Anchor not found in /etc/wireless/usb")
        usb_script = usb_script.replace(anchor, USB_CMCC_BLOCK + anchor, 1)
        with open(usb_script_path, "w", encoding="utf-8") as f:
            f.write(usb_script)
        os.chmod(usb_script_path, 0o755)

        # 4. Configure TF-card Wi-Fi importer + default fallback Wi-Fi + watchdog.
        s39_path = os.path.join(rootfs_dir, "etc/init.d/S39wifi_sd")
        with open(s39_path, "w", encoding="utf-8") as f:
            f.write(S39_WIFI_SD)
        os.chmod(s39_path, 0o755)

        wlandev_path = os.path.join(rootfs_dir, "etc/wlandev")
        with open(wlandev_path, "w", encoding="utf-8") as f:
            f.write("rtl8188fu-cmcc-v2\n")
        os.chmod(wlandev_path, 0o644)

        ssid_hex, psk_desc = write_wlan_conf(
            os.path.join(rootfs_dir, "etc/wlan.conf"), args.ssid, args.password
        )

        iface_wlan0_path = os.path.join(rootfs_dir, "etc/network/interfaces.d/wlan0")
        with open(iface_wlan0_path, "w", encoding="utf-8") as f:
            f.write(WLAN0_IFACE)
        os.chmod(iface_wlan0_path, 0o644)

        rc_local_path = os.path.join(rootfs_dir, "etc/rc.local")
        with open(rc_local_path, "w", encoding="utf-8") as f:
            f.write(RC_LOCAL)
        os.chmod(rc_local_path, 0o755)

        # 5. Inject GC2063 sensor driver, IQ bins, libcmcc_iq.so LD_PRELOAD hook, and majestic.yaml.
        sensor_dst = os.path.join(rootfs_dir, "usr/lib/sensors/libdrv_ms_cus_gc2063.so")
        shutil.copy2(GC2063_SO, sensor_dst)
        os.chmod(sensor_dst, 0o755)

        iq_dir = os.path.join(rootfs_dir, "etc/sensors/iqfile")
        os.makedirs(iq_dir, exist_ok=True)
        for src, name in (
            (GC2063_IQ_MZ, "gc2063_iqfile.bin.mz"),
            (IQ_DAY_BIN, "day.bin"),
            (IQ_NIGHT_BIN, "night.bin"),
        ):
            dst = os.path.join(iq_dir, name)
            shutil.copy2(src, dst)
            os.chmod(dst, 0o644)

        sensor_db_path = os.path.join(iq_dir, "sensor_db.cfg")
        with open(sensor_db_path, "w", encoding="utf-8") as f:
            f.write(SENSOR_DB_CFG)
        os.chmod(sensor_db_path, 0o644)

        iq_so_dst = os.path.join(rootfs_dir, "usr/lib/libcmcc_iq.so")
        shutil.copy2(CMCC_IQ_SO, iq_so_dst)
        os.chmod(iq_so_dst, 0o755)

        s95_path = os.path.join(rootfs_dir, "etc/init.d/S95majestic")
        s95 = open(s95_path, "r", encoding="utf-8").read()
        s95_needle = 'start-stop-daemon -S -q -x "$DAEMON_PATH" -a "$DAEMON" -- $DAEMON_ARGS'
        if s95_needle not in s95:
            raise RuntimeError("start-stop-daemon line not found in /etc/init.d/S95majestic")
        if "LD_PRELOAD=/usr/lib/libcmcc_iq.so" not in s95:
            s95 = s95.replace(s95_needle, f"LD_PRELOAD=/usr/lib/libcmcc_iq.so {s95_needle}", 1)
            with open(s95_path, "w", encoding="utf-8") as f:
                f.write(s95)
        os.chmod(s95_path, 0o755)

        majestic_yaml_path = os.path.join(rootfs_dir, "etc/majestic.yaml")
        with open(majestic_yaml_path, "w", encoding="utf-8") as f:
            f.write(MAJESTIC_YAML)
        os.chmod(majestic_yaml_path, 0o644)

        # 6. Inject pure userspace PTZ daemon (ptzd) & init script.
        ptzd_dst = os.path.join(rootfs_dir, "usr/sbin/ptzd")
        shutil.copy2(PTZD_BIN, ptzd_dst)
        os.chmod(ptzd_dst, 0o755)

        s96_path = os.path.join(rootfs_dir, "etc/init.d/S96ptzd")
        with open(s96_path, "w", encoding="utf-8") as f:
            f.write(S96_PTZD)
        os.chmod(s96_path, 0o755)

        # 7. Preserve busybox SUID and validate all shell scripts.
        os.chmod(os.path.join(rootfs_dir, "bin/busybox"), 0o4755)
        for rel in (
            "etc/wireless/usb",
            "etc/rc.local",
            "etc/init.d/S39wifi_sd",
            "etc/init.d/S40network",
            "etc/init.d/S95majestic",
            "etc/init.d/S96ptzd",
        ):
            run(["/bin/sh", "-n", os.path.join(rootfs_dir, rel)])

        # 8. Repack SquashFS with exact OpenIPC parameters.
        if os.path.exists(out_rootfs):
            os.remove(out_rootfs)
        run([
            mksquashfs, rootfs_dir, out_rootfs,
            "-comp", "xz", "-b", "131072", "-no-xattrs",
            "-all-root", "-pseudo-override",
            "-p", "var/www m 755 33 33",
            "-p", "bin/busybox m 4755 0 0",
            "-noappend",
        ])

    rootfs_sz = os.path.getsize(out_rootfs)
    if rootfs_sz > ROOTFS_MAX:
        raise RuntimeError(f"Repacked rootfs too large: {rootfs_sz} > {ROOTFS_MAX}")

    uboot_bytes = open(UBOOT_BIN, "rb").read()
    uimage_bytes = open(UIMAGE_BIN, "rb").read()
    rootfs_bytes = open(out_rootfs, "rb").read()

    if len(uboot_bytes) > UBOOT_MAX:
        raise RuntimeError(f"U-Boot exceeds {UBOOT_MAX}: {len(uboot_bytes)}")
    if len(uimage_bytes) > UIMAGE_MAX:
        raise RuntimeError(f"uImage exceeds {UIMAGE_MAX}: {len(uimage_bytes)}")

    img = bytearray(b"\xff" * FLASH_SIZE)
    img[UBOOT_OFFSET:UBOOT_OFFSET + len(uboot_bytes)] = uboot_bytes
    img[UIMAGE_OFFSET:UIMAGE_OFFSET + len(uimage_bytes)] = uimage_bytes
    img[ROOTFS_OFFSET:ROOTFS_OFFSET + len(rootfs_bytes)] = rootfs_bytes

    with open(out_full, "wb") as f:
        f.write(img)

    full_sha = hashlib.sha256(img).hexdigest()
    with open(out_sha, "w", encoding="utf-8") as f:
        f.write(f"{full_sha}  openipc_cmcc_v2_8m.bin\n")

    if not args.keep_rootfs and os.path.exists(out_rootfs):
        os.remove(out_rootfs)

    print("BUILD SUCCESS")
    print(f"  rootfs : {rootfs_sz} / {ROOTFS_MAX} bytes ({ROOTFS_MAX - rootfs_sz} bytes free)")
    print(f"  image  : {out_full} ({len(img)} bytes)")
    print(f"  sha256 : {full_sha}")
    print(f"  ssid   : {args.ssid!r} (hex={ssid_hex})")
    print(f"  psk    : {psk_desc}")


if __name__ == "__main__":
    main()
