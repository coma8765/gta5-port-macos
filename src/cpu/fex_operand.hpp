#pragma once

#include "fex_vex.hpp"
#include <cstdint>
#include <span>

namespace ps5::cpu {
// An address recipe only. Resolve and check the full access on every
// execution. Registers follow x86 encoding order and width is in bytes.
struct FexOperand {
    unsigned length{}, reg{}, width{};
    bool store{}, lea{}, wide{}, extended{}, arithmetic{}, compare{};
    uint8_t opcode{}, vex{};
    bool unaligned{}, word_move{};
    uint16_t inputs{};
    static constexpr uint8_t none = 16;
    uint8_t base{none}, index{none}, shift{};
    bool relative{};
    int32_t displacement{};

    // The block compiler can use legacy MOVSS/MOVSD only after
    // checking the VEX destination already has a zero upper half.
    bool legacy_scalar_load() const {
        return vex && opcode == 0x10 && !store && (width == 4 || width == 8);
    }

    uint64_t address(const uint64_t* gpr, uint64_t pc) const {
        // Long-mode effective addresses wrap modulo 2^64. A 32-bit LEA
        // truncates only when the result is written to the destination.
        uint64_t result = static_cast<uint64_t>(displacement);
        if (relative) result += pc + length;
        if (base != none) result += gpr[base];
        if (index != none) result += gpr[index] << shift;
        return result;
    }
};

inline FexOperand decode_address(std::span<const uint8_t> bytes, unsigned i, unsigned rex, FexOperand op) {
    if (i >= bytes.size()) return {};
    const unsigned modrm = bytes[i++];
    const unsigned mod = modrm >> 6;
    if (mod == 3) return {};

    op.reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
    if (op.arithmetic || op.word_move || (op.store && !op.vex)) op.inputs |= 1u << op.reg;

    unsigned base = modrm & 7;
    const bool sib = base == 4;
    if (sib) {
        if (i == bytes.size()) return {};
        const unsigned value = bytes[i++];
        base = value & 7;
        const unsigned index = ((value >> 3) & 7) | ((rex & 2) << 2);
        if (index != 4) { // REX.X makes index 12 a real register.
            op.index = index;
            op.shift = value >> 6;
            op.inputs |= 1u << index;
        }
    }
    // The mod=00 base=101 escape ignores REX.B in both forms. SIB
    // selects no base, while plain ModRM selects the following RIP.
    const bool escape = mod == 0 && base == 5;
    if (escape) op.relative = !sib;
    else {
        op.base = base | ((rex & 1) << 3);
        op.inputs |= 1u << op.base;
    }
    if (mod == 1) {
        if (i == bytes.size()) return {};
        op.displacement = static_cast<int8_t>(bytes[i++]);
    } else if (mod == 2 || escape) {
        if (bytes.size() < i + 4) return {};
        uint32_t disp = 0;
        for (unsigned j = 0; j < 4; ++j) disp |= uint32_t(bytes[i++]) << (8 * j);
        op.displacement = static_cast<int32_t>(disp);
    }
    op.length = i;
    return op;
}

// C6/C7 /0 memory only. The checked fallback uses the same address
// recipe to reject a split store before Unicorn commits its prefix.
inline FexOperand decode_store_imm(std::span<const uint8_t> s) {
    if (s.empty()) return {};
    const bool half=s[0]==0x66;
    unsigned i=half;
    if (i==s.size()) return {};
    const unsigned rex=(s[i]&0xf0)==0x40 ? s[i++] : 0;
    if (i==s.size() || (half && (rex&8))) return {};
    const auto op=s[i++];
    if (op!=0xc7 && (op!=0xc6 || half)) return {};
    // Decode only the address inputs. ModRM.reg is the /0 extension,
    // never a source register, even when the base aliases RAX.
    auto m=decode_address(s,i,rex,{});
    if (!m.length || (m.reg&7)) return {};
    const unsigned size=op==0xc6?0:half?1:rex&8?3:2;
    const unsigned n=size==3?4:1u<<size;
    if (s.size()-m.length<n) return {};
    m.length+=n; // The RIP base follows the immediate.
    m.width=1u<<size;
    m.opcode=op;
    m.store=true;
    m.unaligned=true;
    return m;
}

// Reject unsupported prefixes, register-only forms and truncated operands
// with length zero. The caller supplies only validated executable bytes.
inline FexOperand decode_operand(std::span<const uint8_t> bytes) {
    if (bytes.size() < 2) return {};
    unsigned i = 0, rex = 0;
    const bool vex = bytes[0] == 0xc4 || bytes[0] == 0xc5;
    if (vex) {
        i = bytes[0] == 0xc4 ? 3 : 2;
        if (i == 3 && (bytes[1] & 31) != 1) return {};
        rex = (~bytes[1] >> 5) & (i == 3 ? 7 : 4);
    } else {
        if (bytes[0] == 0x66) ++i;
        if ((bytes[i] & 0xf0) == 0x40) rex = bytes[i++];
    }
    if (bytes.size() < i + 2) return {};
    FexOperand op;
    op.wide = rex & 8;
    op.width = op.wide ? 8 : 4;
    op.opcode = bytes[i++];
    if (bytes[0] == 0x66) {
        if (op.wide || (op.opcode != 0x8b && op.opcode != 0x89)) return {};
        op.word_move = true;
        op.width = 2;
    }
    if (vex) {
        // C5 carries R in bit 7, while its implied W is zero.
        op.vex = bytes[i - 2] & (i == 3 ? 0x7f : 0xff);
        const auto move = vex_move(op.opcode, op.vex, false, 0, (bytes[i] & 0xc7) == 5);
        if (!move.width) return {};
        op.width = move.width;
        op.store = move.store;
        op.unaligned = move.unaligned;
    } else switch (op.opcode) {
    case 0x89: op.store = true; break;
    case 0x8d: op.lea = true; break;
    case 0x8b: break;
    case 0x63:
        if (!op.wide) return {};
        op.width = 4;
        break;
    case 0x0f:
        if (bytes.size() < i + 2) return {};
        op.extended = true;
        op.opcode = bytes[i++];
        if (op.opcode != 0xb6 && op.opcode != 0xb7 &&
            op.opcode != 0xbe && op.opcode != 0xbf) return {};
        op.width = 1 + (op.opcode & 1);
        break;
    case 0x39: case 0x3b: case 0x85:
        op.compare = true;
        [[fallthrough]];
    case 0x03: case 0x0b: case 0x23: case 0x2b: case 0x33:
        op.arithmetic = true;
        break;
    default: return {};
    }
    return decode_address(bytes, i, rex, op);
}
}
