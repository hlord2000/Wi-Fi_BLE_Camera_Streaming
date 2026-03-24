# Wi-Fi + BLE Camera Streaming

This workspace contains a Zephyr/NCS firmware app for the `nrf54lm20dk/nrf54lm20a/cpuapp`
with the `nrf7002eb2` shield, plus a Linux desktop receiver/control app.

At a high level:

- `app/` runs on the Nordic DK, talks to an ArduCAM Mega over SPI, captures JPEG frames,
  and streams them over BLE notifications and/or Wi-Fi TCP.
- `streaming_app/` is the Linux GUI/CLI client that connects to the firmware, controls
  streaming, and renders or saves received JPEG frames.

## Hardware Target

- Board: `nrf54lm20dk/nrf54lm20a/cpuapp`
- Shield: `nrf7002eb2`
- Camera DT node: `arducam_mega0`
- Camera bus: `&spi23`
- BLE device name: `WiFi_BLE_Camera_Streaming`
- Console UART: forced back to `uart20`
- Observed serial port on this setup: `/dev/ttyACM1`

This repo also carries the ArduCAM Mega Zephyr driver patches used by the firmware:

- `patches/0001-drivers-video-add-arducam-mega-sensor-support.patch`
- `patches/0002-drivers-video-fix-arducam-mega-SPI-and-detection.patch`

## Camera Pin Connections

The firmware-side camera wiring is defined in
`app/boards/nrf54lm20dk_nrf54lm20a_cpuapp.overlay`.

| Camera signal | Nordic pin | Firmware binding | Notes |
| --- | --- | --- | --- |
| `SCK` | `P1.10` | `SPI23 SCK` | SPI clock |
| `MISO` | `P1.11` | `SPI23 MISO` | Camera to MCU |
| `MOSI` | `P1.12` | `SPI23 MOSI` | MCU to camera |
| `CS` | `P1.6` | `gpio1.6` | Active low chip select |

Notes:

- The app only defines SPI plus chip select for the camera.
- No dedicated camera reset, power-down, or interrupt GPIO is configured in this app.
- The camera supply should be `3.3 V`.
- In nRF Connect for Desktop, set the board power rail to `3.3 V` in Board Configurator
  before bringing the camera up.
- Power and ground still need to be wired to the camera module according to the module's
  electrical requirements. Those rails are not described in device tree because they are
  not MCU GPIO signals.

## How It Operates

### 1. Boot and bring-up

On boot the firmware:

- brings up the `arducam_mega0` video device,
- starts BLE advertising as `WiFi_BLE_Camera_Streaming`,
- initializes Wi-Fi and, once the nRF7002 is ready, starts a SoftAP.

The default SoftAP settings are:

- SSID: `WiFi_BLE_Camera_AP`
- PSK: `CameraSoftAP123`
- AP address: `192.168.4.1/24`
- DHCP pool start: `192.168.4.10`

### 2. Control path

The camera is controlled over either BLE or Wi-Fi:

- `0x01`: enable or disable continuous streaming
- `0x02`: set stream resolution
- `0x03`: take a snapshot
- `0x04`: get current status

The same control model is used for both transports:

- BLE uses a custom GATT control characteristic.
- Wi-Fi uses a TCP control socket on port `5002`.

### 3. Capture behavior

The firmware does not continuously capture by default.

It only captures when:

- at least one output transport is active, and
- either streaming has been enabled or a snapshot has been requested.

That keeps the demo deterministic and avoids wasting cycles when nobody is listening.

When a frame is needed, the firmware:

- configures the Zephyr video pipeline for the selected resolution,
- captures a JPEG frame from the ArduCAM Mega,
- sends the frame to every active transport,
- keeps the pipeline alive for steady streaming when the resolution stays the same,
- tears the pipeline down when idle, when the resolution changes, or after a snapshot.

If both BLE and Wi-Fi stream transports are connected, the same frame bytes are sent to
both.

### 4. Stream framing

BLE and Wi-Fi carry the same frame format:

```text
FF AA 01 | 00 00 00 00 | meta | JPEG payload | FF BB
```

- `FF AA 01`: frame start marker
- `00 00 00 00`: reserved length field, currently zeroed
- `meta`: 1 byte
- `JPEG payload`: raw JPEG bytes from the camera
- `FF BB`: frame end marker

The `meta` byte packs:

- high nibble: resolution ID
- low nibble: frame type

Frame type values:

- `0x01`: stream frame
- `0x02`: snapshot frame

The Linux desktop app and the helper BLE script both parse this framing and then extract the
JPEG using normal `FFD8 ... FFD9` markers inside the payload.

## Supported Resolutions

The firmware exposes these capture profiles:

| Name | Size |
| --- | --- |
| `R96` | `96 x 96` |
| `R128` | `128 x 128` |
| `QVGA` | `320 x 240` |
| `R320` | `320 x 320` |
| `VGA` | `640 x 480` |
| `HD` | `1280 x 720` |
| `UXGA` | `1600 x 1200` |
| `FHD` | `1920 x 1080` |

## BLE Transport

The firmware exposes one custom BLE service:

- Service UUID: `36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0001`
- Data characteristic UUID: `36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0002`
- Control characteristic UUID: `36f5f2c0-29a4-4bf6-b5c5-7e0f3d5c0003`

Behavior:

- The data characteristic is notify-only and carries framed JPEG data.
- The control characteristic supports read, write, write-without-response, and notify.
- After connect, the firmware requests:
  - 2M PHY,
  - maximum LE data length,
  - a tight connection interval (`6` units, or `7.5 ms`).
- BLE payloads are chunked up to `495` bytes per notification with a pool of `24`
  transmit buffers.

This is the low-latency path intended for the "smooth demo" use case when the radio link is
good and the receiver is nearby.

## Wi-Fi Transport

Once the SoftAP is up, the device exposes:

- Stream TCP endpoint: `192.168.4.1:5001`
- Control TCP endpoint: `192.168.4.1:5002`

Wi-Fi control framing:

- command from host: `0xA5 <len> <payload>`
- status from device: `0x5A <len> <payload>`

The Wi-Fi control payload uses the same command bytes as BLE.

This lets the desktop app run:

- BLE control + BLE data,
- BLE control + Wi-Fi data,
- Wi-Fi control + Wi-Fi data,
- or both stream transports at once.

## Desktop and Tooling

Main host-side pieces:

- `streaming_app/`
  - native Linux GUI/CLI app
  - handles BLE discovery/connect/control
  - can also connect to Wi-Fi stream/control TCP sockets
  - writes the latest frame to `streaming_app/runtime/latest.jpg`
- `tools/bleak_receive.py`
  - minimal BLE notification receiver for quick testing

Important note about UART:

- The current firmware in `app/src/main.c` uses UART for logs only.
- Frame transport in the current app is BLE and/or Wi-Fi, not UART.
- The existing `tools/capture_single_image.py` script is a bring-up helper from an older
  UART-based capture flow and should not be treated as the primary data path for the current
  firmware.

## Build and Flash

The west topdir is the parent directory of this repo.

Create the Python environment from the west topdir:

```bash
uv venv --clear .venv
uv pip install --python .venv/bin/python \
  -r zephyr/scripts/requirements.txt \
  -r nrf/scripts/requirements.txt \
  bleak pyserial
```

Build and flash from this repo root:

```bash
source ../.venv/bin/activate
env -u ZEPHYR_BASE west build -p always -b nrf54lm20dk/nrf54lm20a/cpuapp app -- -DSHIELD=nrf7002eb2
env -u ZEPHYR_BASE west flash -d build
```

## Typical Bring-Up Flow

1. Build and flash the firmware.
2. Open the console on `/dev/ttyACM1` and confirm BLE/Wi-Fi startup logs.
3. Either:
   - run the Linux app in `streaming_app/`, or
   - connect a simple BLE receiver with `tools/bleak_receive.py`.
4. If using Wi-Fi, join `WiFi_BLE_Camera_AP` and connect to `192.168.4.1`.
5. Enable streaming or request a snapshot from the control path.

For the Linux app:

```bash
cd streaming_app
cmake -S . -B build
cmake --build build -j
./build/ble_camera_imgui
```

Detailed desktop-app usage is in `streaming_app/README.md`.
