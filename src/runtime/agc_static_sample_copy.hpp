#pragma once
#include "ps5/cpu.hpp"

#include <array>
#include <bit>

namespace ps5::runtime {
// The third sampler clones the complete pixel payload from the static
// draw. The destination is reserved only after the intervening dispatch.
class StaticSampleCopy {
    using Payload = std::array<uint8_t, 20 * sizeof(uint32_t)>;
    static constexpr uint64_t bytes = 8 + sizeof(Payload);
    uint64_t pinned{}, first_free{}, tail{};

    static bool header(cpu::Engine& engine, uint64_t address) {
        std::array<uint8_t, 8> raw{};
        return engine.gpu_readable(address, bytes) &&
               engine.memory().read(address, raw) == cpu::CopyResult::ok &&
               std::bit_cast<std::array<uint32_t, 2>>(raw) == std::array<uint32_t, 2>{0xc0147600, 12};
    }

    bool unchanged(cpu::Engine& engine, uint64_t address) const {
        Payload current{};
        return engine.memory().read(address + 8, current) == cpu::CopyResult::ok && current == data;
    }

    bool intact(cpu::Engine& engine) const {
        return source_retained(engine) && destination >= first_free && destination % 4 == 0 &&
               destination <= tail - bytes && header(engine, destination);
    }

public:
    uint64_t source{}, destination{};
    Payload data{};

    bool pin(cpu::Engine& engine, uint64_t base, uint64_t packet, uint64_t draw) {
        *this = {};
        // The UC list packet and primitive reservation immediately precede
        // DRAW_INDEX_AUTO. An earlier, identical pixel packet is not its source.
        constexpr uint64_t preceding = bytes + 20 + 56;
        if (!base || base > UINT64_MAX - 0x400000 || packet < base || packet % 4 ||
            draw < packet || draw - packet != preceding || draw > base + 0x400000 - 0x8600 - 12 ||
            !header(engine, packet) || engine.memory().read(packet + 8, data) != cpu::CopyResult::ok)
            return false;
        first_free = draw + 12;
        tail = base + 0x400000 - 0x8600;
        source = pinned = packet;
        return true;
    }

    bool matches(cpu::Engine& engine, const cpu::Registers& args, uint64_t cursor, auto word) const {
        return intact(engine) && cursor == destination + bytes && args.rsp % 16 == 8 &&
               args.rsp <= UINT64_MAX - 0x48 && args.rbp == args.rsp + 0x48 &&
               args.rdi == destination + 8 && args.rsi == source + 8 && args.rdx == data.size() &&
               word(args.rsp + 8) == destination && word(args.rsp + 16) == args.rdi;
    }

    // After publication only the original draw must keep these exact bytes.
    bool source_retained(cpu::Engine& engine) const {
        return pinned && source == pinned && header(engine, source) && unchanged(engine, source);
    }

    bool copied(cpu::Engine& engine) const {
        return intact(engine) && unchanged(engine, destination);
    }
};
}
