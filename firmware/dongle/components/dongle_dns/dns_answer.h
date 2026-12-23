// Questions in, answers out: no lwIP, no ESP-IDF, no allocation, no global state. See dns_answer.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DNS_MSG_MAX     512     // RFC 1035 UDP limit, for questions and answers alike
#define DNS_TTL_S       30      // a machine that registers again gets a new address
#define DNS_NEG_TTL_S   5       // a machine that has just joined must not stay unknown for long
#define DNS_SUFFIX_MAX  200     // text; keeps every answer below DNS_MSG_MAX
#define DNS_INFO_NAME   "info.ts-dongle.internal"

typedef struct {
    uint32_t ip;                // host byte order
    bool online;
    uint8_t len;                // 1..63
    char label[63];             // lower case, not NUL-terminated
} dns_host_t;

typedef struct {
    char suffix[DNS_SUFFIX_MAX + 1];        // "tail12345.ts.net", lower case
    uint8_t wire[DNS_SUFFIX_MAX + 2];       // the same as length-prefixed labels, root byte included
    uint8_t wire_len;
    uint16_t cap, n, skipped;
    dns_host_t host[];                      // host[0] is the stick
} dns_table_t;

static inline size_t dns_table_size(unsigned hosts)
{
    return sizeof(dns_table_t) + hosts * sizeof(dns_host_t);
}

// t must have room for cap hosts (dns_table_size). self_name is the stick's full name; what follows its first dot is
// the suffix. False if there is no suffix or it cannot be used: t must not be used then.
bool dns_table_init(dns_table_t *t, unsigned cap, const char *self_name, uint32_t self_ip);
// name is a peer's full name as MicroLink stores it: possibly cut off after field_len characters. Peers with another
// suffix, an unusable name or no address are counted as skipped.
void dns_table_add(dns_table_t *t, const char *name, size_t field_len, uint32_t ip, bool online);

typedef enum {
    DNS_DROP, DNS_FORMERR, DNS_NOTIMP, DNS_REFUSED, DNS_SERVFAIL, DNS_NXDOMAIN, DNS_NODATA, DNS_ANSWER,
} dns_verdict_t;

// m holds a question of qlen bytes and has room for cap (>= DNS_MSG_MAX) bytes; the reply is written over it.
// t may be NULL (names not known yet). Returns the length of the reply, 0 = send nothing.
size_t dns_answer(const dns_table_t *t, uint8_t *m, size_t qlen, size_t cap, dns_verdict_t *verdict);
