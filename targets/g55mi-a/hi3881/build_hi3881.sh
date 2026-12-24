#!/bin/sh
set -eu

if [ "$#" -lt 3 ]; then
	echo "Usage: $0 <wifi-hi3881-dir> <kdir> <cross-compile-prefix> [out-ko]" >&2
	exit 1
fi

WIFI_DIR=$1
KDIR=$2
CROSS_COMPILE=$3
OUT_KO=${4:-"$WIFI_DIR/driver/hi3881.ko"}

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
python3 "$SCRIPT_DIR/patch_wifi_hi3881.py" "$WIFI_DIR"

make -C "$WIFI_DIR/driver" \
	ARCH=arm \
	CROSS_COMPILE="$CROSS_COMPILE" \
	KDIR="$KDIR" \
	WIFI_DRIVER_DIR="$WIFI_DIR/driver" \
	COMPLIE_ROOT="$WIFI_DIR" \
	HISILICON_PLATFORM=HI3516EV300 \
	clean

make -C "$WIFI_DIR/driver" \
	-j"$(nproc 2>/dev/null || echo 4)" \
	ARCH=arm \
	CROSS_COMPILE="$CROSS_COMPILE" \
	KDIR="$KDIR" \
	WIFI_DRIVER_DIR="$WIFI_DIR/driver" \
	COMPLIE_ROOT="$WIFI_DIR" \
	HISILICON_PLATFORM=HI3516EV300 \
	all

if [ "$OUT_KO" != "$WIFI_DIR/driver/hi3881.ko" ]; then
	cp -f "$WIFI_DIR/driver/hi3881.ko" "$OUT_KO"
fi
