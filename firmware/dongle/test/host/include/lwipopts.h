/* Host test (work package D): lwIP options close to ESP-IDF's for the code in components/dongle_net. */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H
#define ESP_LWIP                1
#define NO_SYS                  0
#define LWIP_IPV4               1
#define LWIP_IPV6               1
#define LWIP_SOCKET             0
#define LWIP_NETCONN            0
#define LWIP_UDP                1
#define LWIP_TCP                1
#define LWIP_ICMP               1
#define IP_FORWARD              1
#define IP_NAPT                 1
#define LWIP_STATS              0
#define LWIP_HOOK_IP4_ROUTE_SRC ip4_route_src_hook   /* as ESP-IDF: declares ip4_route_src() */
#define LWIP_TCPIP_CORE_LOCKING 1
#define LWIP_TCPIP_CORE_LOCKING_INPUT 0
#define SYS_LIGHTWEIGHT_PROT    0
#define LWIP_NETIF_STATUS_CALLBACK 0
#define LWIP_NETIF_LINK_CALLBACK   0
#define LWIP_DHCP               0
#endif
