#include "link_sup.h"

#include <string.h>

static void enter(link_sup_t *s, link_sup_state_t st, int64_t now)
{
    s->state = st;
    s->since_ms = now;
    s->next_probe_ms = now;
}

void link_sup_init(link_sup_t *s, int64_t now)
{
    memset(s, 0, sizeof(*s));
    s->booting = true;
    s->hold_ms = LINK_SUP_HOLD_MS;
    enter(s, LINK_SUP_NO_LINK, now);
}

void link_sup_usb(link_sup_t *s, bool up, bool flapped, uint32_t connects, int64_t now)
{
    const bool was_up = s->state != LINK_SUP_NO_LINK;
    if (was_up && (!up || flapped)) {
        s->booting = false;
        s->connects_at_loss = connects;
        s->pending = LINK_SUP_NONE;
        enter(s, LINK_SUP_NO_LINK, now);
    }
    if (up && s->state == LINK_SUP_NO_LINK) {
        s->blind_done = false;
        enter(s, LINK_SUP_WAIT, now);
    }
}

// Remembers the public address and tells whether it is another one than before.
static bool address_changed(link_sup_t *s, uint32_t server, uint32_t ip, uint16_t port, int64_t now)
{
    int slot = -1, oldest = 0;
    for (int i = 0; i < 2; i++) {
        if (s->seen[i].server == server) slot = i;
        if (s->seen[i].at_ms < s->seen[oldest].at_ms) oldest = i;
    }
    bool changed = false;
    if (slot < 0) {
        slot = oldest;
    } else {
        // An unused NAT entry times out and comes back with another port, so an old port says nothing
        changed = s->seen[slot].ip != ip ||
                  (s->seen[slot].port != port && now - s->seen[slot].at_ms <= LINK_SUP_PORT_FRESH_MS);
    }
    s->seen[slot].server = server;
    s->seen[slot].ip = ip;
    s->seen[slot].port = port;
    s->seen[slot].at_ms = now;
    return changed;
}

void link_sup_answer(link_sup_t *s, uint32_t server, uint32_t ip, uint16_t port, uint32_t connects, int64_t now)
{
    const bool changed = address_changed(s, server, ip, port, now);
    s->last_answer_ms = now;
    switch (s->state) {
    case LINK_SUP_NO_LINK:
        return;
    case LINK_SUP_WAIT:
        // Every connection was made over the link that went away, unless MicroLink has already made new ones (seen in
        // link_sup_tick). After boot it is busy with its first try; only if the uplink was late is it in a back-off.
        if (!s->booting || now - s->since_ms > LINK_SUP_SLOW_START_MS) {
            s->pending = LINK_SUP_BACK;
        }
        break;
    case LINK_SUP_LOST:
        s->pending = LINK_SUP_BACK;
        s->connects_at_loss = connects;
        break;
    default:
        if (changed) {
            s->pending = LINK_SUP_CHANGED;
            s->connects_at_loss = connects;
        }
        break;
    }
    if (s->state != LINK_SUP_OK) {
        enter(s, LINK_SUP_OK, now);
        s->next_probe_ms = now + LINK_SUP_PROBE_OK_MS;
    }
}

link_sup_action_t link_sup_tick(link_sup_t *s, uint32_t connects, int64_t now)
{
    link_sup_action_t a = {0};
    if (s->state == LINK_SUP_NO_LINK) {
        return a;
    }
    const int64_t quiet = now - s->last_answer_ms;
    if (s->state == LINK_SUP_OK && quiet >= LINK_SUP_DOUBT_MS) {
        enter(s, LINK_SUP_DOUBT, now);
    }
    if (s->state == LINK_SUP_DOUBT && quiet >= LINK_SUP_LOST_MS) {
        enter(s, LINK_SUP_LOST, now);
    }
    if (s->state == LINK_SUP_WAIT && !s->booting && !s->blind_done && connects == s->connects_at_loss &&
        now - s->since_ms >= LINK_SUP_BLIND_MS) {
        s->blind_done = true;
        s->pending = LINK_SUP_BLIND;
    }

    if (now >= s->next_probe_ms) {
        a.probe = true;
        a.both = s->state != LINK_SUP_OK;
        s->next_probe_ms = now + (s->state == LINK_SUP_OK ? LINK_SUP_PROBE_OK_MS :
                                  now - s->since_ms < LINK_SUP_FAST_FOR_MS ? LINK_SUP_PROBE_FAST_MS : LINK_SUP_PROBE_SLOW_MS);
    }

    // An address that keeps changing (some carrier NATs) must not keep the tunnel down: reconnect less and less often
    if (s->reconnected && now - s->last_reconnect_ms >= 2 * (int64_t)LINK_SUP_HOLD_MAX_MS) {
        s->hold_ms = LINK_SUP_HOLD_MS;
    }
    if (connects != s->connects_at_loss) {
        s->pending = LINK_SUP_NONE;     // MicroLink was faster
    }
    if (s->pending != LINK_SUP_NONE && (!s->reconnected || now - s->last_reconnect_ms >= s->hold_ms)) {
        a.reconnect = s->pending;
        if (s->pending == LINK_SUP_CHANGED) {
            s->hold_ms = s->hold_ms > LINK_SUP_HOLD_MAX_MS / 2 ? LINK_SUP_HOLD_MAX_MS : s->hold_ms * 2;
        }
        s->pending = LINK_SUP_NONE;
        s->reconnected = true;
        s->last_reconnect_ms = now;
    }
    return a;
}

const char *link_sup_state_name(link_sup_state_t st)
{
    static const char *const n[] = {"no-link", "wait", "ok", "doubt", "lost"};
    return (unsigned)st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

const char *link_sup_reason_name(link_sup_reason_t r)
{
    static const char *const n[] = {"none", "uplink is back", "public address changed", "no answer to probes"};
    return (unsigned)r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}
