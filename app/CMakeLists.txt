cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED)
project(wifi_ble_camera_streaming LANGUAGES C)

target_sources(app PRIVATE src/main.c)
