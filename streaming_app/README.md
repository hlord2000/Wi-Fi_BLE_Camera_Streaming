# Streaming App

This directory contains a single desktop Dear ImGui application with native C++
BLE and Wi-Fi control plus frame reception.

## Features

- Connect/disconnect to `WiFi_BLE_Camera_Streaming` peripheral.
- Enable/disable continuous streaming.
- Configure stream resolution over BLE or Wi-Fi control TCP.
- Trigger snapshots at selectable resolution over BLE or Wi-Fi control TCP.
- Receive and render JPEG stream frames in the ImGui UI over BLE and/or Wi-Fi TCP.

## Runtime layout

- `src/main.cpp`: Dear ImGui UI + native C++ BlueZ BLE client.
- `runtime/latest.jpg`: latest decoded frame from the app.
- `runtime/snapshot_*.jpg`: snapshot captures.

## Build the UI

From `streaming_app/`:

```bash
cmake -S . -B build
cmake --build build -j
```

## Run

Run the application:

```bash
./build/ble_camera_imgui
```

Run the same app in CLI mode (same backend, no GUI):

```bash
./build/ble_camera_imgui --cli
```

One-shot CLI command examples:

```bash
./build/ble_camera_imgui --cli scan 5
./build/ble_camera_imgui --cli list
./build/ble_camera_imgui --cli "connect 0"
./build/ble_camera_imgui --cli "wifi_stream_connect 192.168.4.1 5001"
./build/ble_camera_imgui --cli "wifi_ctrl_connect 192.168.4.1 5002"
```

## SoftAP notes

- Device SoftAP defaults:
  - `SSID: WiFi_BLE_Camera_AP`
  - `PSK: CameraSoftAP123`
  - `Camera TCP stream endpoint: 192.168.4.1:5001`
  - `Camera TCP control endpoint: 192.168.4.1:5002`
- Full Wi-Fi-only operation is supported (`wifi_stream_connect` + `wifi_ctrl_connect`).
- In GUI, use `Wi-Fi Host`, `Wi-Fi Stream Port`, and `Wi-Fi Ctrl Port`.
