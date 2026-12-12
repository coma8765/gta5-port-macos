#pragma once
#include "ps5/cpu.hpp"

#include <unordered_map>
#include <vector>

namespace ps5::services {
// Only the session owner can supply files. Guest handles never name host resources.
class Files {
    struct File {
        std::vector<uint8_t> bytes;
        std::size_t position{};
    };
    std::unordered_map<uint64_t, File> files;

public:
    void preopen(uint64_t handle, std::vector<uint8_t> data);
    [[nodiscard]] int64_t read(cpu::GuestMemory&, uint64_t handle, uint64_t destination,
                               uint64_t length);
};
}
