// Short delay for SSH while a large TCP transfer runs (CONFIG_DONGLE_TCPWIN).
//
// Where the delay is: every packet crosses the full-speed USB bus twice, and both directions share it. A transfer keeps
// one TCP window (64 KB and more) on the way, and all of it queues for that bus, mainly in the PC's USB network driver
// (one FIFO, up to 128 NTBs). The stick's own transmit queue holds one frame at most, so priorities there change nothing.
// The one thing the stick can control is how much data is on the way.
//
// How: the receive window in forwarded ACKs is lowered to
//     rate * (round trip without load + allowed delay) / number of large transfers
// Both directions work the same: the PC's ACKs limit a download, the peer's ACKs limit an upload. The sender keeps the
// rest in its own socket buffer. Interactive connections never have that much on the way, so they are not affected.
//
// Rules this file keeps:
//  - A window is only lowered, never raised, never to zero, and not below DONGLE_TCPWIN_FLOOR.
//  - The right edge (ACK number + window) a sender has seen never moves back (RFC 9293 3.8.6): when the limit drops,
//    the window closes as data is acknowledged.
//  - A connection whose SYN and SYN-ACK did not pass here is left alone: its window scale is unknown. NAPT needs the SYN
//    as well, so that only happens after DONGLE_TCPWIN_FLOWS other connections.
//  - Without a round-trip time for the peer nothing is limited.
//
// Round trip: from a SYN or data segment of the PC to the ACK that covers it, seen from the stick. Only while no large
// transfer runs, otherwise the queue would be measured as well and the limit would creep up. The lowest of the last 8
// samples counts: single ones are too long (delayed ACK, first packet waiting for a WireGuard handshake).
#include "dongle_tcpwin.h"

#include <string.h>
#include "lwip/ip.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/sys.h"
#include "sdkconfig.h"

#define TCP_HLEN_MIN    20
#define TCP_HLEN_MAX    60
#define WAYS            4                       // a connection can sit in 4 places; the one idle for longest makes room
#define BYTES_PER_MS    (CONFIG_DONGLE_TCPWIN_RATE_KBPS / 8)
#define RTT_MAX_MS      2000
#define SAMPLES         8
#define NO_SCALE        0xff

_Static_assert(DONGLE_TCPWIN_FLOWS % WAYS == 0, "DONGLE_TCPWIN_FLOWS must be a multiple of WAYS");

typedef struct {
    u32_t pc, peer;             // network order; pc 0 = free
    u16_t pc_port, peer_port;   // network order
    u32_t used;                 // sys_now() of the last packet
    u32_t bytes;                // payload in this tick
    u32_t syn_seq;              // the PC's SYN, to tell a repeated one from a new connection
    u32_t snd_max;              // end of the newest data the PC has sent
    u32_t rtt_seq, rtt_t;       // sample in progress: waits for the ACK of rtt_seq
    u32_t edge[2];              // highest right edge shown to the sender; [1]: by the PC, [0]: by the peer. Until the
                                // SYN-ACK tells the peer's sequence number, [1] is only the window of the PC's SYN
    u8_t scale[2];              // window scale, same index
    bool ready;                 // SYN-ACK seen, scales and edges known
    bool sampling;
    bool bulk;                  // was a large transfer in the last tick
} flow_t;

typedef struct {
    u32_t ip, used;
    u16_t ms[SAMPLES];
    u8_t n, next;
} peer_t;

static flow_t s_flow[DONGLE_TCPWIN_FLOWS];
static peer_t s_peer[DONGLE_TCPWIN_PEERS];
static u32_t s_tick, s_tick_bytes;
static u32_t s_bulk;                            // large transfers in the last tick
static volatile u32_t s_delay_ms = CONFIG_DONGLE_TCPWIN_DELAY_MS;
static struct { u32_t lowered, untracked, limit, rtt; } s_st;

static u32_t get32(const u8_t *b) { return (u32_t)b[0] << 24 | (u32_t)b[1] << 16 | (u32_t)b[2] << 8 | b[3]; }

// ---------------------------------------------------------------- connections

static flow_t *flow_set(u32_t pc, u32_t peer, u16_t pc_port, u16_t peer_port)
{
    u32_t h = pc ^ peer ^ ((u32_t)pc_port << 16 | peer_port);
    h *= 2654435761u;                           // every input bit reaches only the bits above it: use the top ones
    return &s_flow[((uint64_t)h * (DONGLE_TCPWIN_FLOWS / WAYS) >> 32) * WAYS];
}

// The connection's entry. With `create`, an entry is made if there is none.
static flow_t *flow_get(u32_t pc, u32_t peer, u16_t pc_port, u16_t peer_port, u32_t now, bool create)
{
    flow_t *const set = flow_set(pc, peer, pc_port, peer_port), *oldest = set;
    for (flow_t *f = set; f < set + WAYS; f++) {
        if (f->pc == pc && f->peer == peer && f->pc_port == pc_port && f->peer_port == peer_port) {
            return f;
        }
        if (oldest->pc && (!f->pc || now - f->used > now - oldest->used)) {
            oldest = f;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->pc = pc;
    oldest->peer = peer;
    oldest->pc_port = pc_port;
    oldest->peer_port = peer_port;
    return oldest;
}

static void tick(u32_t now)
{
    const u32_t dt = now - s_tick;
    if (dt < DONGLE_TCPWIN_TICK_MS) {
        return;
    }
    s_tick = now;
    s_tick_bytes = 0;
    s_bulk = 0;
    for (flow_t *f = s_flow; f < s_flow + DONGLE_TCPWIN_FLOWS; f++) {
        // dt is longer than a tick after a pause without packets
        f->bulk = f->pc && (uint64_t)f->bytes * DONGLE_TCPWIN_TICK_MS >= (uint64_t)DONGLE_TCPWIN_BULK * dt;
        f->bytes = 0;
        s_bulk += f->bulk;
    }
}

// ---------------------------------------------------------------- round trip per peer

static peer_t *peer_get(u32_t ip, u32_t now, bool create)
{
    peer_t *oldest = s_peer;
    for (peer_t *e = s_peer; e < s_peer + DONGLE_TCPWIN_PEERS; e++) {
        if (e->ip == ip) {
            e->used = now;
            return e;
        }
        if (oldest->ip && (!e->ip || now - e->used > now - oldest->used)) {
            oldest = e;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->ip = ip;
    oldest->used = now;
    return oldest;
}

static void rtt_sample(u32_t ip, u32_t ms, u32_t now)
{
    const bool busy = s_bulk || s_tick_bytes >= DONGLE_TCPWIN_BULK;
    peer_t *e = peer_get(ip, now, false);
    if (ms > RTT_MAX_MS || (busy && e)) {
        return;
    }
    if (busy) {
        // First contact during a transfer. A packet meets half of the queue on the way to the peer and back.
        ms = ms > s_delay_ms / 2 ? ms - s_delay_ms / 2 : 0;
    }
    e = e ? e : peer_get(ip, now, true);
    e->ms[e->next] = (u16_t)ms;
    e->next = (u8_t)((e->next + 1) % SAMPLES);
    e->n = (u8_t)(e->n < SAMPLES ? e->n + 1 : SAMPLES);
}

static bool rtt_get(u32_t ip, u32_t now, u32_t *ms)
{
    const peer_t *e = peer_get(ip, now, false);
    if (!e) {
        return false;
    }
    u16_t low = e->ms[0];
    for (u8_t i = 1; i < e->n; i++) {
        low = e->ms[i] < low ? e->ms[i] : low;
    }
    *ms = low;
    return true;
}

// ---------------------------------------------------------------- window

// Bytes this connection may have on the way; 0 = no limit.
static u32_t limit_for(const flow_t *f, u32_t now)
{
    const u32_t delay = s_delay_ms;
    u32_t rtt;
    if (!delay || !rtt_get(f->peer, now, &rtt)) {
        return 0;
    }
    // A connection that is not (yet) a large transfer gets the share it would have as one more of them
    u32_t limit = BYTES_PER_MS * (rtt + DONGLE_TCPWIN_USB_MS + delay) / (s_bulk + !f->bulk);
    limit = limit < DONGLE_TCPWIN_FLOOR ? DONGLE_TCPWIN_FLOOR : limit;
    s_st.limit = limit;
    s_st.rtt = rtt;
    return limit;
}

// The window field to send instead of `win` (never 0, never above it). `shown`: bytes from the ACK number to the right
// edge the sender already knows, 0 or less if there is none.
static u16_t lower_window(const flow_t *f, u16_t win, u8_t scale, s32_t shown, u32_t now)
{
    const u32_t limit = limit_for(f, now);
    const u32_t want = shown > 0 && (u32_t)shown > limit ? (u32_t)shown : limit;    // the edge must not move back
    if (!limit || want >= (u32_t)win << scale) {
        return win;
    }
    return (u16_t)((want + (1u << scale) - 1) >> scale);
}

// Window scale option of a SYN or SYN-ACK; NO_SCALE without one or with malformed options.
static u8_t scale_option(const u8_t *t, u16_t thlen)
{
    for (u16_t i = TCP_HLEN_MIN; i < thlen && t[i] != 0;) {
        if (t[i] == 1) {
            i++;
            continue;
        }
        if (i + 1 >= thlen || t[i + 1] < 2 || i + t[i + 1] > thlen) {
            break;
        }
        if (t[i] == 3 && t[i + 1] == 3) {
            return t[i + 2] > 14 ? 14 : t[i + 2];       // RFC 7323 2.3
        }
        i = (u16_t)(i + t[i + 1]);
    }
    return NO_SCALE;
}

void dongle_tcpwin_packet(struct pbuf *p, bool from_pc)
{
    const struct ip_hdr *iph = (const struct ip_hdr *)p->payload;
    if (IPH_PROTO(iph) != IP_PROTO_TCP || (IPH_OFFSET(iph) & PP_HTONS(IP_OFFMASK | IP_MF)) != 0) {
        return;
    }
    const u16_t hlen = IPH_HL_BYTES(iph);
    const u16_t iplen = lwip_ntohs(IPH_LEN(iph));
    u8_t t[TCP_HLEN_MAX];
    if (iplen < hlen + TCP_HLEN_MIN || p->tot_len < iplen || pbuf_copy_partial(p, t, TCP_HLEN_MIN, hlen) != TCP_HLEN_MIN) {
        return;
    }
    const u16_t thlen = (u16_t)((t[12] >> 4) * 4);
    if (thlen < TCP_HLEN_MIN || hlen + thlen > iplen) {
        return;
    }
    const u8_t flags = t[13];
    const u32_t seq = get32(t + 4), ack = get32(t + 8), now = sys_now();
    const u32_t len = (u32_t)(iplen - hlen - thlen);
    u16_t port[2];
    memcpy(port, t, 4);
    const u32_t pc = from_pc ? iph->src.addr : iph->dest.addr, peer = from_pc ? iph->dest.addr : iph->src.addr;

    tick(now);
    const bool syn = (flags & TCP_SYN) != 0, first = syn && from_pc && !(flags & TCP_ACK);
    flow_t *f = flow_get(pc, peer, port[!from_pc], port[from_pc], now, first);
    if (!f) {
        s_st.untracked++;
        return;
    }
    f->used = now;
    f->bytes += len;
    s_tick_bytes += len;

    if (syn && thlen > TCP_HLEN_MIN &&
        pbuf_copy_partial(p, t + TCP_HLEN_MIN, (u16_t)(thlen - TCP_HLEN_MIN), (u16_t)(hlen + TCP_HLEN_MIN)) !=
            thlen - TCP_HLEN_MIN) {
        return;
    }
    if (first) {
        const bool repeated = f->snd_max && f->syn_seq == seq;
        if (!repeated || f->ready) {
            f->edge[1] = 0;
        }
        f->scale[1] = scale_option(t, thlen);
        f->ready = f->bulk = false;
        f->syn_seq = seq;
        f->snd_max = f->rtt_seq = seq + 1;
        f->rtt_t = now;
        f->sampling = !repeated;                // the answer could belong to either of them
    }
    if (from_pc && !first && len) {
        const u32_t end = seq + len;
        if ((s32_t)(end - f->snd_max) <= 0) {
            f->sampling = false;                // sent again: the ACK could belong to either of them
        } else {
            f->snd_max = end;
            if (!f->sampling) {
                f->sampling = true;
                f->rtt_seq = end;
                f->rtt_t = now;
            }
        }
    }
    if (!from_pc && (flags & TCP_ACK) && f->sampling && (s32_t)(ack - f->rtt_seq) >= 0) {
        f->sampling = false;
        rtt_sample(peer, now - f->rtt_t, now);
    }

    if (syn && !from_pc && (flags & TCP_ACK) && !f->ready) {
        // Scaling is used only if both ends offer it
        const u8_t scale = scale_option(t, thlen);
        const bool both = scale != NO_SCALE && f->scale[1] != NO_SCALE;
        f->scale[0] = both ? scale : 0;
        f->scale[1] = both ? f->scale[1] : 0;
        f->edge[1] += seq + 1;
        f->edge[0] = ack;
        f->ready = true;
    }

    const u16_t win = (u16_t)(t[14] << 8 | t[15]);
    if (!win || (flags & TCP_RST) || !(first || (f->ready && (flags & TCP_ACK)))) {
        return;
    }
    // The window in a SYN is not scaled (RFC 7323 2.2). The one in the PC's SYN has no ACK number yet.
    const u8_t scale = syn ? 0 : f->scale[from_pc];
    const u32_t base = first ? 0 : ack;
    const u16_t out = lower_window(f, win, scale, (s32_t)(f->edge[from_pc] - base), now);
    const u32_t edge = base + ((u32_t)out << scale);
    if ((s32_t)(edge - f->edge[from_pc]) > 0) {
        f->edge[from_pc] = edge;
    }
    if (out == win) {
        return;
    }
    // One's-complement update of the checksum (RFC 1624 eq. 3); the window is one aligned word
    u32_t sum = (u16_t)~(t[16] << 8 | t[17]) + (u32_t)(u16_t)~win + out;
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    sum = ~sum;
    const u8_t w[4] = { (u8_t)(out >> 8), (u8_t)out, (u8_t)(sum >> 8), (u8_t)sum };
    pbuf_take_at(p, w, 4, (u16_t)(hlen + 14));
    s_st.lowered++;
}

// ---------------------------------------------------------------- any task

void dongle_tcpwin_set_delay(uint32_t ms)
{
    s_delay_ms = ms;
}

void dongle_tcpwin_get_stats(dongle_fwd_stats_t *out)
{
    // Single 32-bit reads of values the lwIP thread writes; a snapshot across them is not needed
    out->win_delay_ms = s_delay_ms;
    out->win_lowered = s_st.lowered;
    out->win_untracked = s_st.untracked;
    out->win_bulk = s_bulk;
    out->win_limit = s_st.limit;
    out->win_rtt_ms = s_st.rtt;
    for (const flow_t *f = s_flow; f < s_flow + DONGLE_TCPWIN_FLOWS; f++) {
        out->win_flows += f->pc != 0;
    }
}
