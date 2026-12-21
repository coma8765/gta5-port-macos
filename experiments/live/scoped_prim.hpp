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

// SceShaders.hpp: Shader::specials is a relocated pointer. Its target
// can live separately from the 96-byte Shader object.
struct Stage {
    uint64_t header{}, specials{};
    std::array<uint32_t, 12> regs{};
};

inline Stage read_stage(cpu::GuestMemory& memory, uint64_t at, uint8_t type) {
    static_assert(std::endian::native == std::endian::little);
    std::array<uint8_t, 96> header{};
    if (!at || at % 8 || at > UINT64_MAX - header.size() ||
        memory.read(at, header) != cpu::CopyResult::ok || header[90] != type)
        throw std::runtime_error("invalid_agc_prim_shader");
    Stage stage{};
    stage.header = at;
    std::memcpy(&stage.specials, header.data() + 40, sizeof(stage.specials));
    std::array<uint8_t, 48> bytes{};
    if (!stage.specials || stage.specials % 4 || stage.specials > UINT64_MAX - bytes.size() ||
        memory.read(stage.specials, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_agc_prim_shader");
    stage.regs = std::bit_cast<decltype(stage.regs)>(bytes);
    return stage;
}

inline uint64_t create(cpu::Engine& engine, const cpu::Registers& args) {
    const auto cx = args.rdi, uc = args.rsi;
    if (!cx && !uc) return 0;
    auto& memory = engine.memory();
    const auto gs = read_stage(memory, args.rcx, 2);
    const auto hs = args.rdx ? read_stage(memory, args.rdx, 3) : Stage{};
    const auto type = uint32_t(args.r8);
    const auto fallback = gs_output(type);
    if (gs.regs[2] != 0x2d5 || (hs.header && hs.regs[2] != 0x2d5) || gs.regs[0] != 0x25b)
        throw std::runtime_error("invalid_agc_prim_register");

    // Hardware GS owns the output primitive first. Otherwise an attached
    // hull shader supplies it, independently of the HS enable bit. Patch/HS
    // agreement only controls the upstream host shader preparation hook.
    const auto stages = gs.regs[3] | hs.regs[3];
    const auto& topology = (stages & 0x20) ? gs : hs;
    if (topology.header && topology.regs[8] != 0x29b)
        throw std::runtime_error("invalid_agc_prim_register");
    const auto& user = hs.header ? hs.regs : gs.regs;
    const std::array<uint32_t, 4> context{0x2d5, stages, 0x29b, topology.header ? topology.regs[9] : fallback};
    const std::array<uint32_t, 6> primitive{0x25b, gs.regs[1], user[10], user[11], 0x242, type};

    // Preserve scoped output isolation. GuestMemory checks a whole write
    // before copying, so only the first output can require rollback.
    std::array<uint8_t, sizeof(context)> prior{};
    std::array<uint8_t, sizeof(primitive)> target{};
    auto output = [&](uint64_t address, auto& bytes) {
        if (!address) return true;
        if (address % 4 || address > UINT64_MAX - bytes.size()) return false;
        auto aliases = [&](const Stage& stage) {
            return (address < stage.header + 96 && stage.header < address + bytes.size()) ||
                   (address < stage.specials + sizeof(stage.regs) && stage.specials < address + bytes.size());
        };
        return !aliases(gs) && (!hs.header || !aliases(hs)) &&
               memory.read(address, bytes) == cpu::CopyResult::ok;
    };
    if (!output(cx, prior) || !output(uc, target) ||
        (cx && uc && cx < uc + target.size() && uc < cx + prior.size()))
        throw std::runtime_error("invalid_agc_prim_output");
    if (cx && memory.write(cx, std::bit_cast<decltype(prior)>(context)) != cpu::CopyResult::ok)
        throw std::runtime_error("agc_prim_unwritable");
    try {
        if (uc && memory.write(uc, std::bit_cast<decltype(target)>(primitive)) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_unwritable");
    } catch (...) {
        if (cx && memory.write(cx, prior) != cpu::CopyResult::ok)
            throw std::runtime_error("agc_prim_rollback_failed");
        throw;
    }
    return 0;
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
