# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# U1 (fw.py --hw d, -D LYRAT_BOARD=u1): its own defaults on top, see sdkconfig.defaults.u1 (Bluetooth trims; PSRAM as on the LyraT).
if(DEFINED LYRAT_BOARD AND LYRAT_BOARD STREQUAL "u1")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.u1")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(lyrat_resend)