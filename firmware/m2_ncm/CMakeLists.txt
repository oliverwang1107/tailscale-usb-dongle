cmake_minimum_required(VERSION 3.16)
# The component's fragment holds the TinyUSB/lwIP options it depends on. EXTRA_DEFAULTS adds test variants on top:
#   idf.py -B build_x -D SDKCONFIG=build_x/sdkconfig -D EXTRA_DEFAULTS=sdkconfig.test_x build
set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;components/usb_ncm_netif/sdkconfig.usb_ncm;${EXTRA_DEFAULTS}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(m2_ncm)
