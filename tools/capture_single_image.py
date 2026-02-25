#!/usr/bin/env python3
"""Capture one JPEG frame from the UART stream produced by the camera app."""

from __future__ import annotations

import argparse
import subprocess
import threading
import time
from pathlib import Path

import serial

FRAME_START = b"\xFF\xAA\x01"
SOI = b"\xFF\xD8"
EOI = b"\xFF\xD9"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Capture one ArduCAM JPEG frame over UART.")
    parser.add_argument("--port", default="/dev/ttyACM1", help="Serial port (default: /dev/ttyACM1)")
    parser.add_argument("--baud", type=int, default=115200, help="Serial baud rate")
    parser.add_argument("--capture-seconds", type=float, default=30.0, help="Capture window")
    parser.add_argument("--serial-number", default="1051851773", help="nrfutil debug serial number")
    parser.add_argument("--no-reset", action="store_true", help="Do not reset target before capture")
    parser.add_argument("--raw-out", default="capture_raw.bin", help="Raw stream output path")
    parser.add_argument("--jpeg-out", default="capture.jpg", help="JPEG output path")
    return parser.parse_args()


def reset_target(serial_number: str) -> None:
    subprocess.run(
        [
            "nrfutil",
            "device",
            "reset",
            "--serial-number",
            serial_number,
            "--core",
            "Application",
            "--reset-kind",
            "RESET_DEFAULT",
        ],
        check=False,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def extract_jpeg(raw: bytes) -> bytes | None:
    start = raw.find(FRAME_START)
    if start < 0:
        return None

    payload_start = start + 8  # 3-byte marker + 4-byte len placeholder + 1-byte meta
    soi_idx = raw.find(SOI, payload_start)
    if soi_idx < 0:
        return None

    eoi_idx = raw.find(EOI, soi_idx + 2)
    if eoi_idx < 0:
        return None

    return raw[soi_idx : eoi_idx + 2]


def main() -> int:
    args = parse_args()
    raw = bytearray()

    if not args.no_reset:
        threading.Thread(target=lambda: (time.sleep(0.2), reset_target(args.serial_number)), daemon=True).start()

    with serial.Serial(args.port, args.baud, timeout=0.2) as ser:
        ser.reset_input_buffer()
        deadline = time.time() + args.capture_seconds
        while time.time() < deadline:
            chunk = ser.read(4096)
            if chunk:
                raw.extend(chunk)

    Path(args.raw_out).write_bytes(raw)
    jpeg = extract_jpeg(bytes(raw))
    if jpeg is None:
        print(f"No JPEG frame found. Raw bytes captured: {len(raw)}")
        return 1

    Path(args.jpeg_out).write_bytes(jpeg)
    print(f"Captured JPEG: {args.jpeg_out} ({len(jpeg)} bytes)")
    print(f"Raw stream: {args.raw_out} ({len(raw)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
