// Host tests of nvsenc_core.c against ESP-IDF's own NVS library (unchanged sources, see run.py) on a fake flash that
// loses power at any program or erase operation.
//
//   test_nvsenc            all tests
//   test_nvsenc table      prints the state table that nvsenc_decide() implements
//   test_nvsenc dump <dir> a plain NVS, the same after migration, and the key, for ESP-IDF's Python tools (run.py)
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "../nvsenc_core.h"
#include "fake_flash.h"
#include "nvs.h"
#include "nvs_flash.h"

typedef std::vector<uint8_t> Bytes;
typedef std::map<std::string, Bytes> Model;     // "namespace/key" -> value

static int g_checks, g_failed;
static const char *g_test = "";
static std::string g_where;
#define CHECK(c)                                                                              \
    do {                                                                                      \
        g_checks++;                                                                           \
        if (!(c)) {                                                                           \
            if (g_failed++ < 25) printf("FAIL %s [%s] line %d: %s\n", g_test, g_where.c_str(), __LINE__, #c); \
        }                                                                                     \
    } while (0)

static const uint8_t KEY[64] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
                                25, 26, 27, 28, 29, 30, 31, 32, 99, 98, 97, 96, 95, 94, 93, 92, 91, 90, 89, 88, 87, 86,
                                85, 84, 83, 82, 81, 80, 79, 78, 77, 76, 75, 74, 73, 72, 71, 70, 69, 68};
static uint8_t KEY2[64];
static const char MARK[] = "SECRET!!";          // every secret value starts with this, so that plain text can be found

// ---- the flash as the core sees it ----

static uint32_t base_of(nvsenc_area_t a) { return a == NVSENC_AREA_STAGE ? STAGE_ADDR : NVS_ADDR; }
static int io_read(void *, nvsenc_area_t a, uint32_t o, void *b, uint32_t n) { return F.read(base_of(a) + o, b, n); }
static int io_write(void *, nvsenc_area_t a, uint32_t o, const void *b, uint32_t n) { return F.program(base_of(a) + o, b, n); }
static int io_erase(void *, nvsenc_area_t a, uint32_t o) { return F.erase(base_of(a) + o, 4096); }

static nvsenc_io_t make_io(void)
{
    return nvsenc_io_t{nullptr, io_read, io_write, io_erase, NVS_ADDR, g_nvs_sectors, true, true};
}

static int run(nvsenc_result_t *r, const uint8_t *key = KEY, bool migrate = true)
{
    nvsenc_io_t io = make_io();
    return nvsenc_run(&io, key, migrate, r);
}

// ---- NVS through the real library ----

static esp_err_t lib_open(const uint8_t *key)
{
    if (!key) return nvs_flash_init_partition("nvs");
    nvs_sec_cfg_t c;
    memcpy(&c, key, 64);
    return nvs_flash_secure_init_partition("nvs", &c);
}
static void lib_close(void) { nvs_flash_deinit_partition("nvs"); }

static Bytes secret(uint32_t n, uint32_t seed)
{
    Bytes b(n);
    uint32_t x = seed * 2654435761u + 12345;
    for (uint32_t i = 0; i < n; i++) {
        x = x * 1664525 + 1013904223;
        b[i] = (uint8_t)(x >> 24);
    }
    for (uint32_t i = 0; i + 8 <= n; i += 1024) memcpy(&b[i], MARK, 8);
    return b;
}

// Returns false once the power is off
static bool put(Model *m, const char *ns, const char *key, const Bytes &v)
{
    nvs_handle_t h;
    if (nvs_open_from_partition("nvs", ns, NVS_READWRITE, &h) != ESP_OK) return false;
    const bool ok = nvs_set_blob(h, key, v.data(), v.size()) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok && m) (*m)[std::string(ns) + "/" + key] = v;
    return ok;
}

static const char *const KEYS[] = {"machine_pri", "machine_pub", "wg_private", "wg_public", "disco_pri", "disco_pub"};

// What a registered stick holds: 6 keys, the peer cache (one large blob, rewritten often), PHY data, some settings
static bool fill(Model *m, int peers, int rewrites, uint32_t seed)
{
    bool ok = true;
    for (int i = 0; i < 6; i++) ok = ok && put(m, "microlink", KEYS[i], secret(32, seed + i));
    ok = ok && put(m, "phy", "cal_data", secret(1904, seed + 50));
    for (int r = 0; r < rewrites; r++) ok = ok && put(m, "ml_peers", "tbl", secret(4 + 92 * (uint32_t)peers, seed + 100 + r));
    nvs_handle_t h;
    if (ok && nvs_open_from_partition("nvs", "ml_config", NVS_READWRITE, &h) == ESP_OK) {
        ok = nvs_set_u32(h, "n32", 0xdeadbeef) == ESP_OK && nvs_set_str(h, "str", "SECRET!! text") == ESP_OK &&
             nvs_set_i8(h, "i8", -5) == ESP_OK && nvs_commit(h) == ESP_OK;
        nvs_close(h);
        if (ok && m) (*m)["ml_config/*"] = Bytes(1, 1);
    }
    return ok;
}

// Opens N with the library and compares everything with the model. Leaves N closed.
static bool matches(const uint8_t *key, const Model &m)
{
    if (lib_open(key) != ESP_OK) return false;
    bool ok = true;
    for (const auto &e : m) {
        const size_t cut = e.first.find('/');
        const std::string ns = e.first.substr(0, cut), k = e.first.substr(cut + 1);
        nvs_handle_t h;
        if (nvs_open_from_partition("nvs", ns.c_str(), NVS_READONLY, &h) != ESP_OK) {
            ok = false;
            break;
        }
        if (k == "*") {
            uint32_t v = 0;
            int8_t s = 0;
            char t[32] = "";
            size_t n = sizeof(t);
            ok = ok && nvs_get_u32(h, "n32", &v) == ESP_OK && v == 0xdeadbeef && nvs_get_i8(h, "i8", &s) == ESP_OK &&
                 s == -5 && nvs_get_str(h, "str", t, &n) == ESP_OK && !strcmp(t, "SECRET!! text");
        } else {
            size_t n = 0;
            ok = ok && nvs_get_blob(h, k.c_str(), nullptr, &n) == ESP_OK && n == e.second.size();
            Bytes v(n);
            ok = ok && nvs_get_blob(h, k.c_str(), v.data(), &n) == ESP_OK && v == e.second;
        }
        nvs_close(h);
    }
    lib_close();
    return ok;
}

static size_t count_items(const uint8_t *key)
{
    if (lib_open(key) != ESP_OK) return 0;
    size_t n = 0;
    nvs_iterator_t it = nullptr;
    esp_err_t e = nvs_entry_find("nvs", nullptr, NVS_TYPE_ANY, &it);
    for (; e == ESP_OK; e = nvs_entry_next(&it)) n++;
    nvs_release_iterator(it);
    lib_close();
    return n;
}

static bool flash_has(const char *text)
{
    const size_t n = strlen(text);
    for (size_t i = 0; i + n <= F.mem.size(); i++) {
        if (F.mem[i] == (uint8_t)text[0] && !memcmp(&F.mem[i], text, n)) return true;
    }
    return false;
}
static bool plain_text_left(void) { return flash_has(MARK) || flash_has("machine_pri") || flash_has("microlink"); }

// S is gone. A power cut in the very last erase can leave scraps of the header sector: no valid record, and nothing
// secret (magic, check value, hash of the encrypted image). They stay until the next OTA erases the slot.
static int g_scraps;
static bool stage_gone(void)
{
    for (uint32_t i = 4096; i < (g_nvs_sectors + 1) * 4096; i++) {
        if (F.mem[STAGE_ADDR + i] != 0xff) return false;
    }
    bool go, done, blank = true;
    nvsenc_io_t io = make_io();
    if (nvsenc_stage_records(&io, &go, &done) != 0 || go || done) return false;
    for (uint32_t i = 0; i < 4096; i++) blank = blank && F.mem[STAGE_ADDR + i] == 0xff;
    g_scraps += !blank;
    return true;
}

static void fresh(uint32_t sectors = NVS_SECTORS)
{
    F = FakeFlash();
    g_nvs_sectors = sectors;
}

// After a migration: N opens encrypted with everything in it, nothing plain anywhere, S is gone, a reboot changes nothing
static void check_finished(const Model &m, int rc, const nvsenc_result_t &r)
{
    CHECK(rc == 0 && r.open_enc && !r.open_plain);
    CHECK(!plain_text_left());
    CHECK(stage_gone());
    F.power_on();
    nvsenc_result_t r2;
    CHECK(run(&r2) == 0 && r2.action == NVSENC_DO_OPEN_ENC && r2.open_enc && !r2.migrated);
    CHECK(F.programs == 0 && F.erases == 0);
    CHECK(matches(KEY, m));
}

// ---- tests ----

struct Content {
    const char *name;
    uint32_t sectors;
    int peers, rewrites;
};
static const Content CONTENTS[] = {{"typical", 16, 5, 3}, {"many rewrites", 16, 12, 40}, {"64 peers", 16, 64, 7},
                                   {"3 sectors", 3, 2, 30}, {"6 sectors, 64 peers", 6, 64, 9}};

static void make_plain(const Content &c, Model *m, uint32_t seed = 7)
{
    fresh(c.sectors);
    m->clear();
    CHECK(lib_open(nullptr) == ESP_OK);
    CHECK(fill(m, c.peers, c.rewrites, seed));
    lib_close();
}

static void t_format(void)
{
    g_test = "image read by the ESP-IDF library";
    for (const Content &c : CONTENTS) {
        g_where = c.name;
        Model m;
        make_plain(c, &m);
        CHECK(plain_text_left());
        const size_t items = count_items(nullptr);
        nvsenc_result_t r;
        F.power_on();
        const int rc = run(&r);
        CHECK(r.action == NVSENC_DO_MIGRATE && r.migrated);
        check_finished(m, rc, r);
        CHECK(items > 8 && count_items(KEY) == items);
        // and it stays usable: write, reboot, read, still nothing in plain text
        CHECK(lib_open(KEY) == ESP_OK && fill(&m, c.peers, 3, 900));
        lib_close();
        F.power_on();
        CHECK(run(&r) == 0 && r.action == NVSENC_DO_OPEN_ENC);
        CHECK(matches(KEY, m) && !plain_text_left());
    }
}

// What ESP-IDF does by itself when build and partition do not match. Documents the danger; nvsenc prevents it.
static void t_mismatch(void)
{
    g_test = "library alone, build and partition do not match";
    Model m;
    g_where = "encrypted build, plain N";
    make_plain(CONTENTS[0], &m);
    esp_err_t e = lib_open(KEY);
    lib_close();
    const bool plain_survives = matches(nullptr, m);
    printf("  encrypted open of a plain N : returns %s, items left for a plain build: %s, content still in flash: %s\n",
           e == ESP_OK ? "ESP_OK" : "an error", plain_survives ? "all" : "none", flash_has(MARK) ? "yes" : "no");
    CHECK(e == ESP_OK && !plain_survives && count_items(nullptr) == 0);

    g_where = "plain build, encrypted N";
    make_plain(CONTENTS[0], &m);
    nvsenc_result_t r;
    CHECK(run(&r) == 0 && r.migrated);
    const std::vector<uint8_t> backup(F.mem.begin() + NVS_ADDR, F.mem.begin() + NVS_ADDR + g_nvs_sectors * 4096);
    e = lib_open(nullptr);
    lib_close();
    const size_t left = count_items(KEY);
    printf("  plain open of an encrypted N: returns %s, items left for an encrypted build: %u\n",
           e == ESP_OK ? "ESP_OK" : "an error", (unsigned)left);
    CHECK(e == ESP_OK && left == 0);

    // The same accident with nvsenc: noticed, nothing touched, and the backup of the encrypted N brings it back
    make_plain(CONTENTS[0], &m);
    CHECK(run(&r) == 0 && r.migrated);
    CHECK(lib_open(nullptr) == ESP_OK);     // someone flashes an old build once
    lib_close();
    F.power_on();
    const std::vector<uint8_t> before = F.mem;
    CHECK(run(&r) != 0 && r.action == NVSENC_DO_REFUSE && r.why == NVSENC_WHY_WIPED && F.mem == before);
    memcpy(&F.mem[NVS_ADDR], backup.data(), backup.size());
    CHECK(run(&r) == 0 && r.action == NVSENC_DO_OPEN_ENC && matches(KEY, m));
}

// Independent of the code under test: can the identity still be had from the flash as it is now?
static bool recoverable(const std::vector<uint8_t> &plain_n, const std::vector<uint8_t> &image)
{
    auto same = [](uint32_t a, const std::vector<uint8_t> &v) {
        for (size_t i = 0; i < v.size(); i++) {
            if (F.mem[a + i] != v[i] || F.weak[a + i]) return false;
        }
        return true;
    };
    return same(NVS_ADDR, plain_n) || same(NVS_ADDR, image) || same(STAGE_ADDR + 4096, image);
}

static void t_one_cut(void)
{
    g_test = "power loss once, at every operation";
    for (const Content &c : CONTENTS) {
        Model m;
        make_plain(c, &m);
        const FakeFlash start = F;
        const std::vector<uint8_t> plain_n(F.mem.begin() + NVS_ADDR, F.mem.begin() + NVS_ADDR + c.sectors * 4096);
        nvsenc_result_t r;
        F.power_on();
        CHECK(run(&r) == 0 && r.migrated);
        const long ops = F.ops;
        const std::vector<uint8_t> image(F.mem.begin() + NVS_ADDR, F.mem.begin() + NVS_ADDR + c.sectors * 4096);
        printf("  %-20s %ld operations x %d kinds of cut\n", c.name, ops, (int)FakeFlash::TEARS);
        for (long at = 0; at < ops; at++) {
            for (int tear = 0; tear < FakeFlash::TEARS; tear++) {
                g_where = std::string(c.name) + " op " + std::to_string(at) + " kind " + std::to_string(tear);
                F = start;
                F.rng = (uint32_t)(at * 8 + tear + 1) * 2654435761u | 1;
                F.power_on();
                F.cut(at, (FakeFlash::Tear)tear);
                CHECK(run(&r) != 0 || r.migrated);          // a dead flash never ends in "open plain"
                CHECK(recoverable(plain_n, image));
                F.power_on();
                const int rc = run(&r);
                check_finished(m, rc, r);
            }
        }
    }
}

// The operation that writes the first GO or DONE record
static long record_op(const FakeFlash &start, bool want_done)
{
    for (long at = 0;; at++) {
        F = start;
        F.power_on();
        F.cut(at, FakeFlash::AFTER);
        nvsenc_result_t r;
        CHECK(run(&r) != 0);
        F.power_on();
        bool go = false, done = false;
        nvsenc_io_t io = make_io();
        CHECK(nvsenc_stage_records(&io, &go, &done) == 0);
        if (want_done ? done : go) return at;
    }
}

// Records and sectors that were cut off so late that they read correctly on some boots and not on others
static void t_weak_bits(int runs)
{
    g_test = "a record that is valid only on some boots, then more power losses";
    Model m;
    make_plain(CONTENTS[0], &m);
    const FakeFlash start = F;
    const long go = record_op(start, false), done = record_op(start, true);
    printf("  GO is operation %ld, DONE is operation %ld\n", go, done);
    CHECK(go > 0 && done > go);
    for (int n = 0; n < runs; n++) {
        // GO, DONE, or the last operation on some sector of N
        const long at = n % 3 == 0 ? go : n % 3 == 1 ? done : go + 1 + n / 3 % (done - go - 1);
        F = start;
        F.rng = (uint32_t)(n + 1) * 2654435761u | 1;
        F.power_on();
        F.cut(at, FakeFlash::MARGINAL);
        g_where = "run " + std::to_string(n) + ", op " + std::to_string(at);
        nvsenc_result_t r;
        CHECK(run(&r) != 0);
        for (int k = (int)(F.rnd() % 3); k > 0; k--) {
            F.power_on();
            F.cut((long)(F.rnd() % 90), (FakeFlash::Tear)(F.rnd() % FakeFlash::TEARS));
            run(&r);
            CHECK(!r.open_plain);
        }
        F.power_on();
        const int rc = run(&r);
        check_finished(m, rc, r);
    }
    // The same DONE, S cannot be erased any more, and N is in use: what is written to N must not be lost
    for (int n = 0; n < runs / 4; n++) {
        g_where = "S cannot be erased, run " + std::to_string(n);
        F = start;
        F.rng = (uint32_t)(n + 1) * 2654435761u | 1;
        F.power_on();
        F.cut(done, FakeFlash::MARGINAL);
        nvsenc_result_t r;
        CHECK(run(&r) != 0);
        F.dead_addr = STAGE_ADDR + F.rnd() % (NVS_SECTORS + 1) * 4096;
        F.dead_from = 0;
        Model m2 = m;
        for (int boot = 0; boot < 12; boot++) {
            F.power_on();
            CHECK(run(&r) == 0 && r.open_enc);
            CHECK(matches(KEY, m2));
            CHECK(lib_open(KEY) == ESP_OK && put(&m2, "microlink", KEYS[boot % 6], secret(32, 700 + (uint32_t)boot)));
            lib_close();
        }
    }
}

static void t_many_cuts(int runs)
{
    g_test = "power loss again and again";
    long cuts = 0;
    for (int n = 0; n < runs; n++) {
        const Content &c = CONTENTS[n % 5];
        static Model models[5];
        static FakeFlash starts[5];
        if (models[n % 5].empty()) {
            make_plain(c, &models[n % 5]);
            starts[n % 5] = F;
        }
        F = starts[n % 5];
        g_nvs_sectors = c.sectors;
        F.rng = (uint32_t)(n + 1) * 2654435761u | 1;
        F.power_on();
        nvsenc_result_t r;
        g_where = std::string(c.name) + " run " + std::to_string(n) + ":";
        const int max_cuts = 2 + (int)(F.rnd() % 14);
        for (int k = 0; k < max_cuts; k++) {
            // often very early, so that the same step is hit repeatedly
            const long at = (long)(F.rnd() % (F.rnd() % 3 ? 12 : 700));
            const auto tear = (FakeFlash::Tear)(F.rnd() % FakeFlash::TEARS);
            g_where += " " + std::to_string(at) + "/" + std::to_string((int)tear);
            F.cut(at, tear);
            run(&r);
            cuts += F.off;
            CHECK(!r.open_plain);
            F.power_on();
        }
        const int rc = run(&r);
        check_finished(models[n % 5], rc, r);
    }
    printf("  %d runs, %ld power losses\n", runs, cuts);
}

// The NVS library itself loses power while it writes; the next boot migrates what is left.
static void t_cut_in_library(int runs)
{
    g_test = "power loss inside the NVS library, then migration";
    long classes[8] = {0};
    for (int n = 0; n < runs; n++) {
        g_where = "run " + std::to_string(n);
        fresh(n % 2 ? 4 : 16);
        F.rng = (uint32_t)(n + 1) * 2654435761u | 1;
        Model m;
        CHECK(lib_open(nullptr) == ESP_OK);
        F.cut((long)(F.rnd() % 1500), (FakeFlash::Tear)(F.rnd() % FakeFlash::LIB_TEARS));
        for (int i = 0; i < 12 && !F.off; i++) fill(&m, 20, 2, 7);      // the same keys and the same peers every time
        lib_close();
        F.power_on();
        const FakeFlash torn = F;
        // What the library makes of it without encryption ...
        std::map<std::string, Bytes> want;
        for (const auto &e : m) {
            Model one;
            one.insert(e);
            F = torn;
            if (matches(nullptr, one)) want.insert(e);
        }
        F = torn;
        const size_t items = count_items(nullptr);
        // ... is what must be there after migrating
        F = torn;
        nvsenc_result_t r;
        const int rc = run(&r);
        classes[r.scan.cls]++;
        CHECK(rc == 0 && r.open_enc);
        CHECK(!plain_text_left() && stage_gone());
        F.power_on();
        CHECK(count_items(KEY) == items);
        CHECK(matches(KEY, want));
    }
    printf("  %d runs; N was plain %ld, empty %ld, blank %ld times\n", runs, classes[NVSENC_N_PLAIN],
           classes[NVSENC_N_EMPTY], classes[NVSENC_N_BLANK]);
}

static void t_first_use(int runs)
{
    g_test = "new board: power loss during the first encrypted writes";
    for (int n = 0; n < runs; n++) {
        g_where = "run " + std::to_string(n);
        fresh();
        F.rng = (uint32_t)(n + 1) * 2654435761u | 1;
        nvsenc_result_t r;
        for (int k = 0; k < 3; k++) {
            CHECK(run(&r, KEY, n & 1) == 0 && r.open_enc);
            CHECK(lib_open(KEY) == ESP_OK);
            F.cut((long)(F.rnd() % 12), (FakeFlash::Tear)(F.rnd() % FakeFlash::LIB_TEARS));
            fill(nullptr, 2, 1, 1);
            lib_close();
            F.power_on();
        }
        CHECK(run(&r, KEY, n & 1) == 0 && r.open_enc);
        CHECK(!plain_text_left());
        Model m;
        CHECK(lib_open(KEY) == ESP_OK && fill(&m, 2, 1, 1));
        lib_close();
        CHECK(matches(KEY, m));
    }
}

static void t_refuse(void)
{
    g_test = "refuse without touching anything";
    Model m;
    nvsenc_result_t r;
    make_plain(CONTENTS[0], &m);
    const FakeFlash plain_f = F;
    CHECK(run(&r) == 0 && r.migrated);
    const FakeFlash enc_f = F;
    auto untouched = [&](const FakeFlash &f, const uint8_t *key, bool migrate, nvsenc_action_t want, nvsenc_why_t why) {
        F = f;
        F.power_on();
        const int rc = run(&r, key, migrate);
        CHECK(r.action == want && r.why == why && F.mem == f.mem && F.erases == 0 && F.programs == 0);
        CHECK((rc == 0) == (want != NVSENC_DO_REFUSE));
    };
    g_where = "no key, plain";
    untouched(plain_f, nullptr, true, NVSENC_DO_OPEN_PLAIN, NVSENC_WHY_NO_KEY);
    g_where = "migration not enabled";
    untouched(plain_f, KEY, false, NVSENC_DO_OPEN_PLAIN, NVSENC_WHY_NOT_ALLOWED);
    g_where = "no key, encrypted (also: a build without encryption, with the guard)";
    untouched(enc_f, nullptr, false, NVSENC_DO_REFUSE, NVSENC_WHY_FOREIGN);
    g_where = "another key (flash moved to another board)";
    untouched(enc_f, KEY2, true, NVSENC_DO_REFUSE, NVSENC_WHY_FOREIGN);
    g_where = "encrypted, normal boot";
    untouched(enc_f, KEY, true, NVSENC_DO_OPEN_ENC, NVSENC_WHY_OK);

    // Every state in the middle of a migration, met by a build without the key or with another one
    F = plain_f;
    F.power_on();
    run(&r);
    const long ops = F.ops;
    int refused = 0;
    for (long at = 0; at < ops; at++) {
        F = plain_f;
        F.power_on();
        F.cut(at, FakeFlash::AFTER);
        run(&r);
        F.power_on();
        const FakeFlash mid = F;
        bool go, done;
        nvsenc_io_t io = make_io();
        CHECK(nvsenc_stage_records(&io, &go, &done) == 0);
        for (const uint8_t *k : {(const uint8_t *)nullptr, (const uint8_t *)KEY2}) {
            g_where = "middle, op " + std::to_string(at) + (k ? ", other key" : ", no key");
            F = mid;
            const int rc = run(&r, k, false);
            if (go || done) {
                CHECK(rc != 0 && r.action == NVSENC_DO_REFUSE);
                refused++;
            }
            CHECK(F.mem == mid.mem);
        }
    }
    CHECK(refused > 50);
}

// Operations fail (no power loss). Whatever happens, the next healthy boot must bring everything back.
static void t_flash_errors(void)
{
    g_test = "flash errors";
    Model m;
    make_plain(CONTENTS[0], &m);
    const FakeFlash start = F;
    nvsenc_result_t r;
    F.power_on();
    run(&r);
    const long ops = F.ops;
    int stayed_plain = 0, refused = 0;
    for (long at = 0; at < ops; at++) {
        for (const long len : {1L, 40L, 1000000L}) {
            g_where = "op " + std::to_string(at) + " len " + std::to_string(len);
            F = start;
            F.power_on();
            F.fail_from = at;
            F.fail_to = at + len;
            const int rc = run(&r);
            F.fail_from = F.fail_to = -1;
            if (r.open_plain) {
                stayed_plain++;
                CHECK(rc == 0 && r.why == NVSENC_WHY_STAGE_FAILED && matches(nullptr, m));
            } else if (r.open_enc) {
                CHECK(rc == 0 && matches(KEY, m));
            } else {
                refused++;
            }
            F.power_on();
            const int rc2 = run(&r);
            CHECK(rc2 == 0 && r.open_enc && matches(KEY, m) && stage_gone());
        }
    }
    printf("  %d times still plain, %d times refused until the next boot\n", stayed_plain, refused);
    for (long at = 0; at < ops; at++) {         // one operation that does nothing and says it did: noticed and repeated
        g_where = "silent op " + std::to_string(at);
        F = start;
        F.power_on();
        F.silent_at = at;
        const int rc = run(&r);
        F.silent_at = -1;
        check_finished(m, rc, r);
    }
    const long go = record_op(start, false), done = record_op(start, true);
    for (long at = 0; at < go; at++) {          // S goes bad after it was written: never relied on
        for (const uint32_t sector : {1u, 2u}) {
            g_where = "decay in S before op " + std::to_string(at) + ", sector " + std::to_string(sector);
            F = start;
            F.power_on();
            F.decay_at = at;
            F.decay_addr = STAGE_ADDR + sector * 4096 + 100;
            const int rc = run(&r);
            F.decay_at = -1;
            CHECK(rc == 0 && matches(r.open_enc ? KEY : nullptr, m));
            F.power_on();
            const int rc2 = run(&r);
            CHECK(rc2 == 0 && r.open_enc && matches(KEY, m) && stage_gone());
        }
    }
    for (uint32_t s = 0; s <= NVS_SECTORS; s++) {   // a sector of S cannot be erased afterwards: N stays usable
        g_where = "S sector " + std::to_string(s) + " cannot be erased any more";
        F = start;
        F.power_on();
        F.dead_addr = STAGE_ADDR + s * 4096;
        F.dead_from = done;
        CHECK(run(&r) == 0 && r.open_enc && matches(KEY, m));
        Model m2 = m;
        for (int boot = 0; boot < 3; boot++) {
            CHECK(lib_open(KEY) == ESP_OK && put(&m2, "microlink", KEYS[0], secret(32, 500 + (uint32_t)boot)));
            lib_close();
            F.power_on();
            F.dead_from = 0;
            CHECK(run(&r) == 0 && r.open_enc && matches(KEY, m2) && !plain_text_left());
        }
    }
    g_where = "old firmware where S goes";
    for (int i = 0; i < 20; i++) {
        F = start;
        F.rng = (uint32_t)i * 7919 + 1;
        for (uint32_t a = 0; a < (NVS_SECTORS + 1) * 4096; a++) F.mem[STAGE_ADDR + a] = (uint8_t)F.rnd();
        F.power_on();
        const int rc = run(&r);
        check_finished(m, rc, r);
    }
    for (int i = 0; i < 300; i++) {             // a byte that cannot be programmed
        F = start;
        F.rng = (uint32_t)i * 7919 + 1;
        const bool in_stage = i & 1;
        F.stuck_addr = (int)((in_stage ? STAGE_ADDR : NVS_ADDR) + F.rnd() % (NVS_SECTORS * 4096));
        g_where = "bad byte at " + std::to_string(F.stuck_addr);
        const int rc = run(&r);
        if (rc == 0) CHECK(r.open_enc ? matches(KEY, m) : matches(nullptr, m));
        F.stuck_addr = -1;
        F.power_on();
        CHECK(run(&r) == 0 && r.open_enc && matches(KEY, m));
    }
}

// ---- the state table: every combination of inputs ----

static void t_table(void)
{
    g_test = "state table, all combinations";
    g_where = "";
    int n = 0;
    for (unsigned b = 0; b < 1u << 12; b++) {
        for (int c = 0; c <= NVSENC_N_FOREIGN; c++) {
            nvsenc_view_t v = {};
            v.have_key = b & 1;
            v.may_migrate = b & 2;
            v.stage_ok = b & 4;
            v.stage_writable = b & 8;
            v.go = b & 16;
            v.done = b & 32;
            v.key_match = b & 64;
            v.stage_valid = b & 128;
            v.stage_blank = b & 256;
            v.nvs_is_image = b & 512;
            v.leftover = b & 1024;
            v.old_version = b & 2048;
            v.cls = (nvsenc_class_t)c;
            nvsenc_why_t why;
            const nvsenc_action_t a = nvsenc_decide(&v, &why);
            n++;
            if (!v.have_key) CHECK(a == NVSENC_DO_OPEN_PLAIN || a == NVSENC_DO_REFUSE);
            if (v.go || v.done) CHECK(a != NVSENC_DO_OPEN_PLAIN && a != NVSENC_DO_MIGRATE && a != NVSENC_DO_OPEN_ENC);
            if (a == NVSENC_DO_OPEN_PLAIN) CHECK(c == NVSENC_N_BLANK || c == NVSENC_N_EMPTY || c == NVSENC_N_PLAIN);
            if (a == NVSENC_DO_OPEN_ENC) CHECK(c == NVSENC_N_BLANK || c == NVSENC_N_EMPTY || c == NVSENC_N_ENC);
            if (a == NVSENC_DO_MIGRATE) CHECK(v.may_migrate && v.stage_writable && (c == NVSENC_N_PLAIN || c == NVSENC_N_EMPTY));
            if (a == NVSENC_DO_RESUME) CHECK(v.go && !v.done && v.stage_valid && v.key_match && v.stage_writable);
            if (a == NVSENC_DO_CLEAN) CHECK((v.nvs_is_image && v.key_match) || c == NVSENC_N_ENC ||
                                            (v.done && !v.stage_valid && (c == NVSENC_N_EMPTY || c == NVSENC_N_BLANK)));
            CHECK((a == NVSENC_DO_REFUSE) <= (why != NVSENC_WHY_OK));
        }
    }
    printf("  %d combinations\n", n);
}

static void print_table(void)
{
    puts("records | S image | N (class)  | key | may migrate -> action (reason)");
    for (int rec = 0; rec < 3; rec++) {
        for (int img = 0; img < (rec ? 3 : 1); img++) {
            for (int c = 0; c <= NVSENC_N_FOREIGN; c++) {
                for (int k = 0; k < 3; k++) {
                    nvsenc_view_t v = {};
                    v.go = rec == 1;
                    v.done = rec == 2;
                    v.have_key = k > 0;
                    v.may_migrate = k > 1;
                    v.key_match = v.have_key;
                    v.stage_ok = v.stage_writable = true;
                    v.stage_valid = img == 0;
                    v.stage_blank = img == 1;
                    v.leftover = c == NVSENC_N_EMPTY;
                    v.cls = (nvsenc_class_t)c;
                    nvsenc_why_t why;
                    const nvsenc_action_t a = nvsenc_decide(&v, &why);
                    printf("%-7s | %-7s | %-10s | %-3s | %-3s -> %s (%s)\n", rec == 0 ? "none" : rec == 1 ? "GO" : "DONE",
                           rec == 0 ? "-" : img == 0 ? "valid" : img == 1 ? "blank" : "damaged",
                           nvsenc_class_name(v.cls), k ? "yes" : "no", k > 1 ? "yes" : "no", nvsenc_action_name(a),
                           nvsenc_why_name(why));
                }
            }
        }
    }
}

static void write_file(const std::string &name, const uint8_t *p, size_t n)
{
    FILE *f = fopen(name.c_str(), "wb");
    if (!f || fwrite(p, 1, n, f) != n) exit(2);
    fclose(f);
}

static void dump(const std::string &dir)
{
    Model m;
    make_plain(CONTENTS[1], &m);
    write_file(dir + "/plain.bin", &F.mem[NVS_ADDR], g_nvs_sectors * 4096);
    nvsenc_result_t r;
    if (run(&r) != 0) exit(2);
    write_file(dir + "/encrypted.bin", &F.mem[NVS_ADDR], g_nvs_sectors * 4096);
    write_file(dir + "/key.bin", KEY, 64);
}

int main(int argc, char **argv)
{
    memcpy(KEY2, KEY, 64);
    KEY2[0] ^= 1;
    if (argc > 1 && !strcmp(argv[1], "table")) {
        print_table();
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "dump")) {
        dump(argv[2]);
        return 0;
    }
    const bool quick = argc > 1 && !strcmp(argv[1], "quick");     // for the mutation runs
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"format", t_format},
        {"mismatch", t_mismatch},
        {"table", t_table},
        {"refuse", t_refuse},
        {"flash errors", t_flash_errors},
        {"one cut", t_one_cut},
    };
    for (auto &t : tests) {
        printf("%s\n", t.name);
        if (t.fn == t_one_cut) CHECK(g_scraps == 0);        // without a power loss S is completely blank
        t.fn();
        fflush(stdout);
        if (quick && g_failed) break;
    }
    if (!quick || !g_failed) {
        puts("weak bits");
        t_weak_bits(quick ? 1500 : 6000);
        puts("many cuts");
        t_many_cuts(quick ? 1500 : 20000);
        puts("cut in library");
        t_cut_in_library(quick ? 300 : 3000);
        puts("first use");
        t_first_use(quick ? 300 : 3000);
    }
    printf("header scraps after a cut in the last erase: %d times\n", g_scraps);
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
