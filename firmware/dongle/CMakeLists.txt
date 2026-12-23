cmake_minimum_required(VERSION 3.16)

# MicroLink (D1/D2): third_party/microlink stays as upstream (ebfd26a); the
# build uses a copy with patches/*.patch applied, made by
# patches/apply_patches.py under .cache/D-microlink. The configure step stops
# here if a patch does not apply. Changing a patch re-runs this step.
get_filename_component(repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(ml_patched "${repo_root}/.cache/D-microlink")
file(GLOB ml_patches "${repo_root}/patches/*.patch")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${ml_patches} "${repo_root}/patches/apply_patches.py")
if(NOT PYTHON)
    find_program(PYTHON NAMES python3 python REQUIRED)
endif()
execute_process(COMMAND "${PYTHON}" "${repo_root}/patches/apply_patches.py"
                        --src "${repo_root}/third_party/microlink"
                        --patches "${repo_root}/patches"
                        --out "${ml_patched}"
                RESULT_VARIABLE ml_patch_result)
if(NOT ml_patch_result EQUAL 0)
    message(FATAL_ERROR "MicroLink patches did not apply (see the messages above)")
endif()

# Phase 2: work package B's USB components are used unchanged from firmware/m2_ncm/components.
set(ncm_components "${repo_root}/firmware/m2_ncm/components")
set(EXTRA_COMPONENT_DIRS "${ml_patched}/components" "${ncm_components}" "${CMAKE_CURRENT_LIST_DIR}/components")

# Build profile (main/Kconfig.projbuild): test (D27) or product (D9). build.ps1 passes
#   -D DONGLE_PROFILE=<test|product> -D DONGLE_EXTRA_DEFAULTS=<build dir>/sdkconfig.args
if(NOT DONGLE_PROFILE)
    set(DONGLE_PROFILE test)
endif()
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
                       "${ncm_components}/usb_ncm_netif/sdkconfig.usb_ncm"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.profile_${DONGLE_PROFILE}")
if(DONGLE_EXTRA_DEFAULTS)
    list(APPEND SDKCONFIG_DEFAULTS "${DONGLE_EXTRA_DEFAULTS}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# D5: NAPT UDP timeout 2 s -> 60 s; ICMP 2 s -> 10 s so that a first ping that waits for a handshake (D6)
# still finds its entry. lwip_napt.h only sets these #ifndef; defined for every component so that all
# of them see the same values.
idf_build_set_property(COMPILE_DEFINITIONS "IP_NAPT_TIMEOUT_MS_UDP=60000" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "IP_NAPT_TIMEOUT_MS_ICMP=10000" APPEND)
# D35: an idle SSH session must survive. lwIP forgets a TCP session after 30 min and then drops its packets without
# telling either side. A full table still evicts the oldest entry, so dead sessions cannot fill it up.
if(NOT DEFINED DONGLE_NAPT_TCP_TIMEOUT_MS)
    set(DONGLE_NAPT_TCP_TIMEOUT_MS 86400000)
endif()
idf_build_set_property(COMPILE_DEFINITIONS "IP_NAPT_TIMEOUT_MS_TCP=${DONGLE_NAPT_TCP_TIMEOUT_MS}" APPEND)

project(dongle)

# D28: forwarding hooks compiled into lwIP (ESP-IDF's documented way: ESP_IDF_LWIP_HOOK_FILENAME), implemented in
# components/dongle_net/dongle_fwd.c.
idf_component_get_property(lwip lwip COMPONENT_LIB)
idf_component_get_property(dongle_net dongle_net COMPONENT_LIB)
target_compile_options(${lwip} PRIVATE "-I${CMAKE_CURRENT_LIST_DIR}/components/dongle_net/include")
target_compile_definitions(${lwip} PRIVATE "ESP_IDF_LWIP_HOOK_FILENAME=\"dongle_lwip_hooks.h\"")
target_link_libraries(${lwip} PRIVATE ${dongle_net})
