// Work package "names": a DNS responder for the tailnet's own names, on the USB network interface only.
//
// It knows the stick and the peers in MicroLink's table, answers from memory and never asks anybody else:
//   <machine>.<tailnet suffix>        A = its 100.x address; other types: no data; unknown machine: NXDOMAIN
//   d.c.b.100.in-addr.arpa            PTR, for 100.64.0.0/10
//   info.ts-dongle.internal           TXT "suffix=<tailnet suffix>" "self=<our machine name>" (for the setup scripts)
//   anything else                     REFUSED: the host must keep its own DNS servers for that
// Before the first netmap every question gets SERVFAIL, which hosts do not remember as "no such name".
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"
#include "microlink.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t queries;       // all datagrams to port 53 on the USB side
    uint32_t answered;      // with a record
    uint32_t nodata;        // the name exists, not with that type
    uint32_t nxdomain;
    uint32_t refused;       // not our business
    uint32_t not_ready;     // SERVFAIL: no netmap yet
    uint32_t malformed;     // FORMERR or NOTIMP
    uint32_t dropped;       // no reply at all: too short or long, a response, not sent to our address, no memory
    uint32_t updates;       // name tables taken over from MicroLink
    uint32_t names;         // in the table now, the stick included
    uint32_t skipped;       // peers left out of it: other tailnet's suffix, or a name DNS cannot carry
} dongle_dns_stats_t;

// Opens UDP port 53 on this interface only. Call once, after usb_ncm_start().
esp_err_t dongle_dns_start(esp_netif_t *usb);
// Takes MicroLink's names callback. Call once, after microlink_init() (before or after microlink_start()).
void dongle_dns_attach(microlink_t *ml);
void dongle_dns_get_stats(dongle_dns_stats_t *out);

#ifdef __cplusplus
}
#endif
