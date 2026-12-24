idf_component_register(SRCS "usb_ncm_netif.c" "usb_ncm_console.c" "usb_ncm_drive.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif esp_event
                       PRIV_REQUIRES esp_tinyusb usb_recovery esp_timer esp_ringbuf lwip esp_hw_support)

# esp_tinyusb's glue (tinyusb_net.c) drops frames when the NTBs are full and cannot hold the host back. These wraps put
# this component between it and TinyUSB's NCM driver without changing either of them.
foreach(sym tud_network_recv_cb tud_network_xmit_cb netd_xfer_cb netd_control_xfer_cb netd_reset)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${sym}" "-u __wrap_${sym}")
endforeach()

# The drive (usb_ncm_drive.c) answers TinyUSB's mass storage class itself, in place of esp_tinyusb's tinyusb_msc.c.
if(CONFIG_TINYUSB_MSC_ENABLED)
    foreach(sym tud_msc_test_unit_ready_cb tud_msc_capacity_cb tud_msc_read10_cb tud_msc_write10_cb tud_msc_scsi_cb
                msc_storage_mount_to_usb msc_storage_mount_to_app)
        target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${sym}" "-u __wrap_${sym}")
    endforeach()
endif()
