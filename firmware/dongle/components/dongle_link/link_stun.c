#include "link_stun.h"

#include <string.h>

static const uint8_t COOKIE[4] = {0x21, 0x12, 0xa4, 0x42};

static uint32_t crc32_ieee(const uint8_t *d, size_t len)
{
    uint32_t c = 0xffffffffu;
    while (len--) {
        c ^= *d++;
        for (int i = 0; i < 8; i++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

void link_stun_request(uint8_t out[LINK_STUN_REQUEST_SIZE], const uint8_t txid[LINK_STUN_TXID_SIZE])
{
    static const uint8_t head[8] = {0x00, 0x01, 0x00, LINK_STUN_REQUEST_SIZE - 20, 0x21, 0x12, 0xa4, 0x42};
    static const uint8_t software[12] = {0x80, 0x22, 0x00, 8, 't', 'a', 'i', 'l', 'n', 'o', 'd', 'e'};
    memcpy(out, head, sizeof(head));
    memcpy(out + 8, txid, LINK_STUN_TXID_SIZE);
    memcpy(out + 20, software, sizeof(software));
    const uint32_t fp = crc32_ieee(out, 32) ^ 0x5354554eu;
    const uint8_t fingerprint[8] = {0x80, 0x28, 0x00, 4, (uint8_t)(fp >> 24), (uint8_t)(fp >> 16), (uint8_t)(fp >> 8),
                                    (uint8_t)fp};
    memcpy(out + 32, fingerprint, sizeof(fingerprint));
}

bool link_stun_answer(const uint8_t *d, size_t len, const uint8_t txid[LINK_STUN_TXID_SIZE], uint32_t *ip, uint16_t *port)
{
    if (len < 20 || d[0] != 0x01 || d[1] != 0x01 || memcmp(d + 4, COOKIE, 4) || memcmp(d + 8, txid, LINK_STUN_TXID_SIZE)) {
        return false;
    }
    const size_t end = 20 + (size_t)(d[2] << 8 | d[3]);
    if (end > len) {
        return false;
    }
    bool found = false;
    for (size_t p = 20; p + 4 <= end;) {
        const unsigned type = d[p] << 8 | d[p + 1];
        const size_t alen = (size_t)(d[p + 2] << 8 | d[p + 3]);
        const uint8_t *a = d + p + 4;
        if (p + 4 + alen > end) {
            return false;
        }
        // XOR-MAPPED-ADDRESS wins over the old MAPPED-ADDRESS; family 1 = IPv4
        const bool xored = type == 0x0020;
        if ((xored || (type == 0x0001 && !found)) && alen >= 8 && a[1] == 1) {
            uint8_t b[6];
            memcpy(b, a + 2, 6);
            if (xored) {
                b[0] ^= COOKIE[0];
                b[1] ^= COOKIE[1];
                for (int i = 0; i < 4; i++) b[2 + i] ^= COOKIE[i];
            }
            *port = (uint16_t)(b[0] << 8 | b[1]);
            *ip = (uint32_t)b[2] << 24 | (uint32_t)b[3] << 16 | (uint32_t)b[4] << 8 | b[5];
            found = true;
            if (xored) {
                return true;
            }
        }
        p += 4 + ((alen + 3) & ~(size_t)3);
    }
    return found;
}
