#pragma once
#include <cstdint>
#include <vector>

namespace ps5::gpu::offline {
inline std::vector<uint32_t> blank_fixture(uint32_t base, uint32_t handle) {
    const auto label = base + 15 * 4;
    return {
        0xc0064900, 0x528, 0x60000000, 0x2000, 0, 0, 0, 0,
        0xc004105c, handle, UINT32_MAX, 1, 0, 0,
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0x40000000, 0, 0, label, 0, 4,
        0xc0064900, 0x514, 0x20000000, label, 0, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000, label,
        0xc0053c00, 0x13, label, 0, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x320,
        0xc0064900, 0x528, 0x60000000, 0x2010, 0, 0, 0, 0,
        0xc0064900, 0x528, 0x42000000, 0x2020, 0, 9, 0, 0
    };
}
}
