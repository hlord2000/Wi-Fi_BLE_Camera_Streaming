#!/usr/bin/env python3
"""Minimal BLE notification receiver for image/video streaming experiments."""

from __future__ import annotations

import argparse
import asyncio
from pathlib import Path

from bleak import BleakClient, BleakScanner

FRAME_START = b"\xFF\xAA\x01"
SOI = b"\xFF\xD8"
EOI = b"\xFF\xD9"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Receive BLE notifications and dump to a file.")
    parser.add_argument("--address", help="Peripheral MAC/address (preferred)")
    parser.add_argument("--name", help="Peripheral advertised name (scan fallback)")
    parser.add_argument(
        "--char-uuid",
        default="36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0002",
        help="Notify characteristic UUID",
    )
    parser.add_argument("--seconds", type=float, default=20.0, help="Capture duration")
    parser.add_argument("--out", default="ble_stream.bin", help="Output file")
    parser.add_argument("--jpeg-out", default="ble_capture.jpg", help="Optional extracted JPEG output")
    return parser.parse_args()


async def resolve_address(address: str | None, name: str | None) -> str:
    if address:
        return address
    if not name:
        raise RuntimeError("Provide --address or --name")

    devices = await BleakScanner.discover(timeout=8.0)
    for dev in devices:
        if dev.name == name:
            return dev.address
    raise RuntimeError(f"Device named '{name}' not found")


def extract_jpeg(raw: bytes) -> bytes | None:
    start = raw.find(FRAME_START)
    if start >= 0:
        raw = raw[start + 8 :]

    soi_idx = raw.find(SOI)
    if soi_idx < 0:
        return None

    eoi_idx = raw.find(EOI, soi_idx + 2)
    if eoi_idx < 0:
        return None

    return raw[soi_idx : eoi_idx + 2]


async def main_async() -> int:
    args = parse_args()
    address = await resolve_address(args.address, args.name)
    sink = bytearray()

    def on_notify(_: str, data: bytearray) -> None:
        sink.extend(data)

    async with BleakClient(address) as client:
        if not client.is_connected:
            raise RuntimeError(f"Failed to connect to {address}")

        await client.start_notify(args.char_uuid, on_notify)
        await asyncio.sleep(args.seconds)
        await client.stop_notify(args.char_uuid)

    Path(args.out).write_bytes(sink)
    print(f"Wrote {len(sink)} bytes to {args.out}")

    if args.jpeg_out:
        jpeg = extract_jpeg(bytes(sink))
        if jpeg is None:
            print("No JPEG frame found in BLE stream.")
            return 1
        Path(args.jpeg_out).write_bytes(jpeg)
        print(f"Wrote JPEG to {args.jpeg_out} ({len(jpeg)} bytes)")

    return 0


def main() -> int:
    return asyncio.run(main_async())


if __name__ == "__main__":
    raise SystemExit(main())
