#pragma once

#include "scoped_append.hpp"
#include "scoped_dma.hpp"
#include "scoped_patch.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
inline constexpr std::array<std::string_view, 15> scoped_flow_nids{
    "xSAR0LTcRKM", // DcbJump
    "w1KFAHVqpaU", // CbBranch
    "7toV+elXqNM", // CbCondWrite
    "BIPexNBSGog", // DcbCondExec
    "zfcxg-ewMK8", // DcbRewind
    "qyM2bxYFPAk", // AcbCondExec
    "e1DFTg+Sd8U", // AcbJump
    "DwICrVxerkY", // AcbRewind
    "3ZWa3AoyWZQ", // AsyncCondExecPatchSetCommandAddress
    "k-JpyR2dYAM", // AsyncCondExecPatchSetEnd
    "eWaWyFegzgQ", // AsyncRewindPatchSetRewindState
    "GXBlM-ekzrI", // BranchPatchSetCompareAddress
    "YWTKOju587o", // CondExecPatchSetCommandAddress
    "ORWsxIbk4TE", // CondExecPatchSetEnd
    "ziVA3whp3p4", // RewindPatchSetRewindState
};

namespace scoped_detail {
// AnyPS5 7251c7a8 libSceAgc/Patch/src/CondExec.cpp checks the opcode
// and the complete five-word destination. Errors are returned to the caller.
inline uint32_t patch_cond_exec(cpu::Engine& engine, const cpu::Registers& r, bool end) {
    constexpr uint32_t invalid = 0x8a6c000c;
    std::array<uint8_t, 20> bytes{};
    const auto cmd = r.rdi;
    if (!cmd || cmd % 4 || cmd > UINT64_MAX - bytes.size() ||
        !engine.gpu_readable(cmd, bytes.size()) || !engine.gpu_writable(cmd, bytes.size()) ||
        engine.memory().read(cmd, bytes) != cpu::CopyResult::ok)
        return invalid;
    const auto words = std::bit_cast<std::array<uint32_t, 5>>(bytes);
    if (((words[0] >> 8) & 0xff) != 0x22) return invalid;
    auto store = [&](uint64_t address, const auto& value) {
        const auto data = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        return engine.memory().write(address, data) == cpu::CopyResult::ok ? 0u : invalid;
    };
    if (end) {
        const auto delta = uint32_t(r.rsi - cmd);
        return store(cmd + 16, (words[4] & ~0x3fffu) | (((delta >> 2) - 5u) & 0x3fffu));
    }
    return store(cmd + 4, std::array<uint32_t, 2>{
        (words[1] & 3u) | (uint32_t(r.rsi) & ~3u), uint32_t(r.rsi >> 32)});
}
}

// Command/src/Control.cpp WriteJump. The direct and callback paths
// snapshot identical packet words before running any guest allocator.
inline std::array<uint32_t, 4> scoped_jump_words(const cpu::Registers& r, bool compute) {
    const auto target = compute ? r.rdx : r.rcx;
    const auto policy = uint32_t(compute ? r.rsi : r.rdx) & 3u;
    const auto size = uint32_t(compute ? r.rcx : r.r8) & 0xfffffu;
    const auto chain = compute ? 1u : uint32_t(r.rsi) & 1u;
    const auto control = (compute ? 0x0f800000u : 0x0f200000u) |
                         (policy << 28) | (chain << 20) | size;
    return {0xc0023f00, uint32_t(target) & ~3u, uint32_t(target >> 32), control};
}

// AnyPS5 7251c7a8 libSceAgc/{DcbFlow,Acb}/src/{Control,Sync}.cpp,
// Command/src/Control.cpp, Cb/src/Branch.cpp and Patch/src/{Branch,Rewind}.cpp.
// Record references without following a jump, polling or writing its target.
inline uint64_t scoped_flow(cpu::Engine& engine, std::string_view nid, const cpu::Registers& r,
                            ScopedStackBounds stack) {
    using scoped_detail::dcb_stack;
    const auto& ids = scoped_flow_nids;
    auto emit = [&](std::initializer_list<uint32_t> words) {
        return scoped_append(engine, r, words, stack);
    };
    auto hi = [](uint64_t v) { return uint32_t(v >> 32); };
    if (nid == ids[0] || nid == ids[6])
        return scoped_append(engine, r, scoped_jump_words(r, nid == ids[6]), stack);
    if (nid == ids[1]) {
        check_scoped_stack(r.rsp, 52, stack);
        auto target = [&](uint64_t slot) {
            const auto policy = dcb_stack<uint8_t>(engine, r.rsp, slot);
            const auto addr = dcb_stack<uint64_t>(engine, r.rsp, slot + 8);
            const auto size = dcb_stack<uint32_t>(engine, r.rsp, slot + 16);
            if (policy > 3 || size > 0xfffff || addr % 4 || (!addr && size))
                throw std::runtime_error("invalid_scoped_branch_target");
            return std::array<uint32_t, 3>{uint32_t(addr), hi(addr), size | (uint32_t(policy) << 28)};
        };
        const auto first = target(8), second = target(32);
        const auto control = (uint32_t(r.rsi) & 3u) | ((uint32_t(r.rdx) & 7u) << 8);
        return emit({0xc00c3f00, control, uint32_t(r.rcx) & ~7u, hi(r.rcx),
                     uint32_t(r.r8), hi(r.r8), uint32_t(r.r9), hi(r.r9),
                     first[0], first[1], first[2], second[0], second[1], second[2]});
    }
    if (nid == ids[2]) {
        if (r.r9 >> 48) throw std::runtime_error("invalid_scoped_poll_address");
        check_scoped_stack(r.rsp, 20, stack);
        const auto control = 0x10u | (uint32_t(r.rsi) & 7u) | ((uint32_t(r.rdx) & 3u) << 8);
        return emit({0xc0074500, control, uint32_t(r.r9), hi(r.r9),
                     dcb_stack<uint32_t>(engine, r.rsp, 8), dcb_stack<uint32_t>(engine, r.rsp, 16),
                     uint32_t(r.rcx), hi(r.rcx), uint32_t(r.r8)});
    }
    if (nid == ids[3] || nid == ids[5]) {
        if (!r.rsi) throw std::runtime_error("invalid_scoped_cond_exec_address");
        return emit({0xc0032200, uint32_t(r.rsi) & ~3u, hi(r.rsi), 0, uint32_t(r.rdx) & 0x3fffu});
    }
    if (nid == ids[4] || nid == ids[7])
        return emit({0xc0005900, (uint32_t(r.rsi) & 1u) << 31});
    if (nid == ids[8] || nid == ids[12]) return scoped_detail::patch_cond_exec(engine, r, false);
    if (nid == ids[9] || nid == ids[13]) return scoped_detail::patch_cond_exec(engine, r, true);
    if (nid == ids[10] || nid == ids[14]) {
        if (patch_detail::read<2>(engine, r.rdi)[0] != 0xc0005900 || uint8_t(r.rsi) > 1)
            throw std::runtime_error("invalid_scoped_rewind_patch");
        // All guest execution is serialized here. Publish one aligned dword.
        return patch_detail::store(engine, r.rdi + 4, uint32_t(uint8_t(r.rsi)) << 31);
    }
    if (nid == ids[11]) {
        if (patch_detail::read<14>(engine, r.rdi)[0] != 0xc00c3f00 || !r.rsi || r.rsi % 8)
            throw std::runtime_error("invalid_scoped_branch_patch");
        return patch_detail::store(engine, r.rdi + 8, std::array<uint32_t, 2>{uint32_t(r.rsi), hi(r.rsi)});
    }
    throw std::runtime_error("unsupported_scoped_flow");
}
}
