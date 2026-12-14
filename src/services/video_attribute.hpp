#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cstring>

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceVideoOut.txt#L19-L39
inline constexpr auto video_attribute_nid = "PjS5uASwcV8";

inline bool video_attribute_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceVideoOut.prx", video_attribute_nid);
}

// sceVideoOutSetBufferAttribute2 returns void. The PS5 sentinel probes show
// an 80-byte write, including a zero pitch at +20. Tiling 0 is tiled.
// Keep the raw format here. This setter neither registers nor presents a surface.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceVideoOut/include/Buffer.hpp#L12-L13
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/reports/hardware/report-20261013-172400.log#L9728-L9755
inline void video_attribute(cpu::GuestMemory& memory, uint64_t output, uint64_t format,
                            uint32_t tiling, uint32_t width, uint32_t height, uint64_t option,
                            uint32_t dcc, uint64_t clear) {
    if (format != 0x8000000022000000ULL || tiling || width != 3840 || height != 2160 ||
        option || dcc || clear)
        throw std::runtime_error("unsupported_video_attribute");

    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 80> bytes{};
    std::memcpy(bytes.data() + 12, &width, sizeof(width));
    std::memcpy(bytes.data() + 16, &height, sizeof(height));
    std::memcpy(bytes.data() + 32, &format, sizeof(format));
    if (!output || output % 8 || memory.write(output, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("video_attribute_unwritable");
}
}
