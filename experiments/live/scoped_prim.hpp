#pragma once

#include "scoped_append.hpp"
#include "runtime/agc_prim.hpp"

#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 2> scoped_prim_nids{prim_nid, "Y3ymLfZ1384"};

namespace scoped_prim_detail {
// AnyPS5 7251c7a8 libSceAgc/Shader/src/{PrimState,ShaderUtils}.cpp,
// Shader/include/ShaderConstants.hpp. Update consults this mapping only
// when the CX output exists and neither GS nor HS owns the topology.
inline uint32_t gs_output(uint32_t type) {
    switch (type) {
    case 1: return 0;
    case 2: case 3: case 10: case 11: case 18: return 1;
    case 0: case 4: case 5: case 6: case 9: case 12: case 13:
    case 19: case 20: case 21: return 2;
    case 7: return 3;
    case 17: return 4;
    default: throw std::runtime_error("invalid_agc_primitive_type");
    }
}

inline uint64_t create(cpu::Engine& engine, cpu::Registers args) {
    if (!args.rdi && !args.rsi) return 0;
    args.r8 = uint32_t(args.r8);
    // Scoped recording covers the existing relocated GS-only line/triangle
    // profile with both outputs. No hull linkage or driver shader preparation.
    if (!args.rdi || !args.rsi || args.rdx || (args.r8 != 2 && args.r8 != 4))
        throw std::runtime_error("unsupported_agc_prim_state");
    const auto gs = args.rcx;
    constexpr auto size = services::Shader::header_bytes;
    std::array<uint8_t, 8> pointer{};
    if (!gs || gs % 8 || gs > UINT64_MAX - size ||
        engine.memory().read(gs + 40, pointer) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_prim_shader");
    const auto specials = std::bit_cast<uint64_t>(pointer);
    std::array<uint8_t, 4> stages{};
    if (specials < gs + 96 || specials > gs + size - 48 || specials % 4 ||
        engine.memory().read(specials + 12, stages) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_prim_shader");
    if (std::bit_cast<uint32_t>(stages) & 4)
        throw std::runtime_error("unsupported_agc_prim_state");
    return agc_prim(engine, args);
}

inline uint64_t update(cpu::Engine& engine, const cpu::Registers& args) {
    const auto cx = args.rdi, uc = args.rsi;
    const auto type = uint32_t(args.rdx);
    auto& memory = engine.memory();
    std::array<uint8_t, 16> context{};
    std::array<uint8_t, 4> prior{};
    uint32_t output = 0;
    bool change_cx = false;
    if (cx) {
        if (cx % 4 || cx > UINT64_MAX - 16 || memory.read(cx, context) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_agc_prim_output");
        const auto words = std::bit_cast<std::array<uint32_t, 4>>(context);
        change_cx = !(words[1] & 0x24);
        if (change_cx) output = (words[3] & ~7u) | gs_output(type);
    }
    // The update ABI accesses only the third UC value. Reject overlapping
    // outputs and complete the second read before publishing either patch.
    if (uc && (uc % 4 || uc > UINT64_MAX - 24 ||
               (cx && cx < uc + 24 && uc < cx + 16) ||
               memory.read(uc + 20, prior) != cpu::CopyResult::ok))
        throw std::runtime_error("invalid_agc_prim_output");
    auto write = [&](uint64_t at, uint32_t value) {
        if (memory.write(at, std::bit_cast<std::array<uint8_t, 4>>(value)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_unwritable");
    };
    if (change_cx) write(cx + 12, output);
    try {
        if (uc) write(uc + 20, (std::bit_cast<uint32_t>(prior) & ~0x1fu) | type);
    } catch (...) {
        if (change_cx && memory.write(cx + 12, std::span(context).last(4)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_rollback_failed");
        throw;
    }
    return 0;
}
}

inline uint64_t scoped_prim(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r,
                            ScopedStackBounds) {
    if (nid == scoped_prim_nids[0]) return scoped_prim_detail::create(engine, r);
    if (nid == scoped_prim_nids[1]) return scoped_prim_detail::update(engine, r);
    throw std::runtime_error("unsupported_scoped_prim_nid");
}
}
