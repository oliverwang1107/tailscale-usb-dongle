/*
 * Host unit test for components/dongle_dns (work package "names"):
 *  - every kind of question and its answer, checked with a separate reply parser below;
 *  - names: case, duplicates, renames, peers coming and going, other tailnets, names cut off by MicroLink;
 *  - hostile input: each malformed case by hand, every truncation of valid questions, 3 million random or damaged
 *    packets. The message buffer ends at a no-access page, and each packet is answered twice with different bytes
 *    behind it: a read past the end of the question would change the reply;
 *  - the lwIP side: only the USB netif and only the stick's own address, nothing leaks.
 * The real sources are compiled against ESP-IDF's lwIP headers and MicroLink's public header; what they call is
 * stubbed below (single-threaded; tcpip_callback runs the call at once).
 * All names and addresses are made up.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include "../../components/dongle_dns/dns_answer.h"
#include "dongle_dns.h"
#include "esp_heap_caps.h"
#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

uint8_t *guarded_buffer(size_t size);       /* guard_page.c: the byte after the last one is not accessible */

/* ---------------------------------------------------------------- stubs */

int g_heap_fail, g_heap_live;
struct ip_globals ip_data;
const ip_addr_t ip_addr_any = IPADDR4_INIT(0);
u32_t lwip_htonl(u32_t n) { return __builtin_bswap32(n); }
u16_t lwip_htons(u16_t n) { return __builtin_bswap16(n); }
void *esp_netif_get_netif_impl(esp_netif_t *e) { return e; }

static bool g_tcpip_fail;
err_t tcpip_callback(tcpip_callback_fn fn, void *ctx)
{
    if (g_tcpip_fail) return ERR_MEM;
    fn(ctx);
    return ERR_OK;
}

static struct udp_pcb g_pcb;
static udp_recv_fn g_recv;
static const struct netif *g_bound_netif;
static bool g_bind_fail;
static int g_pbufs, g_pbuf_fail;
static struct { int n; uint8_t data[600]; size_t len; uint32_t dst; u16_t port; struct netif *nif; } g_sent;

struct udp_pcb *udp_new_ip_type(u8_t type) { (void)type; memset(&g_pcb, 0, sizeof(g_pcb)); return &g_pcb; }
err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ip, u16_t port)
{
    (void)ip;
    pcb->local_port = port;
    return g_bind_fail ? ERR_USE : ERR_OK;
}
void udp_bind_netif(struct udp_pcb *pcb, const struct netif *netif) { (void)pcb; g_bound_netif = netif; }
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *arg) { (void)pcb; (void)arg; g_recv = recv; }
void udp_remove(struct udp_pcb *pcb) { (void)pcb; }
err_t udp_sendto_if(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst, u16_t port, struct netif *nif)
{
    (void)pcb;
    g_sent.n++;
    g_sent.len = p->tot_len < sizeof(g_sent.data) ? p->tot_len : sizeof(g_sent.data);
    memcpy(g_sent.data, p->payload, g_sent.len);
    g_sent.dst = ip4_addr_get_u32(ip_2_ip4(dst));
    g_sent.port = port;
    g_sent.nif = nif;
    return ERR_OK;
}

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type)
{
    (void)layer; (void)type;
    if (g_pbuf_fail) return NULL;
    struct pbuf *p = calloc(1, sizeof(*p) + length);
    p->payload = (u8_t *)(p + 1);
    p->len = p->tot_len = length;
    p->ref = 1;
    g_pbufs++;
    return p;
}
u8_t pbuf_free(struct pbuf *p)
{
    while (p) {
        struct pbuf *n = p->next;
        free(p);
        g_pbufs--;
        p = n;
    }
    return 1;
}
void pbuf_realloc(struct pbuf *p, u16_t len) { assert(len <= p->len && !p->next); p->len = p->tot_len = len; }
u16_t pbuf_copy_partial(const struct pbuf *p, void *buf, u16_t len, u16_t offset)
{
    u16_t done = 0;
    for (; p && done < len; p = p->next) {
        if (offset >= p->len) { offset = (u16_t)(offset - p->len); continue; }
        u16_t n = (u16_t)(p->len - offset);
        if (n > len - done) n = (u16_t)(len - done);
        memcpy((u8_t *)buf + done, (const u8_t *)p->payload + offset, n);
        done = (u16_t)(done + n);
        offset = 0;
    }
    return done;
}

/* MicroLink: a peer table the test edits; the callback is only ever run "on the wg_mgr task", i.e. from sync() */
static microlink_peer_info_t g_peers[80];
static int g_peer_count;
static uint32_t g_vpn_ip;
static const char *g_self;
static microlink_names_cb_t g_names_cb;
static void *g_names_ctx;
int microlink_get_peer_count(const microlink_t *ml) { (void)ml; return g_peer_count; }
uint32_t microlink_get_vpn_ip(const microlink_t *ml) { (void)ml; return g_vpn_ip; }
esp_err_t microlink_get_peer_info(const microlink_t *ml, int i, microlink_peer_info_t *info)
{
    (void)ml;
    if (i < 0 || i >= g_peer_count) return ESP_ERR_INVALID_ARG;
    *info = g_peers[i];
    return ESP_OK;
}
esp_err_t microlink_get_self_name(microlink_t *ml, char *buf, size_t len)
{
    (void)ml;
    if (!g_self) return 0x105;
    assert(strlen(g_self) < len);
    strcpy(buf, g_self);
    return ESP_OK;
}
void microlink_set_names_callback(microlink_t *ml, microlink_names_cb_t cb, void *ctx) { (void)ml; g_names_cb = cb; g_names_ctx = ctx; }
static void sync(void) { g_names_cb(NULL, g_names_ctx); }

static uint32_t ip(u32_t a, u32_t b, u32_t c, u32_t d) { return a << 24 | b << 16 | c << 8 | d; }

/* ---------------------------------------------------------------- questions and a reply parser of its own */

enum { A = 1, NS = 2, SOA = 6, PTR = 12, MX = 15, TXT = 16, AAAA = 28, HTTPS = 65, ANY = 255 };
static uint8_t *g_msg;      /* DNS_MSG_MAX bytes, then a no-access page */

static size_t put_name(uint8_t *p, const char *name)
{
    size_t n = 0;
    while (*name) {
        size_t l = strcspn(name, ".");
        p[n++] = (uint8_t)l;
        memcpy(p + n, name, l);
        n += l;
        name += l + (name[l] == '.');
    }
    p[n++] = 0;
    return n;
}

static size_t question(uint8_t *m, const char *name, unsigned type)
{
    const uint8_t hdr[12] = {0xAB, 0xCD, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
    memcpy(m, hdr, 12);
    size_t n = 12 + put_name(m + 12, name);
    m[n++] = (uint8_t)(type >> 8);
    m[n++] = (uint8_t)type;
    m[n++] = 0;
    m[n++] = 1;
    return n;
}

typedef struct {
    bool ok;                    /* well-formed from the first byte to the last */
    unsigned rcode, qd, an, ns, ar;
    bool qr, aa, tc, rd, ra;
    char qname[600];
    unsigned type, cls;         /* first record after the question */
    uint32_t ttl;
    char owner[600], text[600]; /* rdata as text */
    uint32_t minimum;           /* of a SOA */
} reply_t;

/* Reads a name at *at, following pointers backwards only. */
static bool get_name(const uint8_t *m, size_t len, size_t *at, char *out, size_t cap)
{
    size_t p = *at, n = 0, limit = p, after = 0;
    out[0] = 0;
    for (;;) {
        if (p >= len) return false;
        const uint8_t c = m[p];
        if ((c & 0xC0) == 0xC0) {
            if (p + 1 >= len) return false;
            const size_t to = (size_t)(c & 0x3F) << 8 | m[p + 1];
            if (!after) after = p + 2;
            if (to >= limit) return false;
            limit = p = to;
            continue;
        }
        if (c & 0xC0) return false;
        if (!c) break;
        if (p + 1 + c > len || n + c + 2 > cap) return false;
        if (n) out[n++] = '.';
        memcpy(out + n, m + p + 1, c);
        n += c;
        out[n] = 0;
        p += 1u + c;
    }
    *at = after ? after : p + 1;
    return true;
}

static reply_t read_reply(const uint8_t *m, size_t len)
{
    reply_t r = {0};
    if (len < 12) return r;
    r.qr = m[2] >> 7; r.aa = m[2] >> 2 & 1; r.tc = m[2] >> 1 & 1; r.rd = m[2] & 1; r.ra = m[3] >> 7;
    r.rcode = m[3] & 15;
    r.qd = m[4] << 8 | m[5]; r.an = m[6] << 8 | m[7]; r.ns = m[8] << 8 | m[9]; r.ar = m[10] << 8 | m[11];
    size_t at = 12;
    if (r.qd > 1 || (m[2] & 0x78) || (m[3] & 0x70)) return r;
    if (r.qd) {
        if (!get_name(m, len, &at, r.qname, sizeof(r.qname)) || at + 4 > len) return r;
        at += 4;
    }
    for (unsigned i = 0; i < r.an + r.ns + r.ar; i++) {
        char owner[600];
        if (!get_name(m, len, &at, owner, sizeof(owner)) || at + 10 > len) return r;
        const uint8_t *f = m + at;
        const size_t rd = (size_t)f[8] << 8 | f[9];
        at += 10;
        if (at + rd > len) return r;
        if (!i) {
            strcpy(r.owner, owner);
            r.type = f[0] << 8 | f[1];
            r.cls = f[2] << 8 | f[3];
            r.ttl = (uint32_t)f[4] << 24 | f[5] << 16 | f[6] << 8 | f[7];
            size_t e = at;
            if (r.type == A) {
                if (rd != 4) return r;
                sprintf(r.text, "%u.%u.%u.%u", m[at], m[at + 1], m[at + 2], m[at + 3]);
            } else if (r.type == PTR) {
                if (!get_name(m, len, &e, r.text, sizeof(r.text)) || e != at + rd) return r;
            } else if (r.type == TXT) {
                while (e < at + rd) {
                    if (e + 1 + m[e] > at + rd) return r;
                    if (r.text[0]) strcat(r.text, "|");
                    strncat(r.text, (const char *)m + e + 1, m[e]);
                    e += 1u + m[e];
                }
            } else if (r.type == SOA) {
                char x[600];
                if (!get_name(m, len, &e, x, sizeof(x)) || !get_name(m, len, &e, x, sizeof(x)) || e + 20 != at + rd) return r;
                r.minimum = (uint32_t)m[e + 16] << 24 | m[e + 17] << 16 | m[e + 18] << 8 | m[e + 19];
            }
        }
        at += rd;
    }
    r.ok = at == len;
    return r;
}

static dns_verdict_t g_v;
static reply_t ask(const dns_table_t *t, const char *name, unsigned type)
{
    memset(g_msg, 0xEE, DNS_MSG_MAX);
    size_t n = question(g_msg, name, type);
    n = dns_answer(t, g_msg, n, DNS_MSG_MAX, &g_v);
    reply_t r = read_reply(g_msg, n);
    CHECK(n <= DNS_MSG_MAX && r.ok && r.qr && !r.tc && r.rd && g_msg[0] == 0xAB && g_msg[1] == 0xCD);
    CHECK(!strcmp(r.qname, name));      /* the question comes back exactly as asked, case included */
    CHECK(r.ar == 0);
    return r;
}

static dns_table_t *mk_table(unsigned cap, const char *self)
{
    dns_table_t *t = malloc(dns_table_size(cap));
    if (!dns_table_init(t, cap, self, ip(100, 70, 1, 2))) { free(t); return NULL; }
    return t;
}
static void add(dns_table_t *t, const char *name, uint32_t addr, bool online)
{
    char field[64] = {0};               /* as MicroLink stores it */
    strncpy(field, name, 63);
    dns_table_add(t, field, 63, addr, online);
}

/* ---------------------------------------------------------------- answers */

static bool is_a(reply_t r, const char *addr)
{
    return r.rcode == 0 && r.an == 1 && r.ns == 0 && r.type == A && r.cls == 1 && r.ttl == DNS_TTL_S && r.aa && r.ra &&
           !strcmp(r.text, addr) && !strcmp(r.owner, r.qname);
}
static bool is_neg(reply_t r, unsigned rcode, const char *zone)
{
    return r.rcode == rcode && r.an == 0 && r.ns == 1 && r.type == SOA && r.aa && r.ttl == DNS_NEG_TTL_S &&
           r.minimum == DNS_NEG_TTL_S && !strcasecmp(r.owner, zone);
}
static bool is_refused(reply_t r) { return r.rcode == 5 && r.an == 0 && r.ns == 0 && !r.aa && !r.ra; }

static void test_answers(void)
{
    dns_table_t *t = mk_table(8, "Stick.Tail0a1b2c.ts.net");
    const char *zone = "tail0a1b2c.ts.net";
    CHECK(t && !strcmp(t->suffix, zone) && t->n == 1);
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    add(t, "Build-Box_2.tail0a1b2c.ts.net", ip(100, 127, 255, 254), false);

    CHECK(is_a(ask(t, "nas.tail0a1b2c.ts.net", A), "100.64.0.7"));
    CHECK(is_a(ask(t, "stick.tail0a1b2c.ts.net", A), "100.70.1.2"));                /* itself */
    CHECK(is_a(ask(t, "build-box_2.tail0a1b2c.ts.net", A), "100.127.255.254"));     /* offline peers too */
    CHECK(is_a(ask(t, "NaS.tAIL0A1b2C.Ts.NET", A), "100.64.0.7"));                  /* any case, echoed as asked */
    CHECK(is_a(ask(t, "nas.tail0a1b2c.ts.net", ANY), "100.64.0.7"));
    CHECK(g_v == DNS_ANSWER);

    const unsigned other[] = {AAAA, HTTPS, MX, TXT, NS, SOA, PTR, 0, 65535};
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        CHECK(is_neg(ask(t, "nas.tail0a1b2c.ts.net", other[i]), 0, zone) && g_v == DNS_NODATA);
    }
    CHECK(is_neg(ask(t, zone, A), 0, zone));                                        /* the suffix itself */
    CHECK(is_neg(ask(t, "nobody.tail0a1b2c.ts.net", A), 3, zone) && g_v == DNS_NXDOMAIN);
    CHECK(is_neg(ask(t, "nobody.tail0a1b2c.ts.net", AAAA), 3, zone));
    CHECK(is_neg(ask(t, "www.nas.tail0a1b2c.ts.net", A), 3, zone));                 /* nothing below a machine */
    CHECK(is_neg(ask(t, "nas.www.tail0a1b2c.ts.net", A), 3, zone));
    CHECK(is_neg(ask(t, "nas.nas.tail0a1b2c.ts.net", A), 3, zone));
    CHECK(is_neg(ask(t, "na.tail0a1b2c.ts.net", A), 3, zone));                      /* no prefix matches */
    CHECK(is_neg(ask(t, "nass.tail0a1b2c.ts.net", A), 3, zone));

    /* not ours: refused, never answered from memory and never "no such name" */
    const char *foreign[] = {"example.com", "ts.net", "net", "nas", "nas.tail0a1b2d.ts.net", "tail0a1b2c.ts.net.example.com",
                             "xtail0a1b2c.ts.net", "nas.xtail0a1b2c.ts.net", "nas.tail0a1b2c.ts.com", "internal",
                             "ts-dongle.internal", "x.info.ts-dongle.internal", "localhost", "1.1.168.192.in-addr.arpa"};
    for (size_t i = 0; i < sizeof(foreign) / sizeof(foreign[0]); i++) {
        CHECK(is_refused(ask(t, foreign[i], A)) && g_v == DNS_REFUSED);
        CHECK(is_refused(ask(t, foreign[i], PTR)));
    }
    CHECK(is_refused(ask(t, "", NS)));          /* the root: no amplification either */

    /* for the setup script */
    reply_t r = ask(t, DNS_INFO_NAME, TXT);
    CHECK(r.rcode == 0 && r.an == 1 && r.type == TXT && r.ttl == 0 && !strcmp(r.text, "suffix=tail0a1b2c.ts.net|self=stick"));
    CHECK(!strcmp(ask(t, "INFO.ts-dongle.INTERNAL", TXT).text, "suffix=tail0a1b2c.ts.net|self=stick"));
    r = ask(t, DNS_INFO_NAME, A);
    CHECK(r.rcode == 0 && r.an == 0 && r.aa);

    /* before the first netmap: "ask again later", for every name */
    r = ask(NULL, "nas.tail0a1b2c.ts.net", A);
    CHECK(r.rcode == 2 && r.an == 0 && r.ns == 0 && g_v == DNS_SERVFAIL);
    CHECK(ask(NULL, DNS_INFO_NAME, TXT).rcode == 2);
    free(t);
}

static void test_ptr(void)
{
    dns_table_t *t = mk_table(8, "stick.tail0a1b2c.ts.net");
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    add(t, "edge.tail0a1b2c.ts.net", ip(100, 127, 255, 255), true);
    add(t, "next.tail0a1b2c.ts.net", ip(100, 64, 1, 7), true);      /* 263.0 must not end up here */
    reply_t r = ask(t, "7.0.64.100.in-addr.arpa", PTR);
    CHECK(r.rcode == 0 && r.an == 1 && r.type == PTR && r.ttl == DNS_TTL_S && !strcmp(r.text, "nas.tail0a1b2c.ts.net"));
    CHECK(!strcmp(ask(t, "255.255.127.100.IN-ADDR.arpa", PTR).text, "edge.tail0a1b2c.ts.net"));
    CHECK(!strcmp(ask(t, "2.1.70.100.in-addr.arpa", PTR).text, "stick.tail0a1b2c.ts.net"));
    CHECK(is_neg(ask(t, "7.0.64.100.in-addr.arpa", A), 0, "64.100.in-addr.arpa"));
    CHECK(is_neg(ask(t, "8.0.64.100.in-addr.arpa", PTR), 3, "64.100.in-addr.arpa"));    /* no such machine */
    CHECK(is_neg(ask(t, "0.64.100.in-addr.arpa", PTR), 0, "64.100.in-addr.arpa"));      /* names exist below */
    CHECK(is_neg(ask(t, "64.100.in-addr.arpa", PTR), 0, "64.100.in-addr.arpa"));
    CHECK(is_neg(ask(t, "1.7.0.64.100.in-addr.arpa", PTR), 3, "64.100.in-addr.arpa"));
    const char *bad[] = {"07.0.64.100.in-addr.arpa", "256.0.64.100.in-addr.arpa", "263.0.64.100.in-addr.arpa", "x.0.64.100.in-addr.arpa",
                         "7.x.64.100.in-addr.arpa", "1234.0.64.100.in-addr.arpa", "-1.0.64.100.in-addr.arpa", "x.64.100.in-addr.arpa"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(is_neg(ask(t, bad[i], PTR), 3, "64.100.in-addr.arpa"));
    /* 100.0.0.0/8 outside 100.64.0.0/10 is somebody else's */
    CHECK(is_refused(ask(t, "7.0.63.100.in-addr.arpa", PTR)));
    CHECK(is_refused(ask(t, "7.0.128.100.in-addr.arpa", PTR)));
    CHECK(is_refused(ask(t, "100.in-addr.arpa", PTR)));
    CHECK(is_refused(ask(t, "064.100.in-addr.arpa", PTR)));
    CHECK(is_refused(ask(t, "7.0.64.101.in-addr.arpa", PTR)));
    free(t);
}

static void test_names(void)
{
    /* two machines with one name: the one that is online; both offline: the first */
    dns_table_t *t = mk_table(16, "stick.tail0a1b2c.ts.net");
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 1), false);
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 2), true);
    add(t, "old.tail0a1b2c.ts.net", ip(100, 64, 0, 3), false);
    add(t, "OLD.tail0a1b2c.ts.net", ip(100, 64, 0, 4), false);
    add(t, "stick.tail0a1b2c.ts.net", ip(100, 64, 0, 5), true);     /* must not take over the stick's own name */
    CHECK(is_a(ask(t, "nas.tail0a1b2c.ts.net", A), "100.64.0.2"));
    CHECK(is_a(ask(t, "old.tail0a1b2c.ts.net", A), "100.64.0.3"));
    CHECK(is_a(ask(t, "stick.tail0a1b2c.ts.net", A), "100.70.1.2"));
    CHECK(!strcmp(ask(t, "1.0.64.100.in-addr.arpa", PTR).text, "nas.tail0a1b2c.ts.net"));
    CHECK(t->n == 6 && t->skipped == 0);

    /* left out: shared from another tailnet, cut-off names from the NVS cache, no address, bytes DNS cannot carry */
    add(t, "guest.tailffffff.ts.net", ip(100, 64, 0, 9), true);
    add(t, "laptop", ip(100, 64, 0, 10), true);
    add(t, "none.tail0a1b2c.ts.net", 0, true);
    add(t, "sp ace.tail0a1b2c.ts.net", ip(100, 64, 0, 11), true);
    add(t, ".tail0a1b2c.ts.net", ip(100, 64, 0, 12), true);
    add(t, "a.b.tail0a1b2c.ts.net", ip(100, 64, 0, 13), true);
    add(t, "x.tail0a1b2c.ts.ne", ip(100, 64, 0, 14), true);
    CHECK(t->n == 6 && t->skipped == 7);
    add(t, "", 0, false);                                           /* an empty slot is not a peer */
    CHECK(t->skipped == 7);
    CHECK(ask(t, "guest.tail0a1b2c.ts.net", A).rcode == 3);

    /* MicroLink keeps 63 characters: a long machine name loses the end of the suffix but still resolves */
    char l45[64], l50[64], l63[80], q[200];
    memset(l45, 'a', 45); l45[45] = 0;
    memset(l50, 'b', 50); l50[50] = 0;
    memset(l63, 'c', 63); l63[63] = 0;
    sprintf(q, "%s.tail0a1b2c.ts.net", l45);
    add(t, q, ip(100, 64, 1, 45), true);                            /* 63 characters exactly: complete */
    CHECK(is_a(ask(t, q, A), "100.64.1.45"));
    sprintf(q, "%s.tail0a1b2c.ts.net", l50);
    add(t, q, ip(100, 64, 1, 50), true);
    CHECK(is_a(ask(t, q, A), "100.64.1.50"));
    CHECK(!strcmp(ask(t, "50.1.64.100.in-addr.arpa", PTR).text, q));
    sprintf(q, "%s.tailffffff.ts.net", l50);
    add(t, q, ip(100, 64, 1, 51), true);                            /* cut off, but not ours */
    CHECK(t->skipped == 8);
    sprintf(q, "%s.tail0a1b2c.ts.net", l63);
    add(t, q, ip(100, 64, 1, 63), true);                            /* the whole field is the machine name: unknown tailnet */
    CHECK(t->skipped == 9 && ask(t, q, A).rcode == 3);
    free(t);

    /* a full table drops the rest instead of writing past the end */
    t = mk_table(2, "stick.tail0a1b2c.ts.net");
    add(t, "one.tail0a1b2c.ts.net", ip(100, 64, 0, 1), true);
    add(t, "two.tail0a1b2c.ts.net", ip(100, 64, 0, 2), true);
    CHECK(t->n == 2 && t->skipped == 1);
    free(t);

    /* our own name decides the suffix */
    CHECK(!mk_table(1, "stick"));
    CHECK(!mk_table(1, ""));
    CHECK(!mk_table(1, "stick."));
    CHECK(!mk_table(1, ".ts.net"));
    CHECK(!mk_table(1, "stick.a..b"));
    CHECK(!mk_table(1, "stick.ts.net."));
    CHECK(!mk_table(1, "stick.ts net"));
    CHECK(!mk_table(1, "st\xC3\xBC" "ck.ts.net"));
    CHECK((t = mk_table(1, "stick.home")) && ask(t, "stick.home", A).an == 1);      /* a private control server */
    free(t);
    char self[300];
    strcpy(self, "stick");
    while (strlen(self) + 41 <= 5 + 1 + DNS_SUFFIX_MAX) strcat(self, ".0123456789012345678901234567890123456789");
    while (strlen(self) + 2 <= 5 + 1 + DNS_SUFFIX_MAX) strcat(self, ".x");
    if (strlen(self) < 5 + 1 + DNS_SUFFIX_MAX) strcat(self, "y");
    CHECK(strlen(self) == 5 + 1 + DNS_SUFFIX_MAX && (t = mk_table(4, self)) != NULL);   /* the longest suffix */
    char longest[400];
    sprintf(longest, "%.40s.%s", l45, self + 6);                    /* 241 characters */
    dns_table_add(t, longest, strlen(longest), ip(100, 99, 99, 99), true);
    CHECK(t->n == 2 && is_a(ask(t, longest, A), "100.99.99.99"));
    CHECK(!strcmp(ask(t, "99.99.99.100.in-addr.arpa", PTR).text, longest));
    CHECK(ask(t, DNS_INFO_NAME, TXT).an == 1 && g_v == DNS_ANSWER);
    free(t);
    strcat(self, "z");
    CHECK(!mk_table(1, self));
}

/* ---------------------------------------------------------------- hostile input */

static size_t raw(const dns_table_t *t, const uint8_t *q, size_t n)
{
    memset(g_msg, 0xEE, DNS_MSG_MAX);
    memcpy(g_msg, q, n);
    return dns_answer(t, g_msg, n, DNS_MSG_MAX, &g_v);
}
static bool header_only(size_t n, unsigned rcode)
{
    return n == 12 && (g_msg[3] & 15) == rcode && (g_msg[2] & 0x80) && !g_msg[4] && !g_msg[5] && !g_msg[7] && !g_msg[9] && !g_msg[11];
}

static void test_malformed(void)
{
    dns_table_t *t = mk_table(4, "stick.tail0a1b2c.ts.net");
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    uint8_t q[700], b[700];
    const size_t n = question(q, "nas.tail0a1b2c.ts.net", A);

    CHECK(raw(t, q, n) > n);                                                /* the undamaged one is answered */
    for (size_t k = 0; k < n; k++) {                                        /* every truncation */
        const size_t r = raw(t, q, k);
        CHECK(k < 12 ? r == 0 && g_v == DNS_DROP : header_only(r, 1) && g_v == DNS_FORMERR);
    }
    memcpy(b, q, n); b[2] |= 0x80; CHECK(raw(t, b, n) == 0);                /* a reply: never answered */
    memcpy(b, q, n); b[2] |= 0x28; CHECK(header_only(raw(t, b, n), 4) && g_v == DNS_NOTIMP);   /* dynamic update */
    memcpy(b, q, n); b[5] = 0; CHECK(header_only(raw(t, b, n), 1));         /* no question, two, 256 */
    memcpy(b, q, n); b[5] = 2; CHECK(header_only(raw(t, b, n), 1));
    memcpy(b, q, n); b[4] = 1; CHECK(header_only(raw(t, b, n), 1));
    memcpy(b, q, n); b[4] = 1; b[5] = 0; CHECK(header_only(raw(t, b, n), 1));
    memcpy(b, q, n); b[n - 1] = 3; CHECK(raw(t, b, n) == n && (g_msg[3] & 15) == 5);   /* class CH */
    /* compression pointers: to itself, to each other, forward, into the header, after a label */
    static const uint8_t loops[][10] = {{0xC0, 12}, {0xC0, 14, 0xC0, 12}, {0xC0, 200}, {0xC0, 0}, {3, 'n', 'a', 's', 0xC0, 12},
                                        {0xFF, 0xFF}, {0x40, 1}, {0x80, 1}};
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]); i++) {
        memcpy(b, q, 12);
        memcpy(b + 12, loops[i], 10);
        CHECK(header_only(raw(t, b, 22 + (i & 1) * 100), 1));
    }
    memcpy(b, q, n); b[12] = 63; CHECK(header_only(raw(t, b, n), 1));       /* label longer than the packet */
    memcpy(b, q, n); b[12] = 64; CHECK(header_only(raw(t, b, n), 1));
    /* name length: 255 bytes on the wire are allowed, 257 are not; many one-letter labels */
    for (int extra = 0; extra < 2; extra++) {
        size_t w = 12;
        memcpy(b, q, 12);
        for (int i = 0; i < 127 + extra; i++) { b[w++] = 1; b[w++] = 'a'; }
        b[w++] = 0; b[w++] = 0; b[w++] = 1; b[w++] = 0; b[w++] = 1;
        const size_t r = raw(t, b, w);
        CHECK(extra ? header_only(r, 1) : (r == w && (g_msg[3] & 15) == 5));
    }
    /* no root byte anywhere up to the end of the largest packet */
    memcpy(b, q, 12);
    memset(b + 12, 1, sizeof(b) - 12);
    CHECK(header_only(raw(t, b, DNS_MSG_MAX), 1));
    /* what follows the question is ignored: EDNS OPT, garbage */
    memcpy(b, q, n); b[11] = 1;
    static const uint8_t opt[] = {0, 0, 41, 0x10, 0, 0, 0, 0x80, 0, 0, 0};
    memcpy(b + n, opt, sizeof(opt));
    size_t r = raw(t, b, n + sizeof(opt));
    reply_t p = read_reply(g_msg, r);
    CHECK(p.ok && p.an == 1 && p.ar == 0 && !strcmp(p.text, "100.64.0.7"));
    memset(b + n, 0xC0, DNS_MSG_MAX - n);
    r = raw(t, b, DNS_MSG_MAX);
    p = read_reply(g_msg, r);
    CHECK(p.ok && p.an == 1 && !strcmp(p.text, "100.64.0.7"));
    /* bytes with a meaning elsewhere inside a label: a dot, a NUL */
    memcpy(b, q, n); b[14] = '.'; CHECK(raw(t, b, n) > n && (g_msg[3] & 15) == 3);
    memcpy(b, q, n); b[14] = 0; CHECK(raw(t, b, n) > n && (g_msg[3] & 15) == 3);
    /* no recursion wanted: said back like that */
    memcpy(b, q, n); b[2] = 0; CHECK(raw(t, b, n) > n && g_msg[2] == 0x84 && g_msg[3] == 0);
    /* one byte more than the buffer: not looked at */
    CHECK(dns_answer(t, g_msg, DNS_MSG_MAX + 1, DNS_MSG_MAX, &g_v) == 0);
    free(t);
}

static uint64_t g_seed = 88172645463325252ULL;
static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13; g_seed ^= g_seed >> 7; g_seed ^= g_seed << 17;
    return (uint32_t)(g_seed >> 16);
}

static void test_random(void)
{
    static const char *const names[] = {"nas.tail0a1b2c.ts.net", "stick.tail0a1b2c.ts.net", "x.tail0a1b2c.ts.net", "tail0a1b2c.ts.net",
                                        "7.0.64.100.in-addr.arpa", "0.64.100.in-addr.arpa", DNS_INFO_NAME, "example.com", ""};
    static const uint8_t bytes[] = {0, 1, 3, 12, 63, 64, 0x80, 0xC0, 0xFF, 'a', 'A', '.'};
    dns_table_t *t = mk_table(4, "stick.tail0a1b2c.ts.net");
    add(t, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    unsigned long seen[8] = {0}, bad = 0;
    uint8_t q[DNS_MSG_MAX], first[DNS_MSG_MAX];
    for (long i = 0; i < 3000000; i++) {
        size_t n;
        if (i % 4 == 0) {                                   /* pure noise, half of it with a plausible header */
            n = rnd() % (DNS_MSG_MAX + 1);
            if (i % 64) n %= 80;
            for (size_t k = 0; k < n; k++) q[k] = (uint8_t)rnd();
            if (i % 8 == 0 && n >= 12) { q[2] = 1; q[4] = 0; q[5] = 1; }
        } else {                                            /* a valid question with a few bytes damaged */
            static const uint16_t types[] = {A, PTR, TXT, AAAA, ANY, SOA};
            memset(q, 0, sizeof(q));
            n = question(q, names[rnd() % (sizeof(names) / sizeof(names[0]))], types[rnd() % 6]);
            for (unsigned k = rnd() % 4; k; k--) {
                const uint32_t x = rnd();
                q[rnd() % n] = x & 1 ? bytes[(x >> 1) % sizeof(bytes)] : (uint8_t)(x >> 8);
            }
            if (rnd() % 8 == 0) n = rnd() % (n + 1);
            else if (rnd() % 8 == 0) n += rnd() % (DNS_MSG_MAX - n + 1);
        }
        memset(g_msg, 0x00, DNS_MSG_MAX);
        memcpy(g_msg, q, n);
        const size_t r = dns_answer(t, g_msg, n, DNS_MSG_MAX, &g_v);
        const dns_verdict_t v = g_v;
        seen[v]++;
        memcpy(first, g_msg, r <= DNS_MSG_MAX ? r : 0);
        memset(g_msg, 0xC0, DNS_MSG_MAX);                   /* again, with other bytes behind the packet */
        memcpy(g_msg, q, n);
        const size_t r2 = dns_answer(t, g_msg, n, DNS_MSG_MAX, &g_v);
        bool good = r <= DNS_MSG_MAX && r == r2 && v == g_v && !memcmp(first, g_msg, r) && (r == 0) == (v == DNS_DROP);
        if (r) {
            const reply_t p = read_reply(g_msg, r);
            good = good && p.ok && p.qr && r >= 12 && g_msg[0] == q[0] && g_msg[1] == q[1] && r <= n + 300;
            /* an address only ever comes from the table */
            if (p.an && p.type == A) good = good && (!strcmp(p.text, "100.64.0.7") || !strcmp(p.text, "100.70.1.2"));
        }
        if (!good && bad++ < 5) printf("FAIL random packet %ld (len %u, reply %u, verdict %d)\n", i, (unsigned)n, (unsigned)r, v);
    }
    CHECK(bad == 0);
    printf("random packets: 3000000, none=%lu formerr=%lu notimp=%lu refused=%lu servfail=%lu nxdomain=%lu nodata=%lu answer=%lu\n",
           seen[DNS_DROP], seen[DNS_FORMERR], seen[DNS_NOTIMP], seen[DNS_REFUSED], seen[DNS_SERVFAIL], seen[DNS_NXDOMAIN],
           seen[DNS_NODATA], seen[DNS_ANSWER]);
    for (int v = 0; v < 8; v++) CHECK(v == DNS_SERVFAIL ? seen[v] == 0 : seen[v] > 1000);   /* every branch was reached */
    free(t);
}

/* ---------------------------------------------------------------- lwIP and MicroLink side */

static struct netif usb, wg;

static void deliver(struct netif *inp, uint32_t dst_host_order, const char *name, unsigned type, int split)
{
    uint8_t q[600];
    const size_t n = name ? question(q, name, type) : (size_t)type;     /* no name: a packet of that many bytes */
    if (!name) memset(q, 0, sizeof(q));
    struct pbuf *p;
    if (split) {                        /* a chain, as a driver may deliver it */
        p = pbuf_alloc(PBUF_RAW, (u16_t)split, PBUF_RAM);
        p->next = pbuf_alloc(PBUF_RAW, (u16_t)(n - (size_t)split), PBUF_RAM);
        memcpy(p->payload, q, (size_t)split);
        memcpy(p->next->payload, q + split, n - (size_t)split);
        p->tot_len = (u16_t)n;
    } else {
        p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_RAM);
        memcpy(p->payload, q, n);
    }
    ip_data.current_input_netif = inp;
    ip4_addr_set_u32(ip_2_ip4(&ip_data.current_iphdr_dest), lwip_htonl(dst_host_order));
    const ip_addr_t from = IPADDR4_INIT(lwip_htonl(ip(192, 168, 137, 1)));
    memset(&g_sent, 0, sizeof(g_sent));
    g_recv(NULL, &g_pcb, p, &from, 50000);
    CHECK(g_pbufs == 0 || g_pbuf_fail);
}
static reply_t sent(void) { return read_reply(g_sent.data, g_sent.len); }
static void peer(int i, const char *name, uint32_t addr, bool online)
{
    memset(&g_peers[i], 0, sizeof(g_peers[i]));
    strncpy(g_peers[i].hostname, name, 63);
    g_peers[i].vpn_ip = addr;
    g_peers[i].online = online;
    if (i >= g_peer_count) g_peer_count = i + 1;
}

static void test_glue(void)
{
    const uint32_t me = ip(192, 168, 137, 2);
    dongle_dns_stats_t s;
    ip4_addr_set_u32(ip_2_ip4(&usb.ip_addr), lwip_htonl(me));
    ip4_addr_set_u32(ip_2_ip4(&wg.ip_addr), lwip_htonl(ip(100, 70, 1, 2)));

    CHECK(dongle_dns_start(NULL) == ESP_ERR_INVALID_ARG);
    g_bind_fail = true;  CHECK(dongle_dns_start((esp_netif_t *)&usb) == ESP_FAIL);
    g_bind_fail = false; CHECK(dongle_dns_start((esp_netif_t *)&usb) == ESP_OK);
    CHECK(g_pcb.local_port == 53 && g_bound_netif == &usb && g_recv);
    CHECK(dongle_dns_start((esp_netif_t *)&usb) == ESP_ERR_INVALID_ARG);        /* once only */

    /* no netmap yet */
    deliver(&usb, me, "nas.tail0a1b2c.ts.net", A, 0);
    CHECK(g_sent.n == 1 && sent().rcode == 2);
    dongle_dns_attach(NULL);
    sync();
    dongle_dns_get_stats(&s);
    CHECK(s.not_ready == 1 && s.updates == 0 && s.names == 0);

    /* first netmap: one real peer, one still with its cut-off name from the NVS cache, one empty slot */
    g_self = "stick.tail0a1b2c.ts.net";
    g_vpn_ip = ip(100, 70, 1, 2);
    peer(0, "nas.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    peer(1, "", 0, false);
    peer(2, "build-", ip(100, 64, 0, 8), false);
    sync();
    dongle_dns_get_stats(&s);
    CHECK(s.updates == 1 && s.names == 2 && s.skipped == 1 && g_heap_live == 1);
    deliver(&usb, me, "nas.tail0a1b2c.ts.net", A, 0);
    CHECK(g_sent.n == 1 && g_sent.nif == &usb && g_sent.port == 50000 && g_sent.dst == lwip_htonl(ip(192, 168, 137, 1)));
    CHECK(!strcmp(sent().text, "100.64.0.7"));
    deliver(&usb, me, "nas.tail0a1b2c.ts.net", A, 17);                          /* the question in two buffers */
    CHECK(!strcmp(sent().text, "100.64.0.7"));
    deliver(&usb, me, "build-box.tail0a1b2c.ts.net", A, 0);
    CHECK(sent().rcode == 3);

    /* the full name arrives; nas is renamed; then it leaves */
    peer(2, "build-box.tail0a1b2c.ts.net", ip(100, 64, 0, 8), true);
    peer(0, "storage.tail0a1b2c.ts.net", ip(100, 64, 0, 7), true);
    sync();
    deliver(&usb, me, "build-box.tail0a1b2c.ts.net", A, 0); CHECK(!strcmp(sent().text, "100.64.0.8"));
    deliver(&usb, me, "storage.tail0a1b2c.ts.net", A, 0);   CHECK(!strcmp(sent().text, "100.64.0.7"));
    deliver(&usb, me, "nas.tail0a1b2c.ts.net", A, 0);       CHECK(sent().rcode == 3);
    peer(0, "", 0, false);
    sync();
    deliver(&usb, me, "storage.tail0a1b2c.ts.net", A, 0);   CHECK(sent().rcode == 3);
    CHECK(g_heap_live == 1);                                                    /* old tables are freed */

    /* the tailnet itself is renamed */
    g_self = "stick.fancy-name.ts.net";
    peer(2, "build-box.fancy-name.ts.net", ip(100, 64, 0, 8), true);
    sync();
    deliver(&usb, me, "build-box.fancy-name.ts.net", A, 0); CHECK(!strcmp(sent().text, "100.64.0.8"));
    deliver(&usb, me, "build-box.tail0a1b2c.ts.net", A, 0); CHECK(sent().rcode == 5);

    /* failures keep the last good table and leak nothing */
    g_heap_fail = 1; sync(); g_heap_fail = 0;
    g_tcpip_fail = true; sync(); g_tcpip_fail = false;
    g_self = "stick"; sync();
    CHECK(g_heap_live == 1);
    deliver(&usb, me, "build-box.fancy-name.ts.net", A, 0); CHECK(!strcmp(sent().text, "100.64.0.8"));

    /* only the USB side, only our own address there */
    dongle_dns_get_stats(&s);
    const uint32_t dropped = s.dropped;
    deliver(&wg, ip(100, 70, 1, 2), "build-box.fancy-name.ts.net", A, 0);  CHECK(g_sent.n == 0);
    deliver(&wg, me, "build-box.fancy-name.ts.net", A, 0);                 CHECK(g_sent.n == 0);    /* via the tailnet */
    deliver(&usb, ip(100, 70, 1, 2), "build-box.fancy-name.ts.net", A, 0); CHECK(g_sent.n == 0);
    deliver(&usb, ip(192, 168, 137, 255), "build-box.fancy-name.ts.net", A, 0); CHECK(g_sent.n == 0);
    deliver(&usb, 0xffffffffu, "build-box.fancy-name.ts.net", A, 0);       CHECK(g_sent.n == 0);
    deliver(&usb, me, NULL, 513, 0);                                       CHECK(g_sent.n == 0);    /* too long */
    deliver(&usb, me, NULL, 0, 0);                                         CHECK(g_sent.n == 0);    /* empty */
    dongle_dns_get_stats(&s);
    CHECK(s.dropped == dropped + 7);

    /* 64 peers, MicroLink's largest table: the last one is found */
    for (int i = 0; i < 64; i++) {
        char n[64];
        sprintf(n, "host-%d.fancy-name.ts.net", i);
        peer(i, n, ip(100, 64, 2, (u32_t)i), true);
    }
    g_self = "stick.fancy-name.ts.net";
    sync();
    deliver(&usb, me, "host-63.fancy-name.ts.net", A, 0);
    CHECK(!strcmp(sent().text, "100.64.2.63"));
    dongle_dns_get_stats(&s);
    CHECK(s.names == 65 && s.skipped == 0);
    CHECK(s.queries == s.answered + s.nodata + s.nxdomain + s.refused + s.not_ready + s.malformed + s.dropped);
    printf("table for 16 peers: %u bytes, for 64: %u\n", (unsigned)dns_table_size(17), (unsigned)dns_table_size(65));
}

int main(void)
{
    g_msg = guarded_buffer(DNS_MSG_MAX);
    test_answers();
    test_ptr();
    test_names();
    test_malformed();
    test_random();
    test_glue();
    printf(failures ? "%d FAILED\n" : "all dongle_dns host tests passed\n", failures);
    return failures != 0;
}
