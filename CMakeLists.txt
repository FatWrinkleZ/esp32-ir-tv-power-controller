# ESP32 USB-serial -> Samsung IR transmitter ("SWTV")
cmake_minimum_required(VERSION 3.16)

# Build only what we need (keeps Wi-Fi / Bluetooth out of the image entirely).
set(COMPONENTS main)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(swtv_ir)
