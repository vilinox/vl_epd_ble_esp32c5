cmake_minimum_required(VERSION 3.16)
set(PROJECT_VER "1.1")      # 固件版本, 会显示在 App 的"设备信息"里
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32c5_epd_ble)

# 出厂演示内容: 由 tools/make_defaults.py 按 defaults/manifest.json 生成, idf.py flash 时一起烧进 defaults 分区
set(DEFAULTS_BIN "${CMAKE_SOURCE_DIR}/defaults/defaults.bin")
if(EXISTS "${DEFAULTS_BIN}")
    esptool_py_flash_to_partition(flash "defaults" "${DEFAULTS_BIN}")
else()
    message(WARNING "没有 defaults/defaults.bin, 工卡第一次开机时会是空的")
endif()
