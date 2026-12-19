#!/usr/bin/env python3
"""Interactive userspace libusb CH341B UART terminal (115200 8N1) for macOS."""

import argparse
import ctypes
import os
import select
import signal
import sys
import termios
import threading
import time
import tty

LIBUSB_PATH = "/opt/homebrew/lib/libusb-1.0.dylib"
LOG_PATH = "uart_term.log"
VID = 0x1A86
PID = 0x5523
EP_BULK_IN = 0x82
EP_BULK_OUT = 0x02
LIBUSB_ERROR_TIMEOUT = -7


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


def init_ch341_uart(lib, handle):
    ver_buf = (ctypes.c_ubyte * 8)()
    rc = lib.libusb_control_transfer(handle, 0xC0, 0x5F, 0, 0, ver_buf, 2, 1000)
    if rc < 0:
        raise RuntimeError(f"read version failed: {rc}")
    ver = ver_buf[0]

    # 115200 8N1 (mainline Linux drivers/usb/serial/ch341.c)
    ctrl_out(lib, handle, 0xA1, 0, 0)
    ctrl_out(lib, handle, 0x9A, 0x1312, 0xCC83)
    ctrl_out(lib, handle, 0x9A, 0x2518, 0x00C3)
    ctrl_out(lib, handle, 0x9A, 0x2727, 0x0000)
    ctrl_out(lib, handle, 0xA4, 0x00FF, 0)
    return ver


def send_bytes(lib, handle, data: bytes):
    transferred = ctypes.c_int()
    for offset in range(0, len(data), 32):
        chunk = data[offset:offset + 32]
        buf = (ctypes.c_ubyte * len(chunk)).from_buffer_copy(chunk)
        transferred.value = 0
        rc = lib.libusb_bulk_transfer(handle, EP_BULK_OUT, buf, len(chunk), ctypes.byref(transferred), 500)
        if rc != 0:
            raise RuntimeError(f"TX bulk transfer failed: {rc}")
        if len(data) > 32:
            time.sleep(0.005)


def main():
    parser = argparse.ArgumentParser(description="Interactive CH341B UART terminal (115200 8N1)")
    parser.add_argument("--check", action="store_true", help="Verify CH341B UART open/init/endpoints and exit")
    args = parser.parse_args()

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
    stop_event = threading.Event()
    old_tty = None
    stdin_fd = sys.stdin.fileno()

    def handle_sig(signum, frame):
        stop_event.set()

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    try:
        rc = lib.libusb_claim_interface(handle, 0)
        if rc != 0:
            raise RuntimeError(f"libusb_claim_interface(0) failed: {rc}")
        claimed = True

        ver = init_ch341_uart(lib, handle)
        if args.check:
            # Smoke-check non-blocking EP_IN read and zero-length TX path without sending data to target.
            rx_buf = (ctypes.c_ubyte * 64)()
            tx_empty = (ctypes.c_ubyte * 1)()
            transferred = ctypes.c_int()
            rc_in = lib.libusb_bulk_transfer(handle, EP_BULK_IN, rx_buf, 64, ctypes.byref(transferred), 50)
            if rc_in not in (0, LIBUSB_ERROR_TIMEOUT):
                raise RuntimeError(f"EP_IN check failed: {rc_in}")
            rc_out = lib.libusb_bulk_transfer(handle, EP_BULK_OUT, tx_empty, 0, ctypes.byref(transferred), 200)
            if rc_out not in (0, LIBUSB_ERROR_TIMEOUT):
                raise RuntimeError(f"EP_OUT check failed: {rc_out}")
            print(f"CHECK OK (ver=0x{ver:02x})")
            return

        print(f"Connected to CH341B UART (115200 8N1, ver=0x{ver:02x}). Press Ctrl+] to exit.", flush=True)
        print(f"Logging session output to {LOG_PATH}", flush=True)

        if sys.stdin.isatty():
            old_tty = termios.tcgetattr(stdin_fd)
            tty.setraw(stdin_fd)

        log_f = open(LOG_PATH, "wb", buffering=0)

        def rx_loop():
            rx_buf = (ctypes.c_ubyte * 64)()
            transferred = ctypes.c_int()
            while not stop_event.is_set():
                transferred.value = 0
                rc_rx = lib.libusb_bulk_transfer(handle, EP_BULK_IN, rx_buf, 64, ctypes.byref(transferred), 50)
                if rc_rx == LIBUSB_ERROR_TIMEOUT:
                    continue
                if rc_rx != 0:
                    stop_event.set()
                    break
                n = transferred.value
                if n > 0:
                    raw = bytes(rx_buf[:n])
                    log_f.write(raw)
                    sys.stdout.buffer.write(raw)
                    sys.stdout.buffer.flush()

        rx_thread = threading.Thread(target=rx_loop, daemon=True)
        rx_thread.start()

        try:
            while not stop_event.is_set():
                rlist, _, _ = select.select([stdin_fd], [], [], 0.1)
                if not rlist:
                    continue
                data = os.read(stdin_fd, 64)
                if not data:
                    break
                idx_exit = data.find(b"\x1d")
                if idx_exit != -1:
                    if idx_exit > 0:
                        send_bytes(lib, handle, data[:idx_exit])
                    stop_event.set()
                    break
                send_bytes(lib, handle, data)
        finally:
            stop_event.set()
            rx_thread.join(timeout=1.0)
            log_f.close()
    finally:
        if old_tty is not None:
            termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old_tty)
            sys.stdout.write("\r\nDisconnected.\r\n")
            sys.stdout.flush()
        if claimed:
            lib.libusb_release_interface(handle, 0)
        lib.libusb_close(handle)
        lib.libusb_exit(ctx)


if __name__ == "__main__":
    main()
