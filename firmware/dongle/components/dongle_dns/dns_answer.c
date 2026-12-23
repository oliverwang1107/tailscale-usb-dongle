// The packet side of the DNS responder. Every input byte is untrusted.
//
// The reply is built in the question's own buffer: the header is rewritten, the question stays where it is, and the
// answer follows it, naming things in the question by offset (RFC 1035 4.1.4). A question can only contain plain
// labels here: compression pointers in it are refused, so there is nothing to follow and no loop to fall into.
// Whatever comes after the question (EDNS OPT) is ignored; replies are plain DNS and always fit in 512 bytes.
#include <string.h>
#include "dns_answer.h"

#define HDR         12
#define NAME_MAX    255         // RFC 1035: a name on the wire, root byte included
#define CLASS_IN    1

enum { T_A = 1, T_SOA = 6, T_PTR = 12, T_TXT = 16, T_ANY = 255 };
enum { R_OK = 0, R_FORMERR = 1, R_SERVFAIL = 2, R_NXDOMAIN = 3, R_NOTIMP = 4, R_REFUSED = 5 };

static const uint8_t INFO_WIRE[] = "\4info\11ts-dongle\10internal";    // the string's NUL is the root byte
static const uint8_t REVERSE_WIRE[] = "\3" "100\7in-addr\4arpa";       // 100.in-addr.arpa

static uint8_t lower(uint8_t c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

// Length bytes are below 'A', so folding case over whole names is safe
static bool same_name(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

/* ---- the table ---- */

// One label from text: letters, digits, '-', '_'. Returns its length, 0 if it is empty, too long or has other bytes.
static size_t take_label(const char *s, size_t len, char *out)
{
    if (len == 0 || len > 63) return 0;
    for (size_t i = 0; i < len; i++) {
        const uint8_t c = lower((uint8_t)s[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return 0;
        out[i] = (char)c;
    }
    return len;
}

static bool add_host(dns_table_t *t, const char *label, size_t len, uint32_t ip, bool online)
{
    if (t->n >= t->cap || ip == 0) return false;
    dns_host_t *h = &t->host[t->n];
    h->len = (uint8_t)take_label(label, len, h->label);
    if (h->len == 0) return false;
    h->ip = ip;
    h->online = online;
    t->n++;
    return true;
}

bool dns_table_init(dns_table_t *t, unsigned cap, const char *self_name, uint32_t self_ip)
{
    memset(t, 0, sizeof(*t));
    t->cap = (uint16_t)cap;
    const char *dot = strchr(self_name, '.');
    if (!dot) return false;
    const char *s = dot + 1;
    const size_t total = strlen(s);
    if (total == 0 || total > DNS_SUFFIX_MAX) return false;
    size_t w = 0;                                   // wire length = total + 2: one length byte more, and the root
    for (size_t at = 0; at <= total;) {
        const char *end = strchr(s + at, '.');
        const size_t len = end ? (size_t)(end - (s + at)) : total - at;
        if (!take_label(s + at, len, t->suffix + at)) return false;
        t->wire[w++] = (uint8_t)len;
        memcpy(t->wire + w, t->suffix + at, len);
        w += len;
        at += len + 1;
        if (end) t->suffix[at - 1] = '.';
    }
    t->wire[w++] = 0;
    t->wire_len = (uint8_t)w;
    return add_host(t, self_name, (size_t)(dot - self_name), self_ip, true);
}

void dns_table_add(dns_table_t *t, const char *name, size_t field_len, uint32_t ip, bool online)
{
    const size_t total = strnlen(name, field_len);
    if (total == 0 && ip == 0) return;              // an empty slot, not a peer
    const char *dot = memchr(name, '.', total);
    bool ours = false;
    if (dot) {
        // The suffix must be ours. A name that fills MicroLink's field may have lost its end: a machine name of
        // more than about 45 characters. What is left of the suffix must still match.
        const char *s = dot + 1;
        const size_t left = total - (size_t)(s - name), want = strlen(t->suffix);
        const bool cut = total == field_len && left > 0 && left < want;
        ours = (left == want || cut) && same_name((const uint8_t *)s, (const uint8_t *)t->suffix, left);
    }
    if (!ours || !add_host(t, name, (size_t)(dot - name), ip, online)) t->skipped++;
}

// Two machines can have one name for a while: a machine that registered again is listed twice until the old entry
// goes. The one that is online is the right one. The stick itself comes first in the table and is always "online".
static const dns_host_t *by_label(const dns_table_t *t, const uint8_t *label, size_t len)
{
    const dns_host_t *hit = NULL;
    for (unsigned i = 0; i < t->n; i++) {
        const dns_host_t *h = &t->host[i];
        if (h->len == len && same_name(label, (const uint8_t *)h->label, len)) {
            if (h->online) return h;
            if (!hit) hit = h;
        }
    }
    return hit;
}

static const dns_host_t *by_ip(const dns_table_t *t, uint32_t ip)
{
    const dns_host_t *hit = NULL;
    for (unsigned i = 0; i < t->n; i++) {
        const dns_host_t *h = &t->host[i];
        if (h->ip == ip) {
            if (h->online) return h;
            if (!hit) hit = h;
        }
    }
    return hit;
}

/* ---- the reply ---- */

typedef struct {
    uint8_t *m;
    size_t n, cap;
    bool ok;                    // false once something did not fit; nothing more is written then
} writer_t;

static void put(writer_t *w, const void *p, size_t n)
{
    if (!w->ok || n > w->cap - w->n) {
        w->ok = false;
        return;
    }
    memcpy(w->m + w->n, p, n);
    w->n += n;
}

static void put8(writer_t *w, unsigned v)
{
    const uint8_t b = (uint8_t)v;
    put(w, &b, 1);
}

static void put16(writer_t *w, unsigned v)
{
    const uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    put(w, b, 2);
}

static void put32(writer_t *w, uint32_t v)
{
    put16(w, v >> 16);
    put16(w, v & 0xffff);
}

// A record whose owner is the name at offset "name" of the message
static void put_rr(writer_t *w, size_t name, unsigned type, uint32_t ttl, size_t rdlen)
{
    put16(w, 0xC000u | (unsigned)name);
    put16(w, type);
    put16(w, CLASS_IN);
    put32(w, ttl);
    put16(w, (unsigned)rdlen);
}

static void put_text(writer_t *w, const char *key, const char *value, size_t len)
{
    const size_t k = strlen(key);
    put8(w, (unsigned)(k + len));
    put(w, key, k);
    put(w, value, len);
}

static size_t finish(uint8_t *m, size_t len, unsigned rcode, bool authoritative, unsigned an, unsigned ns)
{
    const uint8_t rd = m[2] & 0x01;
    m[2] = (uint8_t)(0x80 | (authoritative ? 0x04 : 0) | rd);
    // "Recursion available" for our own names although nothing recurses: we are the whole truth about them, and some
    // stub resolvers turn away a server that says no
    m[3] = (uint8_t)((authoritative && rd ? 0x80 : 0) | rcode);
    m[4] = 0;
    m[5] = len > HDR;
    m[6] = 0;
    m[7] = (uint8_t)an;
    m[8] = 0;
    m[9] = (uint8_t)ns;
    m[10] = m[11] = 0;
    return len;
}

// NXDOMAIN or "no data". The SOA record carries how long the host may remember that (RFC 2308).
static size_t negative(uint8_t *m, size_t qend, size_t cap, unsigned rcode, size_t zone)
{
    writer_t w = {m, qend, cap, true};
    put_rr(&w, zone, T_SOA, DNS_NEG_TTL_S, 2 + 2 + 5 * 4);
    put16(&w, 0xC000u | (unsigned)zone);    // primary server and mailbox: nothing better to say than the zone
    put16(&w, 0xC000u | (unsigned)zone);
    put32(&w, 1);                           // serial
    put32(&w, 3600);
    put32(&w, 600);
    put32(&w, 86400);
    put32(&w, DNS_NEG_TTL_S);
    return w.ok ? finish(m, w.n, rcode, true, 0, 1) : finish(m, qend, rcode, true, 0, 0);
}

// One octet of a reverse name: decimal without leading zeros. -1 if it is anything else.
static int octet(const uint8_t *label)
{
    const unsigned len = label[0];
    if (len < 1 || len > 3 || (len > 1 && label[1] == '0')) return -1;
    int v = 0;
    for (unsigned i = 1; i <= len; i++) {
        if (label[i] < '0' || label[i] > '9') return -1;
        v = v * 10 + (label[i] - '0');
    }
    return v <= 255 ? v : -1;
}

size_t dns_answer(const dns_table_t *t, uint8_t *m, size_t qlen, size_t cap, dns_verdict_t *verdict)
{
    *verdict = DNS_DROP;
    if (qlen < HDR || qlen > cap || (m[2] & 0x80)) {    // too short, or itself a reply: answering could start a loop
        return 0;
    }
    if (m[2] & 0x78) {                                  // not a standard query (for example a dynamic update)
        *verdict = DNS_NOTIMP;
        return finish(m, HDR, R_NOTIMP, false, 0, 0);
    }

    // The question: exactly one, plain labels, complete. at[] keeps where the last labels before "end" start.
    size_t end = HDR;
    bool good = m[4] == 0 && m[5] == 1;
    while (good) {
        if (end >= qlen || end - HDR >= NAME_MAX) {
            good = false;
        } else if (m[end] == 0) {
            break;
        } else if (m[end] > 63) {                       // a compression pointer or a reserved label type
            good = false;
        } else {
            end += 1u + m[end];
        }
    }
    if (!good || qlen - end < 1 + 4) {
        *verdict = DNS_FORMERR;
        return finish(m, HDR, R_FORMERR, false, 0, 0);
    }
    const size_t name_len = end + 1 - HDR, qend = end + 5;
    const unsigned type = (unsigned)m[end + 1] << 8 | m[end + 2], cls = (unsigned)m[end + 3] << 8 | m[end + 4];

    if (cls != CLASS_IN) {
        *verdict = DNS_REFUSED;
        return finish(m, qend, R_REFUSED, false, 0, 0);
    }
    if (!t) {
        *verdict = DNS_SERVFAIL;
        return finish(m, qend, R_SERVFAIL, false, 0, 0);
    }

    writer_t w = {m, qend, cap, true};
    if (name_len == sizeof(INFO_WIRE) && same_name(m + HDR, INFO_WIRE, sizeof(INFO_WIRE))) {
        if (type != T_TXT && type != T_ANY) {
            *verdict = DNS_NODATA;
            return finish(m, qend, R_OK, true, 0, 0);
        }
        const size_t sl = strlen(t->suffix);
        put_rr(&w, HDR, T_TXT, 0, 1 + 7 + sl + 1 + 5 + t->host[0].len);     // TTL 0: the script wants it fresh
        put_text(&w, "suffix=", t->suffix, sl);
        put_text(&w, "self=", t->host[0].label, t->host[0].len);
        goto done;
    }

    // Which zone, and how many labels come before it. label[] = the last three of those, nearest to the zone first.
    size_t zone = 0, before = 0, label[3] = {0};
    bool reverse = false;
    for (size_t at = HDR;; at += 1u + m[at]) {
        const size_t rest = end + 1 - at;
        reverse = rest == sizeof(REVERSE_WIRE) && same_name(m + at, REVERSE_WIRE, rest);
        if (reverse || (rest == t->wire_len && same_name(m + at, t->wire, rest))) {
            zone = at;
            break;
        }
        if (m[at] == 0) break;
        label[2] = label[1];
        label[1] = label[0];
        label[0] = at;
        before++;
    }
    if (!zone) {
        *verdict = DNS_REFUSED;
        return finish(m, qend, R_REFUSED, false, 0, 0);
    }

    if (reverse) {
        // 100.64.0.0/10 only: the rest of 100.0.0.0/8 is ordinary internet space
        const int b = before ? octet(m + label[0]) : -1;
        if (b < 64 || b > 127) {
            *verdict = DNS_REFUSED;
            return finish(m, qend, R_REFUSED, false, 0, 0);
        }
        zone = label[0];
        const int c = before > 1 ? octet(m + label[1]) : 0, d = before > 2 ? octet(m + label[2]) : 0;
        const dns_host_t *h = NULL;
        if (before == 3 && c >= 0 && d >= 0) {
            h = by_ip(t, 100u << 24 | (uint32_t)b << 16 | (uint32_t)c << 8 | (uint32_t)d);
        }
        if (h && (type == T_PTR || type == T_ANY)) {
            put_rr(&w, HDR, T_PTR, DNS_TTL_S, 1u + h->len + t->wire_len);
            put8(&w, h->len);
            put(&w, h->label, h->len);
            put(&w, t->wire, t->wire_len);
            goto done;
        }
        const bool exists = h || (before < 3 && c >= 0);        // 70.100.in-addr.arpa has names below it
        *verdict = exists ? DNS_NODATA : DNS_NXDOMAIN;
        return negative(m, qend, cap, exists ? R_OK : R_NXDOMAIN, zone);
    }

    const dns_host_t *h = before == 1 ? by_label(t, m + HDR + 1, m[HDR]) : NULL;
    if (h && (type == T_A || type == T_ANY)) {
        put_rr(&w, HDR, T_A, DNS_TTL_S, 4);
        put32(&w, h->ip);
        goto done;
    }
    const bool exists = h || before == 0;                       // the suffix itself exists, with no address
    *verdict = exists ? DNS_NODATA : DNS_NXDOMAIN;
    return negative(m, qend, cap, exists ? R_OK : R_NXDOMAIN, zone);

done:
    if (!w.ok) {                                                // cannot happen while DNS_SUFFIX_MAX holds
        *verdict = DNS_SERVFAIL;
        return finish(m, qend, R_SERVFAIL, false, 0, 0);
    }
    *verdict = DNS_ANSWER;
    return finish(m, w.n, R_OK, true, 1, 0);
}
