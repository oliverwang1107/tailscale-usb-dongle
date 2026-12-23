#include "fake_flash.h"
#include <cstring>
#include "esp_partition.h"

FakeFlash F;
uint32_t g_nvs_sectors = NVS_SECTORS;

uint32_t FakeFlash::rnd()
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

void FakeFlash::power_on()
{
    off = false;
    cut_at = -1;
    ops = 0;
    programs = erases = 0;
    for (uint32_t i = 0; i < SIZE; i++) {
        if (weak[i]) mem[i] = (uint8_t)((mem[i] & ~weak[i]) | (rnd() & weak[i]));
    }
}

void FakeFlash::cut(long after_ops, Tear t)
{
    cut_at = after_ops < 0 ? -1 : ops + after_ops;
    tear = t;
}

void FakeFlash::weaken(uint32_t a, uint8_t bits)
{
    weak[a] |= bits;
    mem[a] = (uint8_t)((mem[a] & ~bits) | (rnd() & bits));
}

void FakeFlash::weaken_one(const std::vector<uint32_t> &where, const std::vector<uint8_t> &bits)
{
    if (where.empty()) return;
    const uint32_t i = rnd() % where.size();
    int b = (int)(rnd() % 8);
    while (!(bits[i] >> b & 1)) b = (b + 1) % 8;
    weaken(where[i], (uint8_t)(1 << b));
}

int FakeFlash::read(uint32_t a, void *buf, uint32_t len)
{
    if (off || a + len > SIZE) return -1;
    memcpy(buf, &mem[a], len);
    return 0;
}

int FakeFlash::program(uint32_t a, const void *buf, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    if (a + len > SIZE) return -1;
    while (len) {
        uint32_t n = PAGE - a % PAGE;
        if (n > len) n = len;
        if (off) return -1;
        const long op = ops++;
        if (op == decay_at) mem[decay_addr] = (uint8_t)~mem[decay_addr];
        if (op >= fail_from && op < fail_to) return -1;
        if (op == silent_at) return 0;
        const bool cut_now = op == cut_at;
        uint32_t good = n;
        std::vector<uint32_t> where;
        std::vector<uint8_t> bits;
        if (cut_now) {
            off = true;
            if (tear == BEFORE) return -1;
            if (tear == UNSTABLE) good = 0;
            if (tear == PARTIAL) good = rnd() % n;
        }
        programs++;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t change = mem[a + i] & (uint8_t)~p[i];
            if (cut_now && tear == MARGINAL && change) {
                where.push_back(a + i);
                bits.push_back(change);
            }
            if (i < good) {
                mem[a + i] &= p[i];
                weak[a + i] &= p[i];            // bits programmed to 0 are firm again
                if ((int)(a + i) == stuck_addr) mem[a + i] |= 0x10;
            } else if (tear == UNSTABLE || i == good) {
                weaken(a + i, change);
            }
        }
        weaken_one(where, bits);
        if (cut_now) return -1;
        a += n;
        p += n;
        len -= n;
    }
    return 0;
}

int FakeFlash::erase(uint32_t a, uint32_t len)
{
    if (a % SECTOR || len % SECTOR || a + len > SIZE) return -1;
    for (; len; a += SECTOR, len -= SECTOR) {
        if (off) return -1;
        const long op = ops++;
        if (op == decay_at) mem[decay_addr] = (uint8_t)~mem[decay_addr];
        if (op >= fail_from && op < fail_to) return -1;
        if (dead_from >= 0 && op >= dead_from && a == dead_addr) return -1;
        if (op == silent_at) continue;
        const bool cut_now = op == cut_at;
        uint32_t good = SECTOR;
        std::vector<uint32_t> where;
        std::vector<uint8_t> bits;
        if (cut_now) {
            off = true;
            if (tear == BEFORE) return -1;
            if (tear == UNSTABLE) good = 0;
            if (tear == PARTIAL) good = rnd() % (SECTOR / PAGE) * PAGE;
        }
        erases++;
        for (uint32_t i = 0; i < SECTOR; i++) {
            if (cut_now && tear == MARGINAL && mem[a + i] != 0xff) {
                where.push_back(a + i);
                bits.push_back((uint8_t)~mem[a + i]);
            }
            if (i < good) {
                mem[a + i] = 0xff;
                weak[a + i] = 0;
            } else {
                weaken(a + i, (uint8_t)~mem[a + i]);
            }
        }
        weaken_one(where, bits);
        if (cut_now) return -1;
    }
    return 0;
}

// ---- the part of esp_partition.h that the NVS library uses ----

static esp_partition_t s_nvs;

extern "C" {
const esp_partition_t *esp_partition_find_first(esp_partition_type_t type, esp_partition_subtype_t sub, const char *label)
{
    if (type != ESP_PARTITION_TYPE_DATA || sub != ESP_PARTITION_SUBTYPE_DATA_NVS || (label && strcmp(label, "nvs"))) {
        return nullptr;
    }
    s_nvs.type = type;
    s_nvs.subtype = sub;
    s_nvs.address = NVS_ADDR;
    s_nvs.size = g_nvs_sectors * 4096;
    s_nvs.erase_size = 4096;
    strcpy(s_nvs.label, "nvs");
    return &s_nvs;
}
static esp_err_t res(int rc) { return rc ? ESP_FAIL : ESP_OK; }
esp_err_t esp_partition_read(const esp_partition_t *p, size_t o, void *d, size_t n) { return res(F.read(p->address + (uint32_t)o, d, (uint32_t)n)); }
esp_err_t esp_partition_read_raw(const esp_partition_t *p, size_t o, void *d, size_t n) { return res(F.read(p->address + (uint32_t)o, d, (uint32_t)n)); }
esp_err_t esp_partition_write(const esp_partition_t *p, size_t o, const void *s, size_t n) { return res(F.program(p->address + (uint32_t)o, s, (uint32_t)n)); }
esp_err_t esp_partition_write_raw(const esp_partition_t *p, size_t o, const void *s, size_t n) { return res(F.program(p->address + (uint32_t)o, s, (uint32_t)n)); }
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t o, size_t n) { return res(F.erase(p->address + (uint32_t)o, (uint32_t)n)); }
uint32_t esp_partition_get_main_flash_sector_size(void) { return 4096; }
const char *esp_err_to_name(esp_err_t e) { static char b[16]; snprintf(b, sizeof(b), "0x%x", e); return b; }
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    crc = ~crc;
    while (len--) {
        crc ^= *buf++;
        for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}
}
