# Copyright (C) Alif Semiconductor - All Rights Reserved.
# Use, distribution and modification of this code is permitted under the
# terms stated in the Alif Semiconductor Software License Agreement
#
# You should have received a copy of the Alif Semiconductor Software
# License Agreement with this file. If not, please write to:
# contact@alifsemi.com, or visit: https://alifsemi.com/license

cmake_minimum_required(VERSION 3.20.0)

# Include BLE Power Management snippet by default
if(NOT pm-ble IN_LIST SNIPPET)
  set(SNIPPET pm-ble ${SNIPPET} CACHE STRING "" FORCE)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(le_audio_auracast)

target_sources(app PRIVATE
    src/main.cpp
    src/bluetooth.c
    src/audio_datapath.c
    src/auracast_shell.c
)
target_sources_ifdef(CONFIG_AURACAST_CONTROL_PROFILE app PRIVATE src/control_profile.c)
target_sources_ifdef(CONFIG_AUDIO_DMIC app PRIVATE src/mic_source.c)

add_subdirectory(auracast_source/)
add_subdirectory(auracast_sink/)
add_subdirectory(auracast_scan_delegator/)

# main.cpp includes KwsMain.h, which stubs kws_initialize() when
# CONFIG_TENSORFLOW_LITE_MICRO is off. The kws subdirectory adds that
# header path only when it is on.
target_include_directories(app PRIVATE kws)
add_subdirectory_ifdef(CONFIG_TENSORFLOW_LITE_MICRO kws)
