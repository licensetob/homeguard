#!/usr/bin/env python3
"""Userspace libusb CH341B UART RX logger (115200 8N1) for macOS."""

import ctypes
import signal
import sys

LIBUSB_PATH = "/opt/homebrew/lib/libusb-1.0.dylib"
LOG_PATH = "uart_capture.log"
VID = 0x1A86
PID = 0x5523
EP_BULK_IN = 0x82
LIBUSB_ERROR_TIMEOUT = -7

running = True


def handle_sig(signum, frame):
    global running
    running = False


def load_libusb():
    lib = ctypes.CDLL(LIBUSB_PATH)
    lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    lib.libusb_init.restype = ctypes.c_int

    lib.libusb_exit.argtypes = [ctypes.c_void_p]
    lib.libusb_exit.restype = None

    lib.libusb_open_device_with_vid_pid.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint16,
        ctypes.c_uint16,
    ]
    lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p

    lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_claim_interface.restype = ctypes.c_int

    lib.libusb_release_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.libusb_release_interface.restype = ctypes.c_int

    lib.libusb_close.argtypes = [ctypes.c_void_p]
    lib.libusb_close.restype = None

    lib.libusb_control_transfer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint8,
        ctypes.c_uint8,
        ctypes.c_uint16,
        ctypes.c_uint16,
        ctypes.POINTER(ctypes.c_ubyte),
        ctypes.c_uint16,
        ctypes.c_uint,
    ]
    lib.libusb_control_transfer.restype = ctypes.c_int

    lib.libusb_bulk_transfer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_ubyte,
        ctypes.POINTER(ctypes.c_ubyte),
        ctypes.c_int,
        ctypes.POINTER(ctypes.c_int),
        ctypes.c_uint,
    ]
    lib.libusb_bulk_transfer.restype = ctypes.c_int
    return lib


def ctrl_out(lib, handle, req, val, idx):
    empty = (ctypes.c_ubyte * 1)()
    rc = lib.libusb_control_transfer(handle, 0x40, req, val, idx, empty, 0, 1000)
    if rc < 0:
        raise RuntimeError(f"ctrl_out(req={hex(req)}, val={hex(val)}, idx={hex(idx)}) failed: {rc}")


def main():
    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    lib = load_libusb()
    ctx = ctypes.c_void_p()
    rc = lib.libusb_init(ctypes.byref(ctx))
    if rc != 0:
        raise RuntimeError(f"libusb_init failed: {rc}")

    handle = lib.libusb_open_device_with_vid_pid(ctx, VID, PID)
    if not handle:
        lib.libusb_exit(ctx)
        raise RuntimeError(f"CH341B UART device {hex(VID)}:{hex(PID)} not found")

    claimed = False
    try:
        rc = lib.libusb_claim_interface(handle, 0)
        if rc != 0:
            raise RuntimeError(f"libusb_claim_interface(0) failed: {rc}")
        claimed = True

        ver_buf = (ctypes.c_ubyte * 8)()
        rc = lib.libusb_control_transfer(handle, 0xC0, 0x5F, 0, 0, ver_buf, 2, 1000)
        if rc < 0:
            raise RuntimeError(f"read version failed: {rc}")
        ver = ver_buf[0]

        # Initialize CH341 UART: 115200 8N1 (Linux drivers/usb/serial/ch341.c)
        ctrl_out(lib, handle, 0xA1, 0, 0)
        ctrl_out(lib, handle, 0x9A, 0x1312, 0xCC83)
        ctrl_out(lib, handle, 0x9A, 0x2518, 0x00C3)
        ctrl_out(lib, handle, 0x9A, 0x2727, 0x0000)
        ctrl_out(lib, handle, 0xA4, 0x00FF, 0)

        print(f"READY: listening on CH341B UART (1a86:5523, ver=0x{ver:02x}) at 115200 8N1 -> {LOG_PATH}", flush=True)

        rx_buf = (ctypes.c_ubyte * 64)()
        transferred = ctypes.c_int()
        with open(LOG_PATH, "wb", buffering=0) as log_f:
            while running:
                transferred.value = 0
                rc = lib.libusb_bulk_transfer(handle, EP_BULK_IN, rx_buf, 64, ctypes.byref(transferred), 200)
                if rc == LIBUSB_ERROR_TIMEOUT:
                    continue
                if rc != 0:
                    raise RuntimeError(f"libusb_bulk_transfer failed: {rc}")
                n = transferred.value
                if n > 0:
                    raw = bytes(rx_buf[:n])
                    log_f.write(raw)
                    text = "".join(
                        chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "."
                        for b in raw
                    )
                    sys.stdout.write(text)
                    sys.stdout.flush()
    finally:
        if claimed:
            lib.libusb_release_interface(handle, 0)
        lib.libusb_close(handle)
        lib.libusb_exit(ctx)


if __name__ == "__main__":
    main()
