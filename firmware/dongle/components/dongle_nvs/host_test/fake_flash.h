// A NOR flash that can lose power in the middle of any program or erase operation.
#pragma once
#include <stdint.h>
#include <vector>

struct FakeFlash {
    static const uint32_t SIZE = 0x40000, SECTOR = 4096, PAGE = 256;
    enum Tear {                 // what is left of the operation that is cut off
        BEFORE,                 // nothing done
        AFTER,                  // all done, power fails right after it
        UNSTABLE,               // every bit it was changing reads at random, and differently after every boot
        PARTIAL,                // program: some leading bytes done, one unstable; erase: some leading 256 B done, rest unstable
        MARGINAL,               // all done, but one bit reads at random from now on, differently after every boot
        TEARS,
        LIB_TEARS = MARGINAL    // for cuts inside the NVS library, which has no defence against MARGINAL itself
    };
    std::vector<uint8_t> mem = std::vector<uint8_t>(SIZE, 0xff);
    std::vector<uint8_t> weak = std::vector<uint8_t>(SIZE, 0);   // bits that still change from boot to boot
    long ops = 0;               // one program of up to 256 bytes, or one sector erase
    long cut_at = -1;           // operation number at which the power fails
    Tear tear = BEFORE;
    bool off = false;
    long fail_from = -1, fail_to = -1;      // operations in this range report an error and do nothing
    int stuck_addr = -1;        // this byte never programs correctly
    long silent_at = -1;        // this operation reports success and does nothing
    long decay_at = -1;         // before this operation the byte at decay_addr loses its content
    uint32_t decay_addr = 0;
    long dead_from = -1;        // from this operation on the sector at dead_addr cannot be erased any more
    uint32_t dead_addr = 0;
    uint32_t rng = 1;
    long programs = 0, erases = 0;

    uint32_t rnd();
    void power_on();            // new boot: weak bits get new values
    void cut(long after_ops, Tear t);
    int read(uint32_t a, void *buf, uint32_t len);
    int program(uint32_t a, const void *buf, uint32_t len);
    int erase(uint32_t a, uint32_t len);
private:
    void weaken(uint32_t a, uint8_t bits);
    void weaken_one(const std::vector<uint32_t> &where, const std::vector<uint8_t> &bits);
};
extern FakeFlash F;

static const uint32_t NVS_ADDR = 0x9000, NVS_SECTORS = 16;
static const uint32_t STAGE_ADDR = 0x20000;
extern uint32_t g_nvs_sectors;
