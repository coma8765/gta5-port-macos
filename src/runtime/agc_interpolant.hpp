#pragma once
#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceAgc.txt#L135
inline constexpr auto interpolant_nid = "dbOlWdppb4o";
inline bool interpolant_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", interpolant_nid);
}

// sceAgcCreateInterpolantMapping at the first primitive shader bind. With no
// pixel shader, all 32 SPI_PS_INPUT_CNTL registers use identity mapping.
// AnyPS5 7251c7a862859da6026950850db2287ae027ba14,
// Shader/src/InterpolantMapping.cpp:83-92 and ShaderConstants.hpp:8.
// Frame-independent null-PS mapping.
inline uint64_t agc_interpolant_mapping(cpu::Engine& engine, uint64_t output,
                                         uint64_t primitive_shader) {
    static_assert(std::endian::native == std::endian::little);
    auto& memory = engine.memory();
    if (!primitive_shader || primitive_shader > UINT64_MAX - 96)
        throw std::runtime_error("invalid_interpolant_primitive_shader");
    std::array<uint8_t, 256> prior{};
    if (!output || output % 4 || output > UINT64_MAX - 256 ||
        memory.read(output, prior) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_interpolant_output");
    std::array<uint8_t, 96> header{};
    if (memory.read(primitive_shader, header) != cpu::CopyResult::ok || header[90] != 2)
        throw std::runtime_error("invalid_interpolant_primitive_shader");
    uint32_t image_size{};
    std::memcpy(&image_size, header.data() + 64, sizeof(image_size));
    const auto extent = image_size ? image_size : uint32_t{96};
    if (extent < 96 || primitive_shader > UINT64_MAX - extent ||
        (output < primitive_shader + extent && primitive_shader < output + 256))
        throw std::runtime_error("invalid_interpolant_output");
    std::array<uint32_t, 64> pairs{};
    for (uint32_t i = 0; i < 32; ++i) {
        pairs[2 * i] = 0x191 + i;
        pairs[2 * i + 1] = i;
    }
    if (memory.write(output, std::bit_cast<std::array<uint8_t, 256>>(pairs)) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_interpolant_output");
    return 0;
}

// sceAgcCreateInterpolantMapping at the first primitive shader bind. The
// legacy wrapper keeps its observed frame contract and delegates the effect.
inline uint64_t agc_interpolant(cpu::Engine& engine, const cpu::Registers& args) {
    if (args.rdx) throw std::runtime_error("unsupported_interpolant_pixel_shader");
    if ((args.rsp & 15) != 8 || args.rsp > UINT64_MAX - 0x148 ||
        args.rbp != args.rsp + 0x148 || args.rdi != args.rsp + 8)
        throw std::runtime_error("invalid_interpolant_frame");
    return agc_interpolant_mapping(engine, args.rdi, args.rsi);
}
}
