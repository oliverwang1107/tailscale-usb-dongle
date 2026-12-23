// STUN binding request and answer (RFC 5389), only what the uplink probe needs. Pure code, tested on the host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LINK_STUN_REQUEST_SIZE 40
#define LINK_STUN_TXID_SIZE    12

// Tailscale's STUN servers only answer requests with SOFTWARE "tailnode" and a FINGERPRINT (net/stun/stun.go).
void link_stun_request(uint8_t out[LINK_STUN_REQUEST_SIZE], const uint8_t txid[LINK_STUN_TXID_SIZE]);

// True if this is the answer to txid and holds an IPv4 address. ip in host byte order.
bool link_stun_answer(const uint8_t *d, size_t len, const uint8_t txid[LINK_STUN_TXID_SIZE], uint32_t *ip, uint16_t *port);
