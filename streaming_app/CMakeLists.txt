cmake_minimum_required(VERSION 3.20)
project(ble_camera_streaming_app LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GLFW3 REQUIRED glfw3)
pkg_check_modules(GLEW REQUIRED glew)
pkg_check_modules(JPEG REQUIRED libjpeg)
pkg_check_modules(GIO REQUIRED gio-2.0 gio-unix-2.0 glib-2.0)

add_executable(ble_camera_imgui
    src/main.cpp
    lib/imgui/imgui.cpp
    lib/imgui/imgui_draw.cpp
    lib/imgui/imgui_tables.cpp
    lib/imgui/imgui_widgets.cpp
    lib/imgui/backends/imgui_impl_glfw.cpp
    lib/imgui/backends/imgui_impl_opengl3.cpp
)

target_include_directories(ble_camera_imgui PRIVATE
    lib/imgui
    lib/imgui/backends
    ${GLFW3_INCLUDE_DIRS}
    ${GLEW_INCLUDE_DIRS}
    ${JPEG_INCLUDE_DIRS}
    ${GIO_INCLUDE_DIRS}
)

target_compile_options(ble_camera_imgui PRIVATE
    ${GLFW3_CFLAGS_OTHER}
    ${GLEW_CFLAGS_OTHER}
    ${JPEG_CFLAGS_OTHER}
    ${GIO_CFLAGS_OTHER}
)

target_link_directories(ble_camera_imgui PRIVATE
    ${GLFW3_LIBRARY_DIRS}
    ${GLEW_LIBRARY_DIRS}
    ${JPEG_LIBRARY_DIRS}
    ${GIO_LIBRARY_DIRS}
)

target_link_libraries(ble_camera_imgui PRIVATE
    ${GLFW3_LIBRARIES}
    ${GLEW_LIBRARIES}
    ${JPEG_LIBRARIES}
    ${GIO_LIBRARIES}
    GL
    pthread
    dl
    m
)
