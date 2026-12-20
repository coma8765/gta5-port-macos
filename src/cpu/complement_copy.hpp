#pragma once
#include "ps5/cpu.hpp"
#include "rosetta.hpp"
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
           uint64_t& remaining, rosetta::Worker* worker, auto poll, auto cancelled) {
    constexpr auto width = update ? update_width : copy_width;
    constexpr auto max_cost = update ? update_cost + changed_cost : copy_cost;
    constexpr auto min_cost = update ? update_cost : copy_cost;
    const auto until_poll = remaining & 1023;
    // The current MOVSXD will run after the batch using its existing
    // charge. Leave a separate hook to charge and poll at the boundary.
    if ((worker ? remaining : until_poll) <= max_cost || checkpoint - pc < width || !matches<update>(op)) return true;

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
    // A validated reply can span multiple dispatches. Re-read and compare
    // the bytes on every reuse because another thread may have run.
    auto n = std::min<uint64_t>(worker ? rosetta::capacity - index % rosetta::capacity : (until_poll - 1) / max_cost,
                                limit - index - 1);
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
    // Shrink speculative windows at mapping and alias boundaries. If even
    // one iteration is unsafe, let Unicorn perform the original accesses.
    auto safe = [&] {
        return outside_stack(src) && outside_stack(dst) &&
               (src < dst ? dst - src >= n : src - dst >= n) &&
               memory.ordinary_data(src, n, false) && memory.ordinary_data(dst, n, true);
    };
    while (!safe()) {
        if (!worker || n == 1) return true;
        n /= 2;
    }

    std::array<uint8_t, 1024 / min_cost> src_bytes{}, dst_bytes{};
    std::span<uint8_t> input_slice(worker ? worker->input.data() : src_bytes.data(), n);
    std::span<uint8_t> output_slice(worker ? worker->output.data() : dst_bytes.data(), n);
    uint64_t rcx = index + n - 1;
    uint64_t charge = n * min_cost;
    const auto flag_address = rsp + int8_t(op[update ? 98 : 4]);
    bool changed = true;
    if (update && !memory.ordinary_data(flag_address, 1, true)) return true;
    // Stable index boundaries survive budget changes between frames. On a
    // hit, only read the maximum prefix this dispatch could possibly use.
    const auto usable = std::min(n, remaining / min_cost);
    auto read_range = [&](size_t begin, size_t length) {
        return memory.read(src + begin, input_slice.subspan(begin, length)) == CopyResult::ok &&
               (!update || memory.read(dst + begin, output_slice.subspan(begin, length)) == CopyResult::ok);
    };
    if (!read_range(0, usable)) return true;
    if (worker) {
        if (!worker->cached(update, index, input_slice.first(usable), output_slice.first(usable))) {
            if (usable < n && !read_range(usable, n - usable)) return true;
            if (!worker->compute(update, index, input_slice, output_slice)) return false;
        }
        n = usable;
        // MOVSXD is already charged. Its replacement at the next loop
        // header uses that charge. Poll for every intervening multiple
        // of 1024, including a boundary exactly at the new header.
        uint64_t boundary = until_poll ? until_poll : 1024;
        charge = 0;
        size_t count = 0;
        for (; count < n; ++count) {
            auto cost = min_cost + (update && worker->changed(index + count) ? changed_cost : 0);
            if (cancelled() || cost > remaining - charge) break;
            if (charge + cost >= boundary) {
                // Leave an interrupted iteration to the instruction hook.
                if (!poll()) break;
                boundary += 1024;
            }
            charge += cost;
        }
        if (!count) return true;
        n = count;
        output_slice = output_slice.first(n);
        std::ranges::copy(worker->values(index, n), output_slice.begin());
        rcx = index + n - 1;
        if constexpr (update) {
            changed = charge != n * min_cost;
            const bool last = worker->changed(index + n - 1);
            rdx = last ? (rcx & ~uint64_t{255}) | output_slice.back() : rcx;
            if (!last) rcx = input_slice[n - 1];
        } else {
            rdx = (rdx & ~uint64_t{255}) | output_slice.back();
        }
    } else if constexpr (update) {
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
    const bool committed = memory.write(locals, next_index) == CopyResult::ok &&
           uc_reg_write(uc, UC_X86_REG_RAX, &rax) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RCX, &rcx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_RDX, &rdx) == UC_ERR_OK &&
           uc_reg_write(uc, UC_X86_REG_EFLAGS, &flags) == UC_ERR_OK;
    if (worker && committed) worker->record(n, charge);
    return committed;
}
}
