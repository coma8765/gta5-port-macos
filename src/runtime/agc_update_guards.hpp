#pragma once
#include "runtime/native_startup.hpp"

namespace ps5::runtime {

template<size_t Size>
struct RegisterSnapshot {
    std::array<uint8_t, Size> bytes{};
    uint64_t source{};

    bool pin(cpu::Engine& engine, uint64_t address) {
        source = 0;
        if (!address || engine.memory().read(address, bytes) != cpu::CopyResult::ok) return false;
        source = address;
        return true;
    }

    bool matches(cpu::Engine& engine, uint64_t address, uint64_t destination = 0) const {
        std::array<uint8_t, Size> live{};
        auto same = [&](uint64_t at) {
            return engine.memory().read(at, live) == cpu::CopyResult::ok && live == bytes;
        };
        return source && source == address && same(source) && (!destination || same(destination));
    }
};

struct NestedPublication {
    uint64_t end{};
    bool consume(uint64_t restart, uint64_t cursor) {
        if (!end || restart != end || cursor != end) return false;
        end = 0;
        return true;
    }
};
}
