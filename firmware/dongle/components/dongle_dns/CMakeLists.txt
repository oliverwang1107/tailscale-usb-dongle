# Work package "names": DNS responder on the USB side for the tailnet's own names (dongle_dns.h).
# dns_answer.c is plain C without lwIP or ESP-IDF calls, so that the host tests can run it on any input.
idf_component_register(SRCS "dongle_dns.c" "dns_answer.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif lwip microlink)
