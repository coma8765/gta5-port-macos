#pragma once

#include "arm_cache.hpp"
#include "bmi.hpp"
#include "x87_step.hpp"

#include <array>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>

namespace ps5::cpu {
// Unicorn 2.1.4 executes two-byte VEX VDIVSS and VADDSS as SSE, ignoring
// VEX.vvvv. Correct the register form here. The memory form of VADDSS
// uses vector_step for checked addressing, operand reads and writeback.
inline bool correct_scalar(uc_engine* uc, uint64_t pc, const std::array<uint8_t, 4>& op,
                           bool accelerated, bool scoped_vdivss, const char*& reason) {
    const int dst = ((op[3] >> 3) & 7) | ((~op[1] & 128) >> 4);
    const int lhs = (~op[1] & 120) >> 3;
    const int rhs = op[3] & 7;
    // VADDSS must clear YMMH even when the two-operand arithmetic happens
    // to agree with SSE. Keep the original VDIVSS delegation unchanged.
    const bool checked_divide = scoped_vdivss && op[2] == 0x5e;
    if (!checked_divide && op[2] == 0x5e && dst == lhs) return true;

    // Only masked, nearest-even arithmetic with gradual underflow
    // is qualified. Preserve source lanes 1..3 and clear YMMH.
    uint32_t mxcsr{};
    alignas(uint64_t) std::array<float, 8> result{};
    alignas(uint64_t) std::array<float, 4> second{};
    const int inputs[]{UC_X86_REG_MXCSR, UC_X86_REG_XMM0 + lhs, UC_X86_REG_XMM0 + rhs};
    void* sources[]{&mxcsr, result.data(), second.data()};
    const bool direct = try_read_scalar_regs(accelerated, uc, mxcsr, lhs, result.data(), rhs, second.data());
    if (!direct && uc_reg_read_batch(uc, inputs, sources, lhs == rhs ? 2 : 3) != UC_ERR_OK) return false;
    const bool scoped_add = scoped_vdivss && op[2] == 0x58 && (mxcsr & 0x8040u);
    if (checked_divide || scoped_add) {
        if ((mxcsr & ~0x807fu) != 0x1f80) {
            if (scoped_add) reason = "unsupported_scoped_ss_mxcsr";
            return false;
        }
    } else if ((mxcsr & ~63u) != 0x1f80 || std::fegetround() != FE_TONEAREST) return false;
    const auto original = mxcsr;
    const float a = result[0], b = lhs == rhs ? a : second[0];
    if (checked_divide) {
        result[0] = std::bit_cast<float>(detail::scoped_divide_bits(
            std::bit_cast<uint32_t>(a), std::bit_cast<uint32_t>(b), mxcsr));
    } else if (op[2] == 0x58) {
        auto left = std::bit_cast<uint32_t>(a), right = std::bit_cast<uint32_t>(b);
        const bool modes = prepare_scoped_fp(scoped_add, mxcsr, left, right);
        auto ordinary = [](uint32_t x) {
            x &= 0x7fffffffu;
            return !x || (x >= 0x00800000u && x < 0x7f800000u);
        };
        if (modes || !ordinary(left) || !ordinary(right)) {
            // 1*a + b is exactly one rounded addition. Preserve the first
            // NaN payload without asking the host to quiet signaling NaNs.
            uint32_t sum = 0x3f800000;
            if (!fma213_nonfinite(sum, left, right, mxcsr, 0u, 0u) &&
                !fused_scalar(sum, left, right, mxcsr)) return false;
            if (modes) finish_scoped_fp(sum, mxcsr, original);
            result[0] = std::bit_cast<float>(sum);
        } else {
            result[0] = a + b;
            if (std::isinf(result[0])) mxcsr |= 0x28; // overflow and precision
            else if (!reuse_mxcsr || !accelerated || !(mxcsr & 0x20)) {
                const bool first = std::abs(a) >= std::abs(b);
                if (double(result[0]) - (first ? a : b) != (first ? b : a)) mxcsr |= 0x20;
            }
        }
    } else {
        if ((!std::isnormal(a) && a != 0) || !std::isnormal(b)) return false;
        result[0] = a / b;
        if (a != 0 && !std::isnormal(result[0])) return false;
        if ((!reuse_mxcsr || !accelerated || !(mxcsr & 0x20)) && double(result[0]) * b != a) mxcsr |= 0x20;
    }
    auto next = pc + op.size();
    // Precision is sticky. Omit the MXCSR write if no flag changed.
    // Skip the original SSE decode via the same TB exit as a public RIP write.
#ifdef UC_X86_VEX_HOOK_COMMIT
    if (direct && uc_x86_commit_vex_hook(uc, pc, next, dst, result.data(), mxcsr, mxcsr != original))
        return true;
#elif defined(UC_X86_SCALAR_REGS)
    if (direct && uc_x86_write_scalar_regs(uc, dst, result.data(), mxcsr, mxcsr != original))
        return uc_reg_write(uc, UC_X86_REG_RIP, &next) == UC_ERR_OK;
#endif
    return (mxcsr == original || uc_reg_write(uc, UC_X86_REG_MXCSR, &mxcsr) == UC_ERR_OK) &&
           uc_reg_write(uc, UC_X86_REG_YMM0 + dst, result.data()) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RIP, &next) == UC_ERR_OK;
}

// Reuse only bytes checked during this hook. Longer operands still require
// a full checked fetch, including any page crossing.
template<class Memory>
struct VexMemory {
    Memory& memory;
    uint64_t pc;
    std::array<uint8_t, 4> prefix;

    CopyResult fetch(uint64_t address, std::span<uint8_t> bytes) {
        if (address != pc || bytes.size() > prefix.size()) return memory.fetch(address, bytes);
        std::copy_n(prefix.begin(), bytes.size(), bytes.begin());
        return CopyResult::ok;
    }
    CopyResult read(uint64_t address, std::span<uint8_t> bytes) { return memory.read(address, bytes); }
    CopyResult probe_write(uint64_t address, size_t size) const { return memory.probe_write(address, size); }
    bool publish_masked_store(uint64_t address, size_t length, unsigned stride, auto enabled) const
        requires requires { memory.publish_masked_store(address, length, stride, enabled); } {
        return memory.publish_masked_store(address, length, stride, enabled);
    }
    CopyResult write(uint64_t address, std::span<const uint8_t> bytes) { return memory.write(address, bytes); }
};

// SSE4a immediate bit fields use F2 (INSERTQ) or 66 (EXTRQ) before
// [REX] 0F 78. Defer a possible split opcode to a checked full fetch.
inline bool possible_insertq(const uint8_t* op, size_t size, size_t available) {
    if ((size != 6 && size != 7) || (op[0] != 0xf2 && op[0] != 0x66)) return false;
    if (available < 4) return true;
    const auto rex = size - 6;
    return (!rex || (op[1] & 0xf0) == 0x40) && op[1 + rex] == 0x0f &&
           op[2 + rex] == 0x78 && (available < 4 + rex || op[3 + rex] >= 0xc0);
}

// Unicorn may decode VEX instructions as legacy SSE and silently ignore
// operands or upper-lane clearing. Intercept the same qualified encodings
// as the invalid-instruction fallback when the backend already decoded one.
inline VectorStep correct_vex(uc_engine* uc, auto& memory, uint64_t pc, uint32_t size,
                              bool accelerated=false, bool scoped_vdivss=false) {
    constexpr VectorStep delegate{0, {}, nullptr};
    std::array<uint8_t, 4> op{};
    if (memory.fetch(pc, std::span(op).first(std::min<size_t>(size, op.size()))) != CopyResult::ok) return {};
    // Unicorn 2.1.4 uses ModRM.reg for both INSERTQ inputs and for the
    // EXTRQ /0 destination. Correct defined fields without changing CPUID.
    if (possible_insertq(op.data(), size, op.size())) {
        std::array<uint8_t, 7> bytes;
        if (memory.fetch(pc, std::span(bytes).first(size)) != CopyResult::ok) return {};
        if (!possible_insertq(bytes.data(), size, size)) return delegate;
        const auto rex = size == 7 ? bytes[1] : 0;
        const auto modrm = bytes[size - 3];
        const auto start = bytes[size - 1] & 63;
        auto length = bytes[size - 2] & 63;
        if (!length) length = 64;
        if (start + length > 64) return delegate;
        const bool extract = bytes[0] == 0x66;
        if (extract && (modrm & 0x38)) return delegate;
        const int rm = UC_X86_REG_XMM0 + (modrm & 7) + ((rex & 1) << 3);
        const int dst = extract ? rm : UC_X86_REG_XMM0 + ((modrm >> 3) & 7) + ((rex & 4) << 1);
        uint64_t result[2];
        if (uc_reg_read(uc, dst, result) != UC_ERR_OK) return {};
        const auto field = UINT64_MAX >> (64 - length);
        if (extract) {
            result[0] = (result[0] >> start) & field;
        } else {
            uint64_t input[2];
            if (uc_reg_read(uc, rm, input) != UC_ERR_OK) return {};
            const auto mask = field << start;
            result[0] = (result[0] & ~mask) | ((input[0] << start) & mask);
        }
        if (uc_reg_write(uc, dst, result) != UC_ERR_OK) return {};
        return {pc + size};
    }
    if (possible_cache(op.data(), std::min<size_t>(size, op.size()))) {
        auto step = cache_step(uc, memory, pc, size);
        if (step.next || step.detail) return step;
    }
    if (x87::candidate(op.data(), std::min<size_t>(size, op.size()))) {
        auto step = x87::checked_step(uc, memory, pc, size);
        if (step.next || step.detail) return step;
    }
    if ((op[0] == 0x66 || op[0] == 0xf3) && (size == 5 || size == 6)) return bmi_step(uc, memory, pc, size);
    if (op[0] != 0xc5 && op[0] != 0xc4) return delegate;
    if (size == 4 && op[0] == 0xc5 && (op[1] & 7) == 2 && op[3] >= 0xc0 &&
        (op[2] == 0x5e || op[2] == 0x58)) {
        const char* reason = op[2] == 0x58 ? "unsupported_vaddss" : "unsupported_vdivss";
        if (!correct_scalar(uc, pc, op, accelerated, scoped_vdivss, reason))
            return {0, {}, reason};
        return delegate;
    }
    if (op[0] == 0xc4 && (op[3] == 0xf7 ||
        ((op[1] & 31) == 2 && (op[3] == 0xf5 || op[3] == 0xf3))))
        return bmi_step(uc, memory, pc, size);
    if (size < op.size()) return vector_step(uc, memory, pc, size, accelerated, scoped_vdivss);
    // Two-byte VEX register VXORPS, VXORPD and VPXOR with identical
    // sources clear all 256 bits for either vector length.
    if (size == 4 && op[0] == 0xc5 && op[3] >= 0xc0 &&
        ((op[2] == 0x57 && (op[1] & 3) <= 1) || (op[2] == 0xef && (op[1] & 3) == 1)) &&
        ((~op[1] & 120) >> 3) == (op[3] & 7)) {
        const int dst = ((op[3] >> 3) & 7) | ((~op[1] & 128) >> 4);
        constexpr std::array<uint64_t, 4> zero{};
#ifdef UC_X86_VEX_HOOK_COMMIT
        if (accelerated && direct_scalar_regs() &&
            uc_x86_commit_vex_hook(uc, pc, pc + 4, dst, zero.data(), 0, false)) return delegate;
#endif
        if (uc_reg_write(uc, UC_X86_REG_YMM0 + dst, zero.data()) != UC_ERR_OK) return {};
        return {pc + 4};
    }
    VexMemory checked{memory, pc, op};
    auto step = vector_step(uc, checked, pc, size, accelerated, scoped_vdivss);
#ifdef UC_X86_VEX_HOOK_COMMIT
    // vector_step already committed the result. Suppress the caller's RIP
    // write only when the hook also requested a translation-block exit.
    if (step.next && step.next == pc + size && accelerated && direct_scalar_regs() &&
        uc_x86_commit_vex_hook(uc, pc, step.next, 0, nullptr, 0, false)) return delegate;
#endif
    return step;
}
}
