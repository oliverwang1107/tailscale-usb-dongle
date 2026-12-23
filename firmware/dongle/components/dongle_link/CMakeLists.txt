# Work package reliab: watches the uplink and makes MicroLink reconnect when it is back or has changed.
# link_sup.c and link_stun.c are pure logic (host test: test/host/test_reliab.c).
idf_component_register(SRCS "dongle_link.c" "link_sup.c" "link_stun.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES esp_timer esp_hw_support esp_event esp_netif lwip usb_ncm_netif log)
