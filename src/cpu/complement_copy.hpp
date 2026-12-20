#pragma once
#include "ps5/cpu.hpp"
#include <unicorn/unicorn.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <initializer_list>

namespace ps5::cpu::complement_copy {
// Two forms of a counted byte loop: copy a complemented byte, or update
// the output only when it differs. The latter also records whether it wrote.
constexpr size_t copy_width = 67, update_width = 121;
constexpr unsigned copy_cost = 15, update_cost = 18, changed_cost = 9;

template<class T>
T load(const uint8_t* p) {
    T value{};
    std::memcpy(&value, p, sizeof(value));
    return value;
}

inline bool bytes(const uint8_t* p, std::initializer_list<uint8_t> expected) {
    return std::equal(expected.begin(), expected.end(), p);
}

template<bool update>
bool matches(const uint8_t* op) {
    const auto index = op[4];
    const auto pointer = op[update ? 37 : 21];
    if (int8_t(index) > -12 || int(pointer) != int(index) + 4)
        return false;
    // MOVSXD RAX,[RSP+index]; CMP RAX,limit; JAE out.
    constexpr auto width = update ? update_width : copy_width;
    const auto limit = load<uint32_t>(op + 7);
    if (!bytes(op, {0x48,0x63,0x44,0x24,index,0x48,0x3d}) ||
        limit < 2 || limit > INT32_MAX || !bytes(op + 11, {0x0f,0x83}) ||
        load<int32_t>(op + 13) != width - 17) return false;
    if constexpr (update) {
        // Load the indexed input, compare with the complement of output,
        // and write the complement of input only when these differ.
        const auto flag = op[98];
        const auto flag_offset = int8_t(flag);
        const auto index_offset = int8_t(index);
        if (flag_offset >= 0 || (flag_offset >= index_offset && flag_offset < index_offset + 12))
            return false;
        if (!bytes(op + 17, {0x48,0x63,0x4c,0x24,index,0x48,0x8d,0x05}) ||
            !bytes(op + 29, {0x0f,0xb6,0x04,0x08,0x48,0x8b,0x4c,0x24,pointer,
                             0x48,0x63,0x54,0x24,index,0x0f,0xb6,0x0c,0x11,
                             0x83,0xf1,0xff,0x0f,0xb6,0xc9,0x39,0xc8,
                             0x0f,0x84,0x27,0,0,0,0x48,0x63,0x4c,0x24,index,
                             0x48,0x8d,0x05}) ||
            load<int32_t>(op + 69) + int64_t{73} != load<int32_t>(op + 25) + int64_t{29} ||
            !bytes(op + 73, {0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2,
                             0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,index,
                             0x88,0x14,0x08,0xc6,0x44,0x24,flag,1,0xe9,0,0,0,0}))
            return false;
    } else if (!bytes(op + 17, {0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,index,
                                0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2,
                                0x48,0x63,0x4c,0x24,index,0x48,0x8d,0x05}) ||
               !bytes(op + 48, {0x88,0x14,0x08})) {
        return false;
    }
    return bytes(op + width - 16, {0x8b,0x44,0x24,index,0x83,0xc0,1,
                                   0x89,0x44,0x24,index,0xe9}) &&
           load<int32_t>(op + width - 4) == -int32_t(width);
}

template<bool update>
bool batch(uc_engine* uc, auto& memory, const uint8_t* op, uint64_t pc, uint64_t checkpoint,
           uint64_t& remaining) {
    constexpr auto width = update ? update_width : copy_width;
    constexpr auto max_cost = update ? update_cost + changed_cost : copy_cost;
    constexpr auto min_cost = update ? update_cost : copy_cost;
    const auto until_poll = remaining & 1023;
    // The current MOVSXD will run after the batch using its existing
    // charge. Leave a separate hook to charge and poll at the boundary.
    if (until_poll <= max_cost || checkpoint - pc < width || !matches<update>(op)) return true;

    uint64_t rsp{}, rdx{};
    uint32_t flags{};
    std::array<int, 3> ids{UC_X86_REG_RSP, UC_X86_REG_RDX, UC_X86_REG_EFLAGS};
    std::array<void*, 3> values{&rsp, &rdx, &flags};
    if (uc_reg_read_batch(uc, ids.data(), values.data(), values.size()) != UC_ERR_OK ||
        rsp < 128 || rsp > UINT64_MAX - 8 || (flags & 0x40100)) return true; // TF or AC

    const auto locals = rsp + int8_t(op[4]);
    std::array<uint8_t, 12> local_bytes{};
    if (!memory.ordinary_data(locals, local_bytes.size(), true) ||
        memory.read(locals, local_bytes) != CopyResult::ok) return true;
    const auto index = load<uint32_t>(local_bytes.data());
    const auto limit = load<uint32_t>(op + 7);
    if (index >= limit || limit - index < 2) return true;
    const auto n = std::min<uint64_t>(((until_poll - 1) / max_cost), limit - index - 1);
    if (!n) return true;

    constexpr unsigned displacement = update ? 25 : 44;
    const auto pc_after_lea = pc + displacement + 4;
    const auto rip_relative = load<int32_t>(op + displacement);
    if (rip_relative < 0 ? pc_after_lea < uint64_t(-int64_t(rip_relative))
                         : pc_after_lea > UINT64_MAX - uint32_t(rip_relative)) return true;
    const auto direct = pc_after_lea + rip_relative;
    const auto indirect = load<uint64_t>(local_bytes.data() + 4);
    const auto input = update ? direct : indirect;
    const auto output = update ? indirect : direct;
    if (index > UINT64_MAX - input || index > UINT64_MAX - output) return true;

    const auto src = input + index;
    const auto dst = output + index;
    auto outside_stack = [&](uint64_t address) {
        return address >= rsp + 8 || (address <= rsp - 128 && n <= rsp - 128 - address);
    };
    if (!outside_stack(src) || !outside_stack(dst) ||
        (src < dst ? dst - src < n : src - dst < n) ||
        !memory.ordinary_data(src, n, false) || !memory.ordinary_data(dst, n, true)) return true;

    std::array<uint8_t, 1024 / min_cost> src_bytes{}, dst_bytes{};
    auto input_slice = std::span(src_bytes).first(n);
    auto output_slice = std::span(dst_bytes).first(n);
    if (memory.read(src, input_slice) != CopyResult::ok) return true;

    uint64_t rcx = index + n - 1;
    uint64_t charge = n * min_cost;
    const auto flag_address = rsp + int8_t(op[update ? 98 : 4]);
    bool changed = true;
    if constexpr (update) {
        if (!memory.ordinary_data(flag_address, 1, true) ||
            memory.read(dst, output_slice) != CopyResult::ok) return true;
        bool last_changed = false;
        for (size_t i = 0; i < n; ++i) {
            const uint8_t value = ~input_slice[i];
            last_changed = output_slice[i] != value;
            if (last_changed) {
                output_slice[i] = value;
                charge += changed_cost;
            }
        }
        changed = charge != n * min_cost;
        // The comparison sign-extends the final index into RDX. The
        // update branch modifies DL; the equal branch updates ECX.
        rdx = last_changed ? (rcx & ~uint64_t{255}) | output_slice.back() : rcx;
        if (!last_changed) rcx = input_slice.back();
    } else {
        std::ranges::transform(input_slice, output_slice.begin(), [](uint8_t byte) { return uint8_t(~byte); });
        rdx = (rdx & ~uint64_t{255}) | output_slice.back();
    }
    const uint64_t rax = index + n;
    const auto next_index = std::bit_cast<std::array<uint8_t, 4>>(uint32_t(rax));
    // Flags after ADD EAX,1 with a positive signed result.
    flags &= ~0x8d5u;
    if ((rax & 15) == 0) flags |= 0x10;
    if ((std::popcount(unsigned(rax & 255)) & 1) == 0) flags |= 4;
    remaining -= charge;
    if (changed && memory.write(dst, output_slice) != CopyResult::ok) return false;
    if constexpr (update) {
        const std::array<uint8_t, 1> one{1};
        if (changed && memory.write(flag_address, one) != CopyResult::ok) return false;
    }
    return memory.write(locals, next_index) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDX, &rdx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
}
}
