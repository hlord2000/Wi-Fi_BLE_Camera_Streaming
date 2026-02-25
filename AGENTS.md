# Wi-Fi_BLE_Camera_Streaming Workspace Notes

## Plan
- Stream video or images over BLE at 2mbps.
- Ensure we have great reliability, making a very smooth demo. As smooth as possible.

## T2 Layout
- West topdir is the parent directory of this repo.
- This repo is the manifest repo (`west config manifest.path` points here).
- SDK repos (`zephyr`, `nrf`, `modules`, etc.) and `.venv` live in the west topdir.
- App sources live in `app/`.

## Hardware/Pin Context
- Board: `nrf54lm20dk/nrf54lm20a/cpuapp`
- Shield: `nrf7002eb2` (EB2 variant)
- Camera SPI:
- `SCK` = `P1.10`
- `MISO` = `P1.11`
- `MOSI` = `P1.12`
- `CS` = `P1.6` (active low)
- Camera DT node: `arducam_mega0` on `&spi23`

## Console/Serial
- Shield default moves console to `uart30`.
- App overlay forces console back to `uart20`.
- Verified capture port on this setup: `/dev/ttyACM1`.

## Python Setup (uv pip install)
From west topdir:

```bash
uv venv --clear .venv
uv pip install --python .venv/bin/python \
  -r zephyr/scripts/requirements.txt \
  -r nrf/scripts/requirements.txt \
  bleak pyserial
```

## Build/Flash
From this repo root:

```bash
source ../.venv/bin/activate
env -u ZEPHYR_BASE west build -p always -b nrf54lm20dk/nrf54lm20a/cpuapp app -- -DSHIELD=nrf7002eb2
env -u ZEPHYR_BASE west flash -d build
```

## One-Image UART Capture
From this repo root:

```bash
../.venv/bin/python tools/capture_single_image.py \
  --port /dev/ttyACM1 \
  --serial-number 1051851773 \
  --raw-out tools/last_capture_raw.bin \
  --jpeg-out tools/last_capture.jpg
```

## BLE Start Point
- Receiver starter script: `tools/bleak_receive.py`

## Patch Flow
- Zephyr patch docs:
- https://docs.zephyrproject.org/latest/develop/west/zephyr-cmds.html#working-with-patches-west-patch
- Driver patches in this repo:
- `patches/0001-drivers-video-add-arducam-mega-sensor-support.patch`
- `patches/0002-drivers-video-fix-arducam-mega-SPI-and-detection.patch`
