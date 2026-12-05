# plant-pico: Pico 2 W firmware for plant-sampler -U (see README.md here).
# Based on Larry's ~/pico/sensor_test/CMakeLists.txt; only the names changed,
# plus C17 to match the repo's style rule.
# Links no pico_cyw43_arch: WiFi is never started (CLAUDE.md: no network calls).
cmake_minimum_required(VERSION 3.13)
set(PICO_BOARD pico2_w)
include(pico_sdk_import.cmake)
project(plant_pico C CXX ASM)
set(CMAKE_C_STANDARD 17)
pico_sdk_init()
add_executable(plant-pico plant-pico.c)
target_link_libraries(plant-pico pico_stdlib hardware_i2c hardware_adc hardware_watchdog)
pico_enable_stdio_usb(plant-pico 1)
pico_enable_stdio_uart(plant-pico 0)
pico_add_extra_outputs(plant-pico)
