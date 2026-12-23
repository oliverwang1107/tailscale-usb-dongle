// Work package D, phase 3 (D30): traffic above the WireGuard MTU (1280).
//
// 1. TCP MSS clamp. Forwarded SYN and SYN-ACK segments, both directions, get their MSS option lowered to
//    DONGLE_MSS_MAX (1240 = 1280 - 20 - 20); never raised. The TCP checksum is adjusted incrementally (RFC 1624).
//    Left exactly as they are: segments without an MSS option, malformed or truncated options, non-first
//    fragments. The TCP header may span pbufs: it is read with pbuf_copy_partial and the changed bytes are written
//    back with pbuf_take_at.
// 2. "Fragmentation needed". A DF packet from the host that is larger than the tunnel's MTU is answered with ICMP
//    type 3 code 4 carrying the next-hop MTU, quoting the packet as the host sent it. lwIP's own answer
//    (ip4_forward -> icmp_dest_unreach) comes after NAPT has rewritten the source, so it went to the stick itself
//    and carried no MTU; this one is sent from the forwarding hook, before NAPT. Rate-limited.
// Both run in the lwIP thread, called from dongle_hook_ip4_canforward() for packets the D28 rules already allow.
#include <string.h>
#include "dongle_mtu.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip.h"
#include "lwip/ip4.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/sys.h"

#define TCP_HLEN_MIN 20
#define TCP_HLEN_MAX 60

// One's-complement update of a 16-bit checksum when one 16-bit word of the covered data changes (RFC 1624 eq. 3).
static u16_t csum_replace(u16_t check, u16_t old_word, u16_t new_word)
{
    u32_t sum = (u16_t)~check + (u32_t)(u16_t)~old_word + new_word;
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    return (u16_t)~sum;
}

dongle_mss_result_t dongle_mss_clamp(struct pbuf *p, u16_t max_mss)
{
    const struct ip_hdr *iph = (const struct ip_hdr *)p->payload;
    if (IPH_PROTO(iph) != IP_PROTO_TCP) {
        return DONGLE_MSS_NOT_SYN;
    }
    if ((IPH_OFFSET(iph) & PP_HTONS(IP_OFFMASK)) != 0) {
        return DONGLE_MSS_NOT_SYN;      // not the first fragment: no TCP header here
    }
    const u16_t hlen = IPH_HL_BYTES(iph);
    const u16_t iplen = lwip_ntohs(IPH_LEN(iph));
    u8_t t[TCP_HLEN_MAX];
    if (iplen < hlen + TCP_HLEN_MIN || p->tot_len < hlen + TCP_HLEN_MIN ||
        pbuf_copy_partial(p, t, TCP_HLEN_MIN, hlen) != TCP_HLEN_MIN) {
        return DONGLE_MSS_MALFORMED;    // truncated TCP header (e.g. a tiny first fragment)
    }
    const u8_t flags = t[13];
    if (!(flags & TCP_SYN) || (flags & TCP_RST)) {
        return DONGLE_MSS_NOT_SYN;
    }
    const u16_t thlen = (u16_t)((t[12] >> 4) * 4);
    if (thlen < TCP_HLEN_MIN || hlen + thlen > iplen || hlen + thlen > p->tot_len) {
        return DONGLE_MSS_MALFORMED;
    }
    if (thlen > TCP_HLEN_MIN &&
        pbuf_copy_partial(p, t + TCP_HLEN_MIN, thlen - TCP_HLEN_MIN, hlen + TCP_HLEN_MIN) != thlen - TCP_HLEN_MIN) {
        return DONGLE_MSS_MALFORMED;
    }
    // Pass 1: walk all options. Anything malformed leaves the segment untouched.
    u16_t mss_at[TCP_HLEN_MAX / 4];
    int n_mss = 0;
    for (u16_t i = TCP_HLEN_MIN; i < thlen;) {
        const u8_t kind = t[i];
        if (kind == 0) {                // end of option list
            break;
        }
        if (kind == 1) {                // NOP
            i++;
            continue;
        }
        if (i + 1 >= thlen) {
            return DONGLE_MSS_MALFORMED;
        }
        const u8_t len = t[i + 1];
        if (len < 2 || i + len > thlen) {
            return DONGLE_MSS_MALFORMED;
        }
        if (kind == 2) {
            if (len != 4) {
                return DONGLE_MSS_MALFORMED;
            }
            mss_at[n_mss++] = (u16_t)(i + 2);
        }
        i = (u16_t)(i + len);
    }
    if (n_mss == 0) {
        return DONGLE_MSS_ABSENT;
    }
    // Pass 2: lower every MSS option above the limit.
    bool changed = false;
    u16_t check = (u16_t)(t[16] << 8 | t[17]);
    for (int k = 0; k < n_mss; k++) {
        const u16_t o = mss_at[k];
        const u16_t mss = (u16_t)(t[o] << 8 | t[o + 1]);
        if (mss <= max_mss) {
            continue;
        }
        // Checksum words are aligned to even offsets. After NOPs the value can sit at an odd offset o and then
        // touches two words, (o-1, o) and (o+1, o+2); o+2 is still inside the header (thlen is even).
        const u16_t w0 = (u16_t)(o & ~1u);
        const int words = (o & 1) ? 2 : 1;
        u16_t old_words[2];
        for (int w = 0; w < words; w++) {
            old_words[w] = (u16_t)(t[w0 + 2 * w] << 8 | t[w0 + 2 * w + 1]);
        }
        t[o] = (u8_t)(max_mss >> 8);
        t[o + 1] = (u8_t)max_mss;
        for (int w = 0; w < words; w++) {
            check = csum_replace(check, old_words[w], (u16_t)(t[w0 + 2 * w] << 8 | t[w0 + 2 * w + 1]));
        }
        if (pbuf_take_at(p, t + o, 2, (u16_t)(hlen + o)) != ERR_OK) {
            return DONGLE_MSS_MALFORMED;    // cannot happen after the length checks above
        }
        changed = true;
    }
    if (!changed) {
        return DONGLE_MSS_UNCHANGED;
    }
    t[16] = (u8_t)(check >> 8);
    t[17] = (u8_t)check;
    pbuf_take_at(p, t + 16, 2, (u16_t)(hlen + 16));
    return DONGLE_MSS_CLAMPED;
}

bool dongle_too_big_df(const struct pbuf *p, u16_t mtu)
{
    const struct ip_hdr *iph = (const struct ip_hdr *)p->payload;
    return mtu && lwip_ntohs(IPH_LEN(iph)) > mtu && (IPH_OFFSET(iph) & PP_HTONS(IP_DF));
}

// Token bucket: DONGLE_FRAG_ICMP_PER_S per second, bursts of the same size.
static bool rate_ok(void)
{
    static u32_t last, tokens = DONGLE_FRAG_ICMP_PER_S * 1000u;
    static bool started;
    const u32_t now = sys_now();
    const u32_t full = DONGLE_FRAG_ICMP_PER_S * 1000u;
    if (!started) {
        started = true;
        last = now;
    }
    const u32_t dt = now - last;
    last = now;
    tokens = dt >= 1000u ? full : tokens + dt * DONGLE_FRAG_ICMP_PER_S;
    if (tokens > full) {
        tokens = full;
    }
    if (tokens < 1000u) {
        return false;
    }
    tokens -= 1000u;
    return true;
}

dongle_frag_result_t dongle_send_frag_needed(struct pbuf *p, struct netif *in, u16_t mtu)
{
    const struct ip_hdr *iph = (const struct ip_hdr *)p->payload;
    const u16_t hlen = IPH_HL_BYTES(iph);
    const u16_t iplen = lwip_ntohs(IPH_LEN(iph));
    ip4_addr_t src;
    ip4_addr_copy(src, iph->src);
    // RFC 1122 3.2.2: never about a non-first fragment, never to a broadcast/multicast/unspecified source, never
    // about an ICMP error message.
    if ((IPH_OFFSET(iph) & PP_HTONS(IP_OFFMASK)) != 0 || ip4_addr_isany_val(src) ||
        ip4_addr_isbroadcast(&src, in) || ip4_addr_ismulticast(&src)) {
        return DONGLE_FRAG_NOT_SENT;
    }
    if (IPH_PROTO(iph) == IP_PROTO_ICMP) {
        const u8_t type = pbuf_get_at(p, hlen);
        if (type == ICMP_DUR || type == ICMP_SQ || type == ICMP_RD || type == ICMP_TE || type == ICMP_PP) {
            return DONGLE_FRAG_NOT_SENT;
        }
    }
    if (!rate_ok()) {
        return DONGLE_FRAG_RATE_LIMITED;
    }
    // ICMP header (8) + the IP header as it arrived + the first 8 bytes of its payload (RFC 792): the host matches
    // it to its socket by its own source address and port, which NAPT has not touched yet.
    u16_t quote = (u16_t)(hlen + 8);
    if (quote > iplen) {
        quote = iplen;
    }
    struct pbuf *q = pbuf_alloc(PBUF_IP, (u16_t)(8 + quote), PBUF_RAM);
    if (!q) {
        return DONGLE_FRAG_NOT_SENT;
    }
    u8_t *b = (u8_t *)q->payload;
    memset(b, 0, 8);
    b[0] = ICMP_DUR;
    b[1] = ICMP_DUR_FRAG;
    b[6] = (u8_t)(mtu >> 8);
    b[7] = (u8_t)mtu;
    pbuf_copy_partial(p, b + 8, quote, 0);
    const u16_t ck = inet_chksum(b, (u16_t)(8 + quote));
    memcpy(b + 2, &ck, 2);      // inet_chksum returns it in network order
    const err_t err = ip4_output_if(q, netif_ip4_addr(in), &src, ICMP_TTL, 0, IP_PROTO_ICMP, in);
    pbuf_free(q);
    return err == ERR_OK ? DONGLE_FRAG_SENT : DONGLE_FRAG_NOT_SENT;
}
