#include "fex_invert_bridge.hpp"

#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;

// Negative controls use invented register and memory state. Each trial changes
// one field after prediction and must fail before the check can be credited.
namespace {
struct Cpu {
    uint64_t gregs[16]{}, rip{};
    struct { struct { uint8_t data[256]{}; } sse; } xmm;
    uint8_t avx_high[256]{};
    uint32_t mxcsr{0x1f80};
};

void trial(unsigned fault) {
    invert::Bridge b("shadow");
    b.head = 0x10000;
    Cpu cpu;
    cpu.rip = b.head;
    cpu.gregs[2] = 0x123456ab;
    uint8_t source[]{0x34, 0x51}, target[]{0x70, 0x71};
    uint32_t index = 0, flags = 0x247;
    invert::Plan p{0, 2, reinterpret_cast<uint8_t*>(&index), source, target, 0x20000, 0x30000, 4};
    b.begin(p, cpu, flags);
    if (index || target[0] != 0x70 || target[1] != 0x71 || cpu.gregs[2] != 0x123456ab)
        throw std::runtime_error("shadow prediction committed a live effect");

    const bool partial = fault == 12;
    unsigned retired = partial ? 1 : 30;
    if (partial) {
        cpu.rip += 5; // MOVSXD retired, original zero index and flags remain.
    } else {
        cpu.gregs[0] = index = 2;
        cpu.gregs[1] = 1;
        cpu.gregs[2] = 0x123456ae;
        target[0] = 0xcb;
        target[1] = 0xae;
        flags = 0x202; // ADD 1 + 1 yields no arithmetic flags.
    }
    switch (fault) {
    case 1: ++cpu.rip; break;
    case 2: ++cpu.gregs[15]; break;
    case 3: flags ^= 1; break;
    case 4: ++cpu.xmm.sse.data[255]; break;
    case 5: ++cpu.avx_high[255]; break;
    case 6: ++cpu.mxcsr; break;
    case 7: ++source[1]; break;
    case 8: ++target[0]; break;
    case 9: ++index; break;
    case 10: --retired; break;
    case 11: ++retired; break;
    }
    try {
        b.verify(cpu, flags, retired, partial || fault == 11);
    } catch (const std::runtime_error& e) {
        if (!fault || partial || b.checks || b.chunks) throw;
        const auto expected = fault <= 6 ? "invert_shadow_state" :
                              fault <= 9 ? "invert_shadow_memory" : "invert_shadow_retirement";
        if (std::string_view(e.what()) != expected) throw;
        return;
    }
    if ((fault && !partial) || b.checks != 1 || b.chunks != 1 ||
        b.charges != retired || b.partials != unsigned(partial))
        throw std::runtime_error("shadow accepted a mismatch or miscounted a check");
}
}

int main() {
    for (unsigned i = 0; i < 13; ++i) trial(i);
}
