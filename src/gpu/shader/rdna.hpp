#pragma once
#include "gpu/commands.hpp"

#include <bitset>
#include <string>

namespace ps5::gpu {
// RDNA 2 ISA, MUBUF/SOPP/VOP1/VOP2. Single workgroup with the initial
// local X ID in v0. The host binds disjoint, packed dwords at slots 0/1.
// No EXEC changes, branches, cross-lane communication or partial records.
inline constexpr std::size_t max_rdna_words = 256;

enum class RdnaOp { load, wait, move, bit_and, bit_or, bit_xor, store, end };
struct RdnaInstruction {
    std::size_t offset; // instruction start in guest words
    RdnaOp op;
    Word reg{}; // data VGPR for memory, destination for arithmetic
    Word rhs{}; // VOP2 VSRC1
    std::optional<Word> literal{};
    Word lhs{}; // VOP2 SRC0 VGPR when literal is absent
};

class RdnaProgram {
    std::vector<RdnaInstruction> ops;
    RdnaProgram() = default;
    friend RdnaProgram decode_rdna(std::span<const Word>);
public:
    std::span<const RdnaInstruction> instructions() const { return ops; }
};

inline RdnaProgram decode_rdna(std::span<const Word> code) try {
    if (code.size() > max_rdna_words) throw Error{"rdna_word_limit", max_rdna_words};
    RdnaProgram program;
    std::bitset<256> ready;
    ready.set(0);
    enum class State { initial, pending, ready, stored, done };
    auto state = State::initial;
    std::size_t cursor = 0;
    while (cursor < code.size()) {
        const auto pc = cursor;
        const Word w = code[cursor++];
        auto extension = [&] {
            if (cursor == code.size()) throw Error{"truncated_shader", pc};
            return code[cursor++];
        };
        auto read = [&](Word reg) {
            if (!ready.test(reg)) throw Error{"uninitialized_vgpr", pc};
        };
        auto write = [&](Word reg) {
            if (!reg) throw Error{"rdna_index_write", pc};
            ready.set(reg);
        };

        if (state == State::done) {
            // Zero fill, S_NOP 0 and S_CODE_END are allowed after S_ENDPGM.
            if (w != 0 && w != 0xbf800000 && w != 0xbf9f0000)
                throw Error{"rdna_trailing_code", pc};
        } else if (state == State::initial || w == 0xe0702000) {
            // Require IDXEN only, zero instruction offset and no modifiers.
            const bool load = state == State::initial;
            if ((load && w != 0xe0302000) || (!load && state != State::ready))
                throw Error{"rdna_buffer_order", pc};
            const Word fields = extension();
            // SOFFSET inline zero, SRSRC s[0:3] or s[4:7], VADDR v0.
            if ((fields & 0xffff00ff) != (load ? 0x80000000 : 0x80010000))
                throw Error{"unsupported_rdna_binding", pc};
            const Word data = (fields >> 8) & 255;
            if (load) {
                if (!data) throw Error{"rdna_index_write", pc};
                state = State::pending;
            } else {
                read(data);
                state = State::stored;
            }
            program.ops.push_back({pc, load ? RdnaOp::load : RdnaOp::store, data});
        } else if (state == State::pending) {
            // VMCNT(0) or all counters zero. No work may intervene.
            if (w != 0xbf8c3f70 && w != 0xbf8c0000) throw Error{"missing_rdna_wait", pc};
            write(program.ops.back().reg);
            program.ops.push_back({pc, RdnaOp::wait});
            state = State::ready;
        } else if (state == State::stored) {
            if (w != 0xbf810000) throw Error{"missing_rdna_end", pc};
            program.ops.push_back({pc, RdnaOp::end});
            state = State::done;
        } else {
            const Word dst = (w >> 17) & 255;
            if ((w & 0xfe01ffff) == 0x7e0002ff) {
                const Word value = extension();
                write(dst);
                program.ops.push_back({pc, RdnaOp::move, dst, 0, value});
                continue;
            }

            RdnaOp op;
            switch (w >> 25) {
            case 27: op = RdnaOp::bit_and; break;
            case 28: op = RdnaOp::bit_or; break;
            case 29: op = RdnaOp::bit_xor; break;
            default: throw Error{"unsupported_rdna_opcode", pc};
            }
            const Word src = w & 511;
            RdnaInstruction inst{pc, op, dst, (w >> 9) & 255};
            if (src == 255) inst.literal = extension();
            else if (src >= 256) {
                inst.lhs = src - 256;
                read(inst.lhs);
            } else throw Error{"unsupported_rdna_operand", pc};
            read(inst.rhs);
            write(dst);
            program.ops.push_back(inst);
        }
    }
    if (state != State::done) throw Error{"truncated_shader", cursor};
    return program;
} catch (Error& e) {
    e.at_word("compute", code);
    throw;
}

inline std::string emit_rdna(const RdnaProgram& program) {
    std::string source = R"(#include <metal_stdlib>
using namespace metal;
kernel void rdna_main(const device uint* src [[buffer(0)]],
                      device uint* dst [[buffer(1)]],
                      uint v0 [[thread_position_in_grid]]) {
)";
    std::bitset<256> declared;
    auto reg = [](Word r) { return "v" + std::to_string(r); };
    // At most one short assignment per guest instruction. Load dependencies
    // are ordinary data dependencies in MSL, so the validated wait emits no code.
    for (const auto& inst : program.instructions()) {
        if (inst.op == RdnaOp::wait || inst.op == RdnaOp::end) continue;
        if (inst.op == RdnaOp::store) {
            source += "    dst[v0] = " + reg(inst.reg) + ";\n";
            continue;
        }
        source += declared.test(inst.reg) ? "    " : "    uint ";
        declared.set(inst.reg);
        source += reg(inst.reg) + " = ";
        if (inst.op == RdnaOp::load) source += "src[v0]";
        else {
            source += inst.literal ? std::to_string(*inst.literal) + "u" : reg(inst.lhs);
            if (inst.op != RdnaOp::move) {
                source += inst.op == RdnaOp::bit_and ? " & " :
                          inst.op == RdnaOp::bit_or ? " | " : " ^ ";
                source += reg(inst.rhs);
            }
        }
        source += ";\n";
    }
    return source + "}\n";
}
}
