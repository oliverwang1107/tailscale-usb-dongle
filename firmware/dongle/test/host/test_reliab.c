/*
 * Host unit test for work package reliab:
 *  - link_sup.c: when the uplink is probed and when MicroLink has to reconnect;
 *  - link_stun.c: the probe itself;
 *  - usb_recovery_backoff.h: waits after repeated crashes;
 *  - dongle_rekey.h: when an expired node key may be replaced;
 *  - led_pattern.c: what the status LED shows.
 * No stubs: all of them are plain C without ESP-IDF.
 */
#include <stdio.h>
#include <string.h>
#include "dongle_rekey.h"
#include "led_pattern.h"
#include "link_stun.h"
#include "link_sup.h"
#include "usb_recovery_backoff.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ---------------------------------------------------------------- crash back-off */

static void test_backoff(void)
{
    static const uint32_t want[] = {0, 0, 0, 10, 20, 40, 80, 160, 320, 600, 600, 600};
    for (uint32_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        CHECK(usb_recovery_backoff_s(i, 3, 10, 600) == want[i]);
    }
    CHECK(usb_recovery_backoff_s(4000000000u, 3, 10, 600) == 600);
    CHECK(usb_recovery_backoff_s(100, 0, 10, 600) == 0);            /* off */
    CHECK(usb_recovery_backoff_s(1, 1, 10, 600) == 10);
    CHECK(usb_recovery_backoff_s(3, 3, 600, 5) == 5);               /* first above max */
    CHECK(usb_recovery_backoff_s(4, 3, 3000000000u, 4000000000u) == 4000000000u);      /* no overflow */
}

/* ---------------------------------------------------------------- expired node key */

static void test_rekey(void)
{
    CHECK(dongle_rekey_allowed(0, 5));
    CHECK(!dongle_rekey_allowed(1, 5));                             /* the new key was refused too: no loop */
    CHECK(!dongle_rekey_allowed(1, 599));
    CHECK(dongle_rekey_allowed(1, 600));
    CHECK(!dongle_rekey_allowed(7, 0));
}

/* ---------------------------------------------------------------- STUN */

static void test_stun(void)
{
    /* RFC 5769, 2.2: sample IPv4 response; 192.0.2.1 port 32853 */
    static const uint8_t rfc[] = {
        0x01, 0x01, 0x00, 0x3c, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86,
        0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x20, 0x76, 0x65, 0x63,
        0x74, 0x6f, 0x72, 0x20, 0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43,
        0x00, 0x08, 0x00, 0x14, 0x2b, 0x91, 0xf5, 0x99, 0xfd, 0x9e, 0x90, 0xc3, 0x8c, 0x74, 0x89, 0xf9,
        0x2a, 0xf9, 0xba, 0x53, 0xf0, 0x6b, 0xe7, 0xd7, 0x80, 0x28, 0x00, 0x04, 0xc0, 0x7d, 0x4c, 0x96};
    const uint8_t *txid = rfc + 8;
    uint32_t ip = 0;
    uint16_t port = 0;
    CHECK(link_stun_answer(rfc, sizeof(rfc), txid, &ip, &port));
    CHECK(ip == 0xc0000201 && port == 32853);

    uint8_t bad[sizeof(rfc)];
    memcpy(bad, rfc, sizeof(rfc));
    bad[8] ^= 1;
    CHECK(!link_stun_answer(bad, sizeof(bad), txid, &ip, &port));   /* another request's answer */
    memcpy(bad, rfc, sizeof(rfc));
    bad[1] = 0x11;
    CHECK(!link_stun_answer(bad, sizeof(bad), txid, &ip, &port));   /* error response type */
    for (size_t n = 0; n < sizeof(rfc); n++) {
        CHECK(!link_stun_answer(rfc, n, txid, &ip, &port));         /* cut short */
    }
    /* every single-byte change of the attribute part: no crash, no read past the end (UBSan, exact buffer) */
    for (size_t i = 20; i < sizeof(rfc); i++) {
        for (int v = 0; v < 256; v += 5) {
            memcpy(bad, rfc, sizeof(rfc));
            bad[i] = (uint8_t)v;
            link_stun_answer(bad, sizeof(bad), txid, &ip, &port);
        }
    }

    /* old MAPPED-ADDRESS only */
    uint8_t old[32] = {0x01, 0x01, 0x00, 0x0c, 0x21, 0x12, 0xa4, 0x42};
    memcpy(old + 8, txid, 12);
    memcpy(old + 20, (const uint8_t[]){0x00, 0x01, 0x00, 0x08, 0x00, 0x01, 0x12, 0x34, 198, 51, 100, 7}, 12);
    CHECK(link_stun_answer(old, sizeof(old), txid, &ip, &port) && ip == 0xc6336407 && port == 0x1234);
    old[3] = 8;                                                     /* attribute longer than the message */
    CHECK(!link_stun_answer(old, sizeof(old), txid, &ip, &port));
    old[3] = 12;
    old[25] = 2;                                                    /* IPv6 */
    CHECK(!link_stun_answer(old, sizeof(old), txid, &ip, &port));

    /* Request: header, SOFTWARE "tailnode", FINGERPRINT. Value worked out with Python's zlib.crc32 */
    uint8_t id[12], req[LINK_STUN_REQUEST_SIZE];
    for (int i = 0; i < 12; i++) id[i] = (uint8_t)i;
    link_stun_request(req, id);
    static const uint8_t want[LINK_STUN_REQUEST_SIZE] = {
        0x00, 0x01, 0x00, 0x14, 0x21, 0x12, 0xa4, 0x42, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
        0x80, 0x22, 0x00, 0x08, 't', 'a', 'i', 'l', 'n', 'o', 'd', 'e', 0x80, 0x28, 0x00, 0x04, 0x8a, 0xab, 0xad, 0x90};
    CHECK(!memcmp(req, want, sizeof(want)));
}

/* ---------------------------------------------------------------- uplink supervisor, on a simulated network */

typedef struct {
    link_sup_t s;
    int64_t t;
    bool usb, path;             /* USB link up; the host reaches the internet */
    bool srv1_dead, udp_blocked;
    uint32_t ip;
    uint16_t port;
    uint32_t connects;
    int probes, reconnects;
    int64_t last_reconnect;
    link_sup_reason_t why;
} sim_t;

static void sim_init(sim_t *m)
{
    memset(m, 0, sizeof(*m));
    m->path = true;
    m->ip = 0xc6336407;
    m->port = 40000;
    m->t = 1000;
    link_sup_init(&m->s, m->t);
}

/* Runs for ms in 200 ms steps. An answer takes one step. */
static void run(sim_t *m, int ms)
{
    for (int64_t end = m->t + ms; m->t < end;) {
        link_sup_usb(&m->s, m->usb, false, m->connects, m->t);
        link_sup_action_t a = link_sup_tick(&m->s, m->connects, m->t);
        if (a.reconnect != LINK_SUP_NONE) {
            m->reconnects++;
            m->last_reconnect = m->t;
            m->why = a.reconnect;
        }
        m->probes += a.probe;
        m->t += 200;
        if (a.probe && m->usb && m->path && !m->udp_blocked) {
            if (!m->srv1_dead) link_sup_answer(&m->s, 1, m->ip, m->port, m->connects, m->t);
            if (a.both) link_sup_answer(&m->s, 2, m->ip, (uint16_t)(m->port + 7), m->connects, m->t);
        }
    }
}

static void boot(sim_t *m)
{
    sim_init(m);
    m->usb = true;
    run(m, 4000);
    m->connects = 1;
    run(m, 6000);
}

static void test_sup_boot(void)
{
    sim_t m;
    boot(&m);
    CHECK(m.s.state == LINK_SUP_OK && m.reconnects == 0);           /* a normal start is left alone */
    m.probes = 0;
    run(&m, 600000);
    CHECK(m.reconnects == 0);
    CHECK(m.probes >= 118 && m.probes <= 121);                      /* one every 5 s */

    /* no USB link: nothing is sent */
    sim_init(&m);
    run(&m, 60000);
    CHECK(m.probes == 0 && m.reconnects == 0 && m.s.state == LINK_SUP_NO_LINK);

    /* the PC's internet comes up 40 s after the USB link: MicroLink is woken from its back-off within 2 s */
    sim_init(&m);
    m.usb = true;
    m.path = false;
    run(&m, 40000);
    CHECK(m.reconnects == 0);
    m.path = true;
    const int64_t t0 = m.t;
    run(&m, 5000);
    CHECK(m.reconnects == 1 && m.why == LINK_SUP_BACK && m.last_reconnect - t0 <= 2000);

    /* ... unless it has connected meanwhile */
    sim_init(&m);
    m.usb = true;
    m.path = false;
    run(&m, 40000);
    m.path = true;
    m.connects = 1;
    run(&m, 60000);
    CHECK(m.reconnects == 0);
}

static void test_sup_usb_link(void)
{
    sim_t m;
    boot(&m);
    run(&m, 60000);

    /* suspended for hours, then resumed */
    m.usb = false;
    m.probes = 0;
    run(&m, 3 * 3600 * 1000);
    CHECK(m.probes == 0 && m.reconnects == 0);
    m.usb = true;
    int64_t t0 = m.t;
    run(&m, 3000);
    CHECK(m.reconnects == 1 && m.why == LINK_SUP_BACK && m.last_reconnect - t0 <= 1000);
    m.connects++;
    run(&m, 60000);
    CHECK(m.reconnects == 1);

    /* the link is back but Wi-Fi needs 20 s more */
    m.usb = false;
    run(&m, 60000);
    m.usb = true;
    m.path = false;
    run(&m, 20000);
    CHECK(m.reconnects == 2 && m.why == LINK_SUP_BLIND);            /* one blind try after 10 s */
    m.path = true;
    t0 = m.t;
    run(&m, 5000);
    CHECK(m.reconnects == 3 && m.why == LINK_SUP_BACK && m.last_reconnect - t0 <= 2000);
    m.connects++;

    /* link lost and back between two calls (bus reset) */
    run(&m, 60000);
    link_sup_usb(&m.s, true, true, m.connects, m.t);
    CHECK(m.s.state == LINK_SUP_WAIT);
    run(&m, 3000);
    CHECK(m.reconnects == 4);

    /* flapping right after a reconnect: MicroLink connects on its own meanwhile, so the held-back one is dropped */
    m.usb = false;
    run(&m, 1000);
    m.usb = true;
    run(&m, 3000);
    CHECK(m.reconnects == 4);
    m.connects++;
    run(&m, 60000);
    CHECK(m.reconnects == 4);

    /* ... and if it does not, it comes when the hold time is over */
    m.usb = false;
    run(&m, 1000);
    m.usb = true;
    run(&m, 3000);
    CHECK(m.reconnects == 5);
    m.usb = false;
    run(&m, 1000);
    m.usb = true;
    run(&m, 12000);
    CHECK(m.reconnects == 6);
}

static void test_sup_silent_loss(void)
{
    sim_t m;

    /* ICS restarts: 25 s without an answer, USB link stays up, same address afterwards */
    boot(&m);
    m.path = false;
    run(&m, 25000);
    CHECK(m.s.state == LINK_SUP_LOST && m.reconnects == 0);
    m.path = true;
    int64_t t0 = m.t;
    run(&m, 5000);
    CHECK(m.reconnects == 1 && m.why == LINK_SUP_BACK && m.last_reconnect - t0 <= 2000);

    /* an hour offline: slower probes, still back within 4 s */
    m.connects++;
    run(&m, 60000);
    m.path = false;
    m.probes = 0;
    run(&m, 3600000);
    CHECK(m.probes < 1300);
    m.path = true;
    t0 = m.t;
    run(&m, 5000);
    CHECK(m.reconnects == 2 && m.last_reconnect - t0 <= 4000);

    /* a hiccup of 4 s with the same address: the connections survive, nothing is done */
    boot(&m);
    run(&m, 1000);
    m.path = false;
    run(&m, 4000);
    m.path = true;
    run(&m, 60000);
    CHECK(m.reconnects == 0 && m.s.state == LINK_SUP_OK);

    /* the first server dies, the second still answers: no alarm */
    boot(&m);
    m.srv1_dead = true;
    run(&m, 600000);
    CHECK(m.reconnects == 0 && m.s.state != LINK_SUP_LOST);

    /* UDP never gets through: no answer was ever seen, so its absence means nothing. One try after a link loss only. */
    sim_init(&m);
    m.udp_blocked = true;
    m.usb = true;
    run(&m, 5000);
    m.connects = 1;
    run(&m, 600000);
    CHECK(m.reconnects == 0);
    m.usb = false;
    run(&m, 5000);
    m.usb = true;
    run(&m, 600000);
    CHECK(m.reconnects == 1 && m.why == LINK_SUP_BLIND);
}

static void test_sup_address(void)
{
    sim_t m;

    /* another Wi-Fi within 3 s: found by the changed address, at the latest one probe later */
    boot(&m);
    run(&m, 60000);
    m.ip = 0xcb007109;
    int64_t t0 = m.t;
    run(&m, 6000);
    CHECK(m.reconnects == 1 && m.why == LINK_SUP_CHANGED && m.last_reconnect - t0 <= 5400);
    m.connects++;
    run(&m, 600000);
    CHECK(m.reconnects == 1);

    /* same address, new port: the PC's NAT table was emptied */
    m.port = 50000;
    run(&m, 6000);
    CHECK(m.reconnects == 2 && m.why == LINK_SUP_CHANGED);
    m.connects++;

    /* the second server's port is old by the time it is asked again: no alarm */
    boot(&m);
    m.srv1_dead = true;
    run(&m, 8000);              /* DOUBT: both asked, the second one answers */
    m.srv1_dead = false;
    run(&m, 120000);
    CHECK(m.s.seen[0].server && m.s.seen[1].server);
    m.s.seen[0].port ^= m.s.seen[0].server == 2;
    m.s.seen[1].port ^= m.s.seen[1].server == 2;
    m.srv1_dead = true;
    run(&m, 8000);
    CHECK(m.reconnects == 0);

    /* an address that changes all the time: less and less often, at most every 10 min in the end */
    boot(&m);
    int first_hour = 0;
    for (int i = 0; i < 2 * 720; i++) {
        m.ip++;
        run(&m, 5000);
        m.connects += m.reconnects > 0;
        if (i == 719) first_hour = m.reconnects;
    }
    CHECK(first_hour >= 5 && first_hour <= 13);
    CHECK(m.reconnects - first_hour >= 5 && m.reconnects - first_hour <= 7);
}

static void test_names(void)
{
    CHECK(!strcmp(link_sup_state_name(LINK_SUP_LOST), "lost"));
    CHECK(!strcmp(link_sup_state_name((link_sup_state_t)99), "?"));
    CHECK(!strcmp(link_sup_reason_name(LINK_SUP_CHANGED), "public address changed"));
    CHECK(!strcmp(link_sup_reason_name((link_sup_reason_t)99), "?"));
}

/* ---------------------------------------------------------------- status LED */

/* how often it goes on in ms, and for how long altogether */
static void led_count(led_state_t st, uint32_t ms, int *starts, int *on_ms, unsigned *max)
{
    unsigned was = 0;
    *starts = *on_ms = 0;
    *max = 0;
    for (uint32_t t = 0; t < ms; t += 50) {
        const unsigned v = led_level(st, t, (led_levels_t){.steady = 7, .blink = 60});
        CHECK(v <= 100);
        *starts += v && !was;
        *on_ms += v ? 50 : 0;
        if (v > *max) *max = v;
        was = v;
    }
}

static void test_led(void)
{
    /* the normal way: plugged in, card taken, no sharing yet, sharing, connected */
    led_input_t in = {.uptime_s = 1};
    CHECK(led_pick(&in) == LED_START);
    in.usb_up = in.usb_was_up = true;
    CHECK(led_pick(&in) == LED_CONNECTING);             /* the watcher does not run yet: nothing known */
    in.uplink_known = in.uplink_waiting = true;
    in.waiting_s = LED_WAIT_MAX_S - 1;
    CHECK(led_pick(&in) == LED_CONNECTING);             /* the first answer takes a few seconds */
    in.waiting_s = LED_WAIT_MAX_S;
    CHECK(led_pick(&in) == LED_NO_INTERNET);
    in.uplink_waiting = false;                          /* lost later: at once, the watcher has waited already */
    in.waiting_s = 0;
    CHECK(led_pick(&in) == LED_NO_INTERNET);
    in.uplink_ok = true;
    CHECK(led_pick(&in) == LED_CONNECTING);
    in.connected = true;
    CHECK(led_pick(&in) == LED_CONNECTED);
    /* the PC loses its internet: MicroLink still says connected for a while */
    in.uplink_ok = false;
    CHECK(led_pick(&in) == LED_NO_INTERNET);
    /* the PC sleeps, also right after the start */
    in.usb_up = false;
    CHECK(led_pick(&in) == LED_OFF);
    /* nobody takes the card */
    in = (led_input_t){.uptime_s = LED_START_MAX_S};
    CHECK(led_pick(&in) == LED_OFF);
    /* a login needs the internet first */
    in = (led_input_t){.usb_up = true, .usb_was_up = true, .uplink_known = true, .needs_user = true};
    CHECK(led_pick(&in) == LED_NO_INTERNET);
    in.uplink_ok = true;
    CHECK(led_pick(&in) == LED_ATTENTION);
    in = (led_input_t){.usb_up = true, .usb_was_up = true, .needs_user = true};     /* no node key: no watcher */
    CHECK(led_pick(&in) == LED_ATTENTION);
    in = (led_input_t){.fault = true};
    CHECK(led_pick(&in) == LED_ATTENTION);

    int n, on;
    unsigned max;
    led_count(LED_OFF, 6000, &n, &on, &max);
    CHECK(n == 0 && on == 0);
    led_count(LED_START, 6000, &n, &on, &max);          /* only "connected" is on without a pause */
    CHECK(n == 20 && on == 3000 && max == 60);
    led_count(LED_CONNECTED, 6000, &n, &on, &max);
    CHECK(n == 1 && on == 6000 && max == 7);
    led_count(LED_NO_INTERNET, 6000, &n, &on, &max);
    CHECK(n == 3 && on == 3000);
    led_count(LED_CONNECTING, 6000, &n, &on, &max);
    CHECK(n == 20 && on == 3000);
    led_count(LED_ATTENTION, 6000, &n, &on, &max);
    CHECK(n == 6 && on == 900);
    CHECK(led_level(LED_ATTENTION, 4294967295u, LED_LEVELS_DEFAULT) == 0 && led_level((led_state_t)99, 0, LED_LEVELS_DEFAULT) == 0);
    led_state_t st = LED_OFF;
    CHECK(led_state_from_name("no-internet", &st) && st == LED_NO_INTERNET && !led_state_from_name("x", &st));
    CHECK(!strcmp(led_state_name(LED_ATTENTION), "attention") && !strcmp(led_state_name((led_state_t)99), "?"));
}

int main(void)
{
    test_backoff();
    test_rekey();
    test_stun();
    test_sup_boot();
    test_sup_usb_link();
    test_sup_silent_loss();
    test_sup_address();
    test_names();
    test_led();
    printf(failures ? "%d FAILED\n" : "test_reliab: all passed\n", failures);
    return failures != 0;
}
