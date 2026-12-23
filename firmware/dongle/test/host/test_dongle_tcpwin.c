/*
 * Host unit test for the TCP window limit (components/dongle_net/dongle_tcpwin.c, CONFIG_DONGLE_TCPWIN) and its console
 * command. The real sources run against ESP-IDF's lwIP headers. Built with a rate of 4096 kbit/s, so 512 bytes = 1 ms.
 *
 * The last test closes the loop: senders that obey the windows, one FIFO of limited rate (the USB bus with the PC's
 * driver queue) and the code under test in between. It is a model; the delays on the real stick must be measured.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dongle_net.h"
#include "dongle_tcpwin.h"
#include "lwip/pbuf.h"
#include "lwip/prot/tcp.h"
#include "usb_ncm_netif.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define CHECK_EQ(a, b) do { long long a_ = (long long)(a), b_ = (long long)(b); if (a_ != b_) { \
    printf("FAIL %s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_); failures++; } } while (0)

/* ---------------------------------------------------------------- stubs */

static u32_t g_now = 5000;
u32_t sys_now(void) { return g_now; }
u32_t lwip_htonl(u32_t n) { return __builtin_bswap32(n); }
u16_t lwip_htons(u16_t n) { return __builtin_bswap16(n); }

u16_t pbuf_copy_partial(const struct pbuf *p, void *buf, u16_t len, u16_t offset)
{
    u16_t done = 0;
    for (; p && done < len; p = p->next) {
        for (u16_t i = 0; i < p->len && done < len; i++) {
            if (offset) offset--;
            else ((u8_t *)buf)[done++] = ((const u8_t *)p->payload)[i];
        }
    }
    return done;
}
err_t pbuf_take_at(struct pbuf *p, const void *data, u16_t len, u16_t offset)
{
    if ((u32_t)offset + len > p->tot_len) return ERR_MEM;
    u16_t done = 0;
    for (; p && done < len; p = p->next) {
        for (u16_t i = 0; i < p->len && done < len; i++) {
            if (offset) offset--;
            else ((u8_t *)p->payload)[i] = ((const u8_t *)data)[done++];
        }
    }
    return ERR_OK;
}

static usb_ncm_console_cb_t g_cb;
static char g_out[400];
esp_err_t usb_ncm_console_add(const char *word, usb_ncm_console_cb_t cb, void *ctx)
{
    CHECK(!strcmp(word, "lat") && !ctx);
    g_cb = cb;
    return ESP_OK;
}
void usb_ncm_console_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_out, sizeof(g_out), fmt, ap);
    va_end(ap);
}
void dongle_fwd_get_stats(dongle_fwd_stats_t *out) { memset(out, 0, sizeof(*out)); dongle_tcpwin_get_stats(out); }

/* ---------------------------------------------------------------- packets */

typedef struct { u32_t peer; u16_t pc_port, peer_port; } conn_t;     /* host order */
typedef struct {
    bool from_pc;
    u8_t flags;
    u32_t seq, ack;
    u16_t win, len;
    int ws;             /* window scale option + 1, 0 = no option */
    int ip_opt;         /* bytes of IP options */
    u16_t frag;
    int split;          /* second pbuf starts here, 0 = one pbuf */
} seg_t;

static void put32(u8_t *b, u32_t v) { b[0] = (u8_t)(v >> 24); b[1] = (u8_t)(v >> 16); b[2] = (u8_t)(v >> 8); b[3] = (u8_t)v; }
static u16_t get16(const u8_t *b) { return (u16_t)(b[0] << 8 | b[1]); }

/* Independent full checksum (RFC 1071) */
static u16_t tcp_csum(const u8_t *pkt, size_t len)
{
    const size_t hl = (size_t)(pkt[0] & 15) * 4;
    u32_t acc = 6 + (u32_t)(len - hl);
    for (size_t i = 12; i < 20; i += 2) acc += get16(pkt + i);
    for (size_t i = hl; i < len; i++) {
        if (i - hl == 16 || i - hl == 17) continue;
        acc += (i - hl) & 1 ? pkt[i] : (u32_t)pkt[i] << 8;
    }
    while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
    return (u16_t)~acc;
}

/* One segment through the code under test. Returns the window it has afterwards. Every call checks that nothing but the
 * window and the checksum changed, that the checksum is right, and that the window was not raised or closed. */
static u16_t pass(const conn_t *c, seg_t s)
{
    static u8_t in[1700], a[1700], b[1700], out[1700];
    const size_t hl = 20 + (size_t)s.ip_opt, thl = s.ws ? 24 : 20, len = hl + thl + s.len;
    memset(in, 0, len);
    in[0] = (u8_t)(0x40 | hl / 4);
    in[2] = (u8_t)(len >> 8); in[3] = (u8_t)len;
    in[6] = (u8_t)(s.frag >> 8); in[7] = (u8_t)s.frag;
    in[8] = 64; in[9] = 6;
    put32(in + (s.from_pc ? 12 : 16), 0xc0a84e02);
    put32(in + (s.from_pc ? 16 : 12), c->peer);
    u8_t *t = in + hl;
    const u16_t sp = s.from_pc ? c->pc_port : c->peer_port, dp = s.from_pc ? c->peer_port : c->pc_port;
    t[0] = (u8_t)(sp >> 8); t[1] = (u8_t)sp; t[2] = (u8_t)(dp >> 8); t[3] = (u8_t)dp;
    put32(t + 4, s.seq); put32(t + 8, s.ack);
    t[12] = (u8_t)(thl / 4 << 4); t[13] = s.flags;
    t[14] = (u8_t)(s.win >> 8); t[15] = (u8_t)s.win;
    if (s.ws) { t[20] = 1; t[21] = 3; t[22] = 3; t[23] = (u8_t)(s.ws - 1); }
    for (size_t i = 0; i < s.len; i++) t[thl + i] = (u8_t)(i * 7 + s.seq);
    const u16_t cs = tcp_csum(in, len);
    t[16] = (u8_t)(cs >> 8); t[17] = (u8_t)cs;

    const size_t first = s.split ? (size_t)s.split : len;
    struct pbuf q = { .payload = b, .tot_len = (u16_t)(len - first), .len = (u16_t)(len - first), .ref = 1 };
    struct pbuf p = { .next = first < len ? &q : NULL, .payload = a, .tot_len = (u16_t)len, .len = (u16_t)first, .ref = 1 };
    memcpy(a, in, first); memcpy(b, in + first, len - first);
    dongle_tcpwin_packet(&p, s.from_pc);
    CHECK(pbuf_copy_partial(&p, out, (u16_t)len, 0) == len);
    const u16_t win = get16(out + hl + 14);
    CHECK(win <= s.win && (win != 0 || s.win == 0));
    CHECK(tcp_csum(out, len) == get16(out + hl + 16));
    if (win == s.win) CHECK(!memcmp(in, out, len));
    memcpy(out + hl + 14, in + hl + 14, 4);
    CHECK(!memcmp(in, out, len));
    return win;
}

#define SEG(...) (seg_t){ __VA_ARGS__ }

/* SYN, SYN-ACK after rtt ms; scale -1 = no option. The PC starts at sequence number 1000, the peer at 9000. */
static void open_conn(const conn_t *c, int pc_scale, int peer_scale, u32_t rtt)
{
    pass(c, SEG(.from_pc = true, .flags = TCP_SYN, .seq = 1000, .win = 64240, .ws = pc_scale + 1));
    g_now += rtt;
    pass(c, SEG(.flags = TCP_SYN | TCP_ACK, .seq = 9000, .ack = 1001, .win = 65160, .ws = peer_scale + 1));
}

static dongle_fwd_stats_t stats(void) { dongle_fwd_stats_t s; dongle_fwd_get_stats(&s); return s; }
static u32_t peer_ip(int n) { return 0x64400000u + (u32_t)n; }      /* a fresh peer per test: no remembered round trip */
static void idle(void) { g_now += 2000; pass(&(conn_t){peer_ip(9999), 1, 1}, SEG(.from_pc = true, .flags = TCP_ACK)); }

/* limit = 512 bytes/ms * (rtt + 3 + delay) */
static u32_t expect(u32_t rtt, u32_t delay, u32_t n) { return 512 * (rtt + DONGLE_TCPWIN_USB_MS + delay) / n; }

/* ---------------------------------------------------------------- tests */

static void test_limit_and_scale(void)
{
    /* both directions, scaled: the ACK's window times the scale is the limit, rounded up to the scale's unit */
    conn_t c = {peer_ip(1), 50001, 22};
    idle();
    dongle_tcpwin_set_delay(30);
    open_conn(&c, 8, 7, 5);
    const u32_t want = expect(5, 30, 1);                                         /* 19456 */
    CHECK_EQ(want, 19456);
    /* the PC's SYN announced 64240 bytes: that edge stays until the peer's data has used it up */
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001, .win = 1024)), (64240 + 255) / 256);
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001 + 30000, .win = 1024)), (64240 + 255) / 256 - 30000 / 256);
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001 + 64000, .win = 1024)), want / 256);
    /* the SYN-ACK came after the first round-trip sample and is already lowered */
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 512)), want / 128);
    /* smaller windows and zero are left alone */
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001 + 200000, .win = 10)), 10);
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001 + 210000, .win = 0)), 0);
    /* RST, and a segment without ACK */
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK | TCP_RST, .seq = 1001, .ack = 9001 + 400000, .win = 1024)), 1024);
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_PSH, .seq = 1001, .win = 1024)), 1024);

    /* the peer does not scale: then neither side does */
    c = (conn_t){peer_ip(1), 50002, 22};
    open_conn(&c, 8, -1, 5);
    pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001, .win = 64240));
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001 + 100000, .win = 64240)), want);
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 65000)), want);
    /* the PC does not scale, the peer offers it */
    c = (conn_t){peer_ip(1), 50003, 22};
    open_conn(&c, -1, 7, 5);
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 65000)), want);
    /* scale 14: one unit is 16 KB; never rounded down to nothing */
    c = (conn_t){peer_ip(1), 50004, 22};
    open_conn(&c, 14, 14, 5);
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 100)), 2);

    /* off: nothing is touched, also on a connection that was limited before; on again */
    dongle_tcpwin_set_delay(0);
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001 + 100000, .win = 100)), 100);
    dongle_tcpwin_set_delay(30);
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001 + 100000 + 99 * 16384, .win = 100)), 2);
}

static void test_not_ours(void)
{
    /* start not seen (stick rebooted): untouched and counted */
    const conn_t c = {peer_ip(1), 51000, 22};
    dongle_fwd_stats_t a = stats();
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 1, .ack = 1, .win = 60000)), 60000);
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1, .ack = 1, .win = 60000, .len = 100)), 60000);
    CHECK_EQ(stats().win_untracked, a.win_untracked + 2);
    /* a SYN from the peer never starts an entry (NAPT lets none through) */
    pass(&c, SEG(.flags = TCP_SYN, .seq = 1, .win = 60000));
    CHECK_EQ(stats().win_flows, a.win_flows);
    /* fragments, IP options, header split over two pbufs at every offset */
    const conn_t d = {peer_ip(1), 51001, 22};
    open_conn(&d, 8, 8, 5);
    CHECK_EQ(pass(&d, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000, .len = 500, .frag = 0x2000)), 1000);
    CHECK_EQ(pass(&d, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000, .len = 500, .frag = 0x0010)), 1000);
    CHECK_EQ(pass(&d, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000, .len = 500, .frag = 0x4000)), 76);  /* DF */
    for (int split = 28; split < 48; split++) {
        CHECK_EQ(pass(&d, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000, .len = 7, .ip_opt = 8, .split = split)), 76);
    }
    /* lengths that do not fit: not read past the end, not changed */
    static u8_t raw[60], copy[60];
    for (int l = 20; l < 60; l++) {
        for (int off = 0; off < 16; off++) {
            memset(raw, 0, sizeof(raw));
            raw[0] = 0x45; raw[3] = 60; raw[9] = 6; raw[32] = (u8_t)(off << 4); raw[33] = TCP_SYN; raw[34] = 0xff;
            memset(raw + 40, 3, 20);
            memcpy(copy, raw, sizeof(raw));
            struct pbuf p = { .payload = raw, .len = (u16_t)l, .tot_len = (u16_t)l, .ref = 1 };
            dongle_tcpwin_packet(&p, false);
            CHECK(!memcmp(raw, copy, sizeof(raw)));
        }
    }
}

static void test_round_trip(void)
{
    /* no round trip known for the peer: not limited. The PC's SYN of the first connection is such a packet. */
    conn_t c = {peer_ip(20), 52000, 22};
    idle();
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_SYN, .seq = 1000, .win = 64240, .ws = 9)), 64240);
    /* repeated SYN: the answer is not used as a sample */
    g_now += 1000;
    CHECK_EQ(pass(&c, SEG(.from_pc = true, .flags = TCP_SYN, .seq = 1000, .win = 64240, .ws = 9)), 64240);
    g_now += 7;
    CHECK_EQ(pass(&c, SEG(.flags = TCP_SYN | TCP_ACK, .seq = 9000, .ack = 1001, .win = 65160, .ws = 9)), 65160);
    /* first data: 40 ms; the ACK that covers it is already limited with this value */
    pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = 1001, .ack = 9001, .win = 1000, .len = 100));
    g_now += 40;
    CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1101, .win = 1000)), (65160 - 100 + 255) / 256);
    CHECK_EQ(stats().win_rtt_ms, 40);
    /* the lowest of the last 8 counts */
    u32_t seq = 1101;
    static const u8_t ms[] = {12, 60, 200, 60, 60, 60, 60, 60, 60, 60};
    for (int i = 0; i < 10; i++) {
        pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = seq, .ack = 9001, .win = 1000, .len = 50));
        if (i == 5) {   /* sent again: no sample */
            g_now += 1;
            pass(&c, SEG(.from_pc = true, .flags = TCP_ACK, .seq = seq, .ack = 9001, .win = 1000, .len = 50));
        }
        g_now += ms[i];
        seq += 50;
        pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = seq, .win = 1000));
        CHECK_EQ(stats().win_rtt_ms, i < 9 ? 12 : 60);
    }
}

static void test_edge_never_back(void)
{
    /* the limit drops while a transfer runs: the window closes only as fast as data is acknowledged */
    const conn_t c = {peer_ip(30), 53000, 22};
    idle();
    dongle_tcpwin_set_delay(100);
    open_conn(&c, 0, 0, 5);
    u32_t ack = 1001, edge = 0;
    srand(1);
    for (int i = 0; i < 20000; i++) {
        if (rand() % 200 == 0) dongle_tcpwin_set_delay((u32_t)(rand() % 4 * 40));
        if (rand() % 10 == 0) g_now += 7;
        u32_t a = ack;
        if (rand() % 20 == 0) a -= (u32_t)(rand() % 3000);                      /* an older ACK, overtaken */
        else ack = a += (u32_t)(rand() % 2500);
        const u16_t win = (u16_t)(60000 + rand() % 5000);
        const u16_t out = pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = a, .win = win));
        /* only the receiver itself may take the edge back */
        if (i) CHECK((s32_t)(a + out - edge) >= 0 || out == win);
        if (!i || (s32_t)(a + out - edge) > 0) edge = a + out;
    }
    dongle_tcpwin_set_delay(30);
}

static void test_table(void)
{
    /* more connections than entries: the newest are followed, the rest pass untouched; the table never overflows */
    idle();
    for (int i = 0; i < 1000; i++) {
        const conn_t c = {peer_ip(1), (u16_t)(10000 + i), 443};
        g_now += 1;
        open_conn(&c, 8, 8, 5);
        CHECK_EQ(pass(&c, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000)), 76);
    }
    CHECK(stats().win_flows <= DONGLE_TCPWIN_FLOWS && stats().win_flows > DONGLE_TCPWIN_FLOWS * 3 / 4);
    CHECK_EQ(pass(&(conn_t){peer_ip(1), 10000, 443}, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000)), 1000);
    /* a connection in use is not thrown out by new ones */
    const conn_t keep = {peer_ip(1), 9000, 22};
    open_conn(&keep, 8, 8, 5);
    for (int i = 0; i < 1000; i++) {
        g_now += 1;
        pass(&(conn_t){peer_ip(1), (u16_t)(20000 + i), 443}, SEG(.from_pc = true, .flags = TCP_SYN, .seq = 1, .win = 100));
        CHECK_EQ(pass(&keep, SEG(.flags = TCP_ACK, .seq = 9001, .ack = 1001, .win = 1000)), 76);
    }
    /* same for peers: 8 are remembered */
    for (int i = 0; i < 50; i++) open_conn(&(conn_t){peer_ip(100 + i), 1000, 1}, 8, 8, 200);
    open_conn(&(conn_t){peer_ip(1), 9001, 22}, 8, 8, 9);
    CHECK_EQ(stats().win_rtt_ms, 9);
}

static void test_console(void)
{
    dongle_lat_cmd_start();
    CHECK(g_cb != NULL);
    g_cb("lat 45", NULL);  CHECK_EQ(stats().win_delay_ms, 45); CHECK(strstr(g_out, "LAT delay=45 ms |"));
    g_cb("lat", NULL);     CHECK_EQ(stats().win_delay_ms, 45); CHECK(strstr(g_out, "LAT delay=45 ms |"));
    g_cb("lat 0", NULL);   CHECK_EQ(stats().win_delay_ms, 0);  CHECK(strstr(g_out, "(off)"));
    static const char *const bad[] = {"lat x", "lat -5", "lat 501", "lat 30x", "lat 30 40", "lat 99999999999"};
    for (int i = 0; i < 6; i++) {
        g_cb(bad[i], NULL);
        CHECK(strstr(g_out, "ERR") && stats().win_delay_ms == 0);
    }
    g_cb("lat  30", NULL); CHECK_EQ(stats().win_delay_ms, 30);
}

/* ---------------------------------------------------------------- closed loop */

#define MODEL_MS    20000
#define WARMUP_MS   2000
#define MSS         1240
#define NQ          4096
typedef struct { int flow; u32_t end, at; u16_t len; } item_t;
typedef struct { conn_t c; bool up; u32_t nxt, edge, start, got, sent; } sender_t;

/* `n` transfers and one packet every 20 ms of an interactive connection share a FIFO that serves 512 bytes per ms. Then
 * base ms to the receiver and back. Returns the longest time an interactive packet waited in the FIFO. */
static u32_t model(sender_t *tx, int n, u32_t base, u32_t delay, u32_t *total)
{
    static item_t q[NQ], ack[NQ];
    u32_t qh = 0, qt = 0, ah = 0, at = 0, credit = 0, worst = 0;
    idle();
    dongle_tcpwin_set_delay(delay);
    for (int i = 0; i < n; i++) {
        open_conn(&tx[i].c, 0, 0, base);
        tx[i].nxt = tx[i].up ? 1001 : 9001;
        tx[i].edge = tx[i].nxt + 10 * MSS;          /* initial congestion window */
        tx[i].got = 0;
    }
    const u32_t t0 = g_now;
    for (; g_now - t0 < MODEL_MS; g_now++) {
        const u32_t t = g_now - t0;
        for (; ah != at && ack[ah % NQ].at == g_now; ah++) {
            sender_t *s = &tx[ack[ah % NQ].flow];
            const u32_t a = ack[ah % NQ].end;
            const u16_t w = pass(&s->c, SEG(.from_pc = !s->up, .flags = TCP_ACK, .seq = s->up ? 9001 : 1001, .ack = a, .win = 65535));
            s->edge = a + w;
            if (t >= WARMUP_MS) s->got += ack[ah % NQ].len;
        }
        if (t % 20 == 0) q[qt++ % NQ] = (item_t){-1, 0, g_now, 60};
        for (int i = 0; i < n; i++) {
            while (t >= tx[i].start && (s32_t)(tx[i].edge - tx[i].nxt) >= MSS) {
                tx[i].nxt += MSS;
                q[qt++ % NQ] = (item_t){i, tx[i].nxt, g_now, MSS};
            }
        }
        for (credit += 512; qh != qt && credit >= q[qh % NQ].len; qh++) {
            const item_t it = q[qh % NQ];
            credit -= it.len;
            if (it.flow < 0) {
                if (t >= WARMUP_MS && g_now - it.at > worst) worst = g_now - it.at;
                continue;
            }
            const sender_t *s = &tx[it.flow];
            pass(&s->c, SEG(.from_pc = s->up, .flags = TCP_ACK, .seq = it.end - it.len, .ack = s->up ? 9001 : 1001, .win = 65535, .len = it.len));
            ack[at++ % NQ] = (item_t){it.flow, it.end, g_now + base, it.len};
        }
        if (qh == qt && credit > 512) credit = 512;
    }
    *total = 0;
    for (int i = 0; i < n; i++) *total += tx[i].got;
    return worst;
}

static void test_closed_loop(void)
{
    const u32_t full = 512 * (MODEL_MS - WARMUP_MS);
    u32_t total;
    for (int up = 0; up < 2; up++) {
        for (u32_t base = 5; base <= 60; base += 55) {
            sender_t one[1] = {{.c = {peer_ip(200 + up * 10 + (int)base), 60000, 5201}, .up = up}};
            const u32_t off = model(one, 1, base, 0, &total), off_total = total;
            const u32_t on = model(one, 1, base, 30, &total);
            printf("model %s, round trip %2u ms: wait off %3u ms, on %2u ms; throughput off %3u %%, on %3u %%\n",
                   up ? "up  " : "down", (unsigned)base, (unsigned)off, (unsigned)on,
                   (unsigned)(off_total * 100ull / full), (unsigned)(total * 100ull / full));
            CHECK(off + base >= 110);           /* without the limit the model shows the problem */
            CHECK(on <= 30 + 5);
            CHECK(total >= off_total / 100 * 95);
        }
    }
    /* three transfers in both directions, starting one after the other: together no more delay than one, equal shares */
    sender_t three[3] = {{.c = {peer_ip(300), 60001, 5201}}, {.c = {peer_ip(300), 60002, 5201}, .up = true, .start = 300},
                         {.c = {peer_ip(300), 60003, 5201}, .start = 700}};
    const u32_t w = model(three, 3, 5, 30, &total);
    printf("model 3 transfers: wait %u ms; shares %u %u %u %%\n", (unsigned)w, (unsigned)(three[0].got * 100ull / full),
           (unsigned)(three[1].got * 100ull / full), (unsigned)(three[2].got * 100ull / full));
    CHECK(w <= 30 + 5);
    CHECK(total >= full / 100 * 95);
    for (int i = 0; i < 3; i++) CHECK(three[i].got > full / 4);
    CHECK_EQ(stats().win_bulk, 3);
    /* more transfers than the budget has segments for: the floor keeps each one running */
    static sender_t many[16];
    for (int i = 0; i < 16; i++) many[i] = (sender_t){.c = {peer_ip(301), (u16_t)(61000 + i), 5201}, .up = i & 1};
    const u32_t wm = model(many, 16, 5, 30, &total);
    u32_t least = full;
    for (int i = 0; i < 16; i++) least = many[i].got < least ? many[i].got : least;
    printf("model 16 transfers: wait %u ms; smallest share %u.%u %%\n", (unsigned)wm, (unsigned)(least * 100ull / full),
           (unsigned)(least * 1000ull / full % 10));
    CHECK(least > full / 32);
    CHECK(wm <= 16 * DONGLE_TCPWIN_FLOOR / 512 + 5);
    /* afterwards a new connection gets the whole budget again */
    idle();
    CHECK_EQ(stats().win_bulk, 0);
}

int main(void)
{
    test_limit_and_scale();
    test_not_ours();
    test_round_trip();
    test_edge_never_back();
    test_table();
    test_console();
    test_closed_loop();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures != 0;
}
