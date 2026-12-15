#pragma once

#include "services/shader.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace ps5::runtime {
// https://github.com/StonedModder/ps5-3.20_libs/blob/main/libSceAgc.c#L1448
inline constexpr auto prim_nid = "D9sr1xGUriE";
inline bool prim_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           services::runtime_function_binding(binding, trap, "libSceAgc.prx", prim_nid);
}

// The CX copy selects the shader for this bind. Guest code runs between
// services, so verify both the selected address and the relocated image again.
class ShaderBind {
    uint8_t type_;
    uint64_t header_{};

public:
    explicit ShaderBind(uint8_t type) : type_(type) {}

    uint64_t select(cpu::GuestMemory& memory, const services::Shader& shaders,
                    uint64_t slot, bool first = false) {
        std::array<uint8_t, 8> bytes{};
        if (!slot || memory.read(slot, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_shader_slot");
        const auto header = std::bit_cast<uint64_t>(bytes);
        const auto* record = shaders.verified(memory, header);
        if (!record || record->type != type_ || (!first && header != header_))
            throw std::runtime_error("invalid_register_shader");
        if (first) header_ = header;
        return header;
    }
};

// AnyPS5 7251c7a862859da6026950850db2287ae027ba14, core/libs/SceShaders.hpp:43-89,
// prx/libSceAgc/Shader/src/PrimState.cpp:36-95 and Shader/include/ShaderConstants.hpp.
// ShaderUtils.cpp GraphicsPrimTypeToGsOut maps line and triangle lists
// to 1 and 2 respectively, unless the GS supplies its own output type.
inline uint64_t agc_prim(cpu::Engine& engine, const cpu::Registers& args) {
    static_assert(std::endian::native == std::endian::little);
    auto& memory = engine.memory();
    const uint64_t cx = args.rdi, uc = args.rsi, gs = args.rcx;
    if (args.rdx || (args.r8 != 4 && args.r8 != 2)) throw std::runtime_error("unsupported_agc_prim_state");
    std::array<uint8_t, services::Shader::header_bytes> image{};
    if (!gs || gs % 8 || gs > UINT64_MAX - image.size() ||
        memory.read(gs, image) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_prim_shader");
    auto field = [&]<class T>(size_t offset, T& value) {
        std::memcpy(&value, image.data() + offset, sizeof(value));
    };
    uint32_t magic, version, size;
    uint64_t specials;
    uint16_t length;
    field(0, magic);
    field(4, version);
    field(40, specials);
    field(64, size);
    field(88, length);
    if (magic != 0x34333231 || version != 0x18 || size != image.size() || image[90] != 2 ||
        length < 48 || length > size || specials % 4 || specials < gs + 96 ||
        specials - gs > size - length)
        throw std::runtime_error("invalid_agc_prim_shader");

    std::array<uint32_t, 12> s;
    field(specials - gs, s);
    const bool geometry = (s[3] & 0x20) != 0;
    if (s[0] != 0x25b || s[2] != 0x2d5 || (geometry && s[8] != 0x29b))
        throw std::runtime_error("invalid_agc_prim_register");
    // The user VGPR pair is supplied by the shader and may vary by stage.
    const std::array<uint32_t, 4> context{s[2], s[3], 0x29b, geometry ? s[9] : (args.r8 == 2 ? 1u : 2u)};
    const std::array<uint32_t, 6> primitive{s[0], s[1], s[10], s[11], 0x242, uint32_t(args.r8)};
    std::array<uint8_t, sizeof(context)> prior{};
    std::array<uint8_t, sizeof(primitive)> target{};
    auto output = [&](uint64_t address, auto& bytes) {
        return address && address % 4 == 0 && address <= UINT64_MAX - bytes.size() &&
               (address + bytes.size() <= gs || address >= gs + image.size()) &&
               memory.read(address, bytes) == cpu::CopyResult::ok;
    };
    if (!output(cx, prior) || !output(uc, target) ||
        (cx < uc + target.size() && uc < cx + prior.size()))
        throw std::runtime_error("invalid_agc_prim_output");
    if (memory.write(cx, std::bit_cast<decltype(prior)>(context)) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_prim_unwritable");
    try {
        if (memory.write(uc, std::bit_cast<decltype(target)>(primitive)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_unwritable");
    } catch (...) {
        if (memory.write(cx, prior) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_rollback_failed");
        throw;
    }
    return 0;
}
}
