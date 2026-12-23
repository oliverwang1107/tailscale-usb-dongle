/*
 * The real dns_answer.c behind a UDP socket on a loopback address, to try real clients (Resolve-DnsName, nslookup)
 * without a board and without changing the PC's settings. Made-up names only.
 *   dns_loopback_server <127.x.y.z> <port> <seconds> [notready]
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../components/dongle_dns/dns_answer.h"

int main(int argc, char **argv)
{
    WSADATA w;
    if (argc < 4 || strncmp(argv[1], "127.", 4) || WSAStartup(MAKEWORD(2, 2), &w)) return 2;
    static uint8_t mem[4096];
    dns_table_t *t = (dns_table_t *)mem;
    if (!dns_table_init(t, 8, "stick.tail0a1b2c.ts.net", 0x64460102)) return 2;            /* 100.70.1.2 */
    dns_table_add(t, "nas.tail0a1b2c.ts.net", 63, 0x64400007, true);                       /* 100.64.0.7 */
    if (argc > 4 && !strcmp(argv[4], "notready")) t = NULL;

    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = {.sin_family = AF_INET, .sin_port = htons((u_short)atoi(argv[2]))}, from;
    inet_pton(AF_INET, argv[1], &me.sin_addr);
    if (bind(s, (struct sockaddr *)&me, sizeof(me))) { printf("bind failed: %d\n", WSAGetLastError()); return 1; }
    printf("listening\n");
    fflush(stdout);
    const ULONGLONG end = GetTickCount64() + 1000ull * (unsigned)atoi(argv[3]);
    while (GetTickCount64() < end) {
        fd_set r;
        FD_ZERO(&r);
        FD_SET(s, &r);
        struct timeval tv = {0, 200000};
        if (select(0, &r, NULL, NULL, &tv) <= 0) continue;
        uint8_t m[DNS_MSG_MAX];
        int fl = sizeof(from), n = recvfrom(s, (char *)m, sizeof(m), 0, (struct sockaddr *)&from, &fl);
        if (n < 0) continue;
        dns_verdict_t v;
        const size_t len = dns_answer(t, m, (size_t)n, sizeof(m), &v);
        printf("query %d bytes -> verdict %d, %u bytes\n", n, v, (unsigned)len);
        fflush(stdout);
        if (len) sendto(s, (const char *)m, (int)len, 0, (struct sockaddr *)&from, fl);
    }
    return 0;
}
