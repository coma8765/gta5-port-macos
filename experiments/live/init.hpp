#pragma once

#include "runtime/generated_startup.hpp"
#include "runtime/native_crt.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// The image digest still qualifies the CRT loop body. Decode its operands
// from immutable text and inspect only the relocated data through GuestMemory.
inline DtInit verify_init_tables(const loader::Mapping& main, std::span<const uint8_t> file,
                                 cpu::GuestMemory& memory, uint64_t return_pc) {
    const auto& module = main.module;
    if (!module.init || module.segments.empty() || main.bias % 8)
        throw std::runtime_error("invalid_init_layout");
    constexpr size_t indirect = 82;
    // The qualified loop and its constructor targets share one file-backed
    // executable segment. Its location is independent of program-header order.
    const auto text = std::ranges::find_if(module.segments, [&](const auto& s) {
        return s.flags == 1 && s.filesz <= s.memsz && s.vaddr <= UINT64_MAX - main.bias &&
               s.filesz <= UINT64_MAX - main.bias - s.vaddr && s.filesz >= indirect + 4 &&
               *module.init >= s.vaddr && *module.init - s.vaddr <= s.filesz - (indirect + 4) &&
               module.entry >= s.vaddr && module.entry - s.vaddr < s.filesz;
    });
    if (text == module.segments.end()) throw std::runtime_error("invalid_init_layout");
    const auto text_begin = main.bias + text->vaddr;

    const auto code = crt::text(module, file, *module.init, indirect + 4);
    auto expect = [&](size_t at, std::initializer_list<uint8_t> opcode) {
        if (!std::ranges::equal(code.subspan(at, opcode.size()), opcode))
            throw std::runtime_error("invalid_init_instruction");
    };
    auto operand = [&](size_t at, std::initializer_list<uint8_t> opcode) {
        expect(at, opcode);
        return crt::relative(code.subspan(at, 7), *module.init + at + 7);
    };

    // Only the empty ascending range is qualified. Its branch skips to
    // the reverse loop's initial LEA, whose displacement selects the last slot.
    const auto begin = operand(7, {0x48, 0x8d, 0x1d}); // lea disp(%rip),%rbx
    const auto limit = operand(14, {0x48, 0x3b, 0x1d}); // cmp disp(%rip),%rbx
    expect(21, {0x73, 30}); // jae reverse
    const auto end = operand(23, {0x4c, 0x8d, 0x35}); // lea disp(%rip),%r14
    const auto last = operand(53, {0x48, 0x8d, 0x1d});
    expect(60, {0xeb, 6}); // skip decrement on the first iteration
    expect(64, {0x48, 0x83, 0xc3, 0xf8}); // add $-8,%rbx
    expect(68, {0x48, 0x8b, 0x03}); // mov (%rbx),%rax
    expect(76, {0x48, 0x83, 0xf8, 0xff}); // cmp $-1,%rax
    expect(80, {0x74, 4}); // je done
    expect(indirect, {0xff, 0xd0}); // call *%rax
    expect(indirect + 2, {0xeb, 0xea}); // back to decrement

    auto data_segment = [&](uint64_t slot) -> const loader::Segment& {
        for (const auto& s : module.segments) {
            if (s.flags == 6 && slot >= s.vaddr && s.filesz >= 8 && s.filesz <= s.memsz &&
                slot - s.vaddr <= s.filesz - 8 && !(slot % 8) && slot <= UINT64_MAX - 7 - main.bias)
                return s;
        }
        throw std::runtime_error("invalid_init_layout");
    };
    auto read = [&](uint64_t offset) {
        std::array<uint8_t, 8> bytes{};
        if (memory.read(main.bias + offset, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("init_table_read_denied");
        return std::bit_cast<uint64_t>(bytes);
    };
    data_segment(limit);
    if (begin != module.entry || end != begin || read(limit) != main.bias + begin)
        throw std::runtime_error("unexpected_init_range");

    const auto& table = data_segment(last);
    DtInit init{main.bias + *module.init, return_pc, main.bias + *module.init + indirect,
                text_begin, text_begin + text->filesz, {}, {}};
    constexpr size_t max_init_targets = 1u << 20;
    for (auto slot = last; ; slot -= 8) {
        const auto pc = read(slot);
        if (pc == UINT64_MAX) {
            // A relocated function pointer cannot double as the terminator.
            if (std::ranges::any_of(module.relocations, [&](const auto& r) { return r.vaddr == slot; }))
                throw std::runtime_error("invalid_init_sentinel");
            return init;
        }
        if (!pc || pc < init.text_begin || pc >= init.text_end)
            throw std::runtime_error("invalid_init_target");
        if (slot - table.vaddr < 8 || init.targets.size() == max_init_targets)
            throw std::runtime_error("invalid_init_sentinel");
        init.targets.push_back(pc);
    }
}
}
