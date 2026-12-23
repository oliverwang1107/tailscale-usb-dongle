# Work package D, phase 2: forwarding policy (D28), NAPT on the USB side only (D4), and a small DHCP server
# for the bench subnet that can hand the host a classless static route (D27, options 121/249).
# The lwIP hooks themselves are compiled into lwIP: see the project CMakeLists.txt (ESP_IDF_LWIP_HOOK_FILENAME).
# Phase 4: throughput measurement (dongle_perf.c) in test images only (CONFIG_DONGLE_PERF).
set(srcs "dongle_fwd.c" "dongle_mtu.c" "dongle_dhcps.c")
if(CONFIG_DONGLE_PERF)
    list(APPEND srcs "dongle_perf.c")
endif()
if(CONFIG_DONGLE_TCPWIN)
    list(APPEND srcs "dongle_tcpwin.c" "dongle_lat_cmd.c")
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif lwip microlink
                       PRIV_REQUIRES usb_ncm_netif
                       LDFRAGMENTS "wg_crypto_iram.lf")
if(CONFIG_DONGLE_PERF)
    # lwIP's input and mailbox functions, wrapped at link time; ESP-IDF itself is not changed
    foreach(fn tcpip_input ip4_input sys_mbox_trypost sys_mbox_post udp_sendto)
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${fn}")
    endforeach()
endif()
