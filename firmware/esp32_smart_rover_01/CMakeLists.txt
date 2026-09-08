# ============================================================================
# MiRIHI Smart Rover 01 — ESP-IDF Top-Level CMakeLists.txt
# Target: ESP32-S3 (Xtensa LX7 Dual-Core @ 240 MHz)
#
# Build:
#   cd firmware/esp32_smart_rover_01
#   idf.py set-target esp32s3
#   idf.py -p <PORT> build flash monitor
# ============================================================================

cmake_minimum_required(VERSION 3.16)

# Must be set BEFORE project() so ESP-IDF target selection is honoured.
# Alternatively run: idf.py set-target esp32s3
set(IDF_TARGET "esp32s3")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(esp32_smart_rover_01)
