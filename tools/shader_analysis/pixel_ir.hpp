#pragma once

#include "pixel_draws.hpp"
#include "ControlFlow/ControlFlowGraph.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"

namespace pixel_draws {

// Only accept explicit writes following a complete PS bind in this draw.
// The reduced register file alone can include controls from an earlier draw.
inline ShaderRecompiler::ShaderPixelInputInfo interpolation(const Draw& draw) {
    const auto& event = draw.event;
    const auto control = event.get(0xa1b6);
    if (!control || (*control & ~0x8000u) > 32) return {};
    ShaderRecompiler::ShaderPixelInputInfo info{};
    info.inputNum = *control & 0x3fu;
    bool countWritten = false;
    std::array<bool,32> written{};
    auto packet = std::ranges::lower_bound(draw.packets, event.offset, {}, &Packet::offset);
    while (packet != draw.packets.begin()) {
        const auto& p = *--packet;
        const auto w = p.payload;
        if (p.opcode == 0x76) {
            if (p.first_register > 0x2c09 || p.first_register + w.size()-1 <= 0x2c08) continue;
            if (!countWritten || p.first_register != 0x2c08 || w.size() < 3 ||
                w[1] != event.get(0x2c08) || w[2] != event.get(0x2c09)) return {};
            return info;
        }
        if (p.opcode != 0x69) return {};
        for (size_t i = 1; i < w.size(); ++i) {
            const auto reg = 0xa000 + w[0] + i-1;
            if (reg == 0xa1b6) {
                if (countWritten || w[i] != *control) return {};
                countWritten = true;
            } else if (reg >= 0xa191 && reg < 0xa191 + info.inputNum) {
                const auto input = reg - 0xa191;
                if (written[input] || w[i] != event.get(reg)) return {};
                written[input] = true;
                // Plain parameter slot, FP16_INTERP_MODE and ATTR{0,1}_VALID.
                // Leave default, flat, passthrough and unknown modes unproven.
                if (!(w[i] & ~0x0308001fu)) info.interpolatorSettings[input] = w[i];
            }
        }
    }
    return {};
}

// The frontend reports the input but omits the PC. Match its exact error
// in CFG translation order without preempting an earlier unrelated failure.
inline const ShaderRecompiler::RdnaInstruction* interpolation_site(
        const ShaderRecompiler::RdnaProgram& program, const ShaderRecompiler::ControlFlowGraph& cfg,
        std::string_view error) {
    using ShaderRecompiler::RdnaOpcode;
    if (!error.ends_with("without FP16_INTERP_MODE")) return nullptr;
    for (const auto& block : cfg.blocks) {
        for (auto n = block.instructionBegin; n < block.instructionEnd; ++n) {
            const auto& i = program.instructions[n];
            if (i.op != RdnaOpcode::VInterpP1llF16 && i.op != RdnaOpcode::VInterpP1lvF16 &&
                i.op != RdnaOpcode::VInterpP2F16) continue;
            if (error == "pixel input " + std::to_string(i.source1.value) +
                         " is read with 16-bit interpolation without FP16_INTERP_MODE") return &i;
        }
    }
    return nullptr;
}
}
