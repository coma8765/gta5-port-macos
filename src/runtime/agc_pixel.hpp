#pragma once
#include "services/shader.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime {
enum class PixelFrame { bind, update };

// dbOlWdppb4o is sceAgcCreateInterpolantMapping_10000. AnyPS5
// 7251c7a862859da6026950850db2287ae027ba14, core/libs/SceShaders.hpp:53-89,
// prx/libSceAgc/Shader/src/InterpolantMapping.cpp:51-55,68-124,183-185 and
// ShaderUtils.cpp:131-176. The caller verifies both relocated shader images.
// Frame-independent PS/GS semantic mapping. The caller supplies already
// selected shader images and a writable 256-byte output range.
inline uint64_t agc_pixel_mapping(cpu::Engine& engine, uint64_t output,
                                  uint64_t geometry_shader, uint64_t pixel_shader) {
    static_assert(std::endian::native == std::endian::little);
    auto& memory = engine.memory();
    std::array<uint8_t, 256> prior{};
    if (!output || output % 4 || output > UINT64_MAX - 256 ||
        memory.read(output, prior) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_interpolant_output");
    if (!geometry_shader || !pixel_shader)
        throw std::runtime_error("invalid_interpolant_shader");
    struct Semantics {
        uint32_t count{};
        std::array<uint32_t, (services::Shader::max_header - 96) / 4> words{};
    };
    auto read = [&](uint64_t shader, bool pixel) {
        std::array<uint8_t, 96> header{};
        if (!shader || shader % 8 || shader > UINT64_MAX - header.size() ||
            memory.read(shader, header) != cpu::CopyResult::ok || header[90] != (pixel ? 1 : 2))
            throw std::runtime_error("invalid_interpolant_shader");
        uint32_t size;
        uint64_t address;
        std::memcpy(&size, header.data() + 64, 4);
        std::memcpy(&address, header.data() + (pixel ? 48 : 56), 8);
        if (size < 360 || size > services::Shader::max_header || size % 8 ||
            shader > UINT64_MAX - size ||
            (output < shader + size && shader < output + 256))
            throw std::runtime_error("invalid_interpolant_shader");
        Semantics list;
        if (pixel) std::memcpy(&list.count, header.data() + 80, 4);
        else std::memcpy(&list.count, header.data() + 86, 2);
        if (!list.count) return list;
        if ((pixel && list.count > 32) || list.count > list.words.size() ||
            address % 4 || address < shader + header.size() || address > shader + size ||
            list.count > (shader + size - address) / 4 ||
            memory.read(address, {reinterpret_cast<uint8_t*>(list.words.data()), 4 * list.count})
                != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_interpolant_semantics");
        return list;
    };
    const auto inputs = read(pixel_shader, true);
    const auto outputs = read(geometry_shader, false);
    std::array<uint32_t, 64> pairs{};
    for (uint32_t i = 0; i < 32; ++i) {
        pairs[2 * i] = 0x191 + i;
        auto& value = pairs[2 * i + 1];
        if (i >= inputs.count) {
            value = i;
            continue;
        }
        const auto ps = inputs.words[i];
        if (ps & 0x00300000u) throw std::runtime_error("unsupported_interpolant_f16");
        // Missing exports use the PS default. The first matching GS semantic
        // supplies its hardware mapping, even when it is zero.
        value = ((ps >> 28) & 3u) << 8;
        value |= 0x20;
        for (uint32_t j = 0; j < outputs.count; ++j) {
            const auto gs = outputs.words[j];
            if ((gs & 255) != (ps & 255)) continue;
            if (gs & 0x00300000u) throw std::runtime_error("unsupported_interpolant_f16");
            if (!(ps & 0x01000000u)) value &= ~0x20u;
            value |= (gs >> 8) & 31;
            if (ps & 0x01400000u) value |= 0x400;
            break;
        }
    }
    if (memory.write(output, std::bit_cast<std::array<uint8_t, 256>>(pairs)) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_interpolant_output");
    return 0;
}

// Legacy bind/update wrappers preserve their observed frame contracts and
// delegate the frame-independent effect above.
inline uint64_t agc_pixel(cpu::Engine& engine, const cpu::Registers& args,
                          PixelFrame frame = PixelFrame::bind) {
    const bool update = frame == PixelFrame::update;
    if ((args.rsp & 15) != 8 || args.rsp > UINT64_MAX - (update ? 0x160 : 0x138) ||
        args.rbp != args.rsp + (update ? 0x38 : 0x138) || args.rdi != args.rsp + (update ? 0x60 : 8))
        throw std::runtime_error("invalid_interpolant_frame");
    return agc_pixel_mapping(engine, args.rdi, args.rsi, args.rdx);
}
}
