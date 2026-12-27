#pragma once

#include "loader/initializers.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::crt {
// All PCs are image-relative. Never decode across a segment boundary or
// grant read access to guest code through the guest data address space.
inline std::span<const uint8_t> text(const loader::Module& m, std::span<const uint8_t> file,
                                     uint64_t pc, size_t minimum) {
    for (const auto& s : m.segments) {
        if ((s.flags & 3) != 1 || pc < s.vaddr || minimum > s.filesz ||
            pc - s.vaddr > s.filesz - minimum) continue;
        if (s.offset > file.size() || s.filesz > file.size() - s.offset)
            throw std::runtime_error("native_text_truncated");
        return file.subspan(s.offset + (pc - s.vaddr), s.filesz - (pc - s.vaddr));
    }
    throw std::runtime_error("native_text_unverified");
}

inline uint64_t relative(std::span<const uint8_t> instruction, uint64_t next) {
    static_assert(std::endian::native == std::endian::little);
    int32_t displacement;
    std::memcpy(&displacement, instruction.last(4).data(), 4);
    if (displacement < 0 ? uint64_t(-int64_t(displacement)) > next
                         : uint64_t(displacement) > UINT64_MAX - next)
        throw std::runtime_error("native_text_unverified");
    return next + displacement;
}

struct Call {
    uint64_t target, resume;
};
struct Entry {
    Call environment, forward, registration, init;
    uint64_t callback_operand;
    bool indirect_environment{};
};
// Additional ABI forms require support from the caller's service and TLS setup.
struct Capabilities {
    bool indirect_environment{};
    bool eager_environment{};
    bool callback_load{};
    bool tls_template{};
};

// Walk a straight-line CRT sequence, accepting equivalent MOV encodings,
// an optional ENDBR64 and up to 16 single-byte NOPs at instruction boundaries.
// No scanning past unknown instructions or following branches.
inline Entry decode(const loader::Plan& plan, std::span<const uint8_t> file, Capabilities capabilities) {
    const auto& m = plan.modules.front().module;
    auto bytes = text(m, file, m.entry, 50);
    bytes = bytes.first(std::min<size_t>(bytes.size(), 50 + 4 + 3 + 1 + 16));
    uint64_t pc = m.entry;
    auto consume = [&](size_t count) {
        if (count > bytes.size() || count > UINT64_MAX - pc)
            throw std::runtime_error("native_entry_unverified");
        const auto value = bytes.first(count);
        bytes = bytes.subspan(count);
        pc += count;
        return value;
    };
    auto match = [&](std::initializer_list<uint8_t> opcode) {
        if (bytes.size() < opcode.size() || !std::ranges::equal(bytes.first(opcode.size()), opcode))
            return false;
        consume(opcode.size());
        return true;
    };
    unsigned padding = 0;
    auto skip_padding = [&] {
        while (match({0x90}))
            if (++padding > 16) throw std::runtime_error("native_entry_unverified");
    };
    auto expect = [&](std::initializer_list<uint8_t> opcode, std::initializer_list<uint8_t> alternate = {}) {
        skip_padding();
        if (!match(opcode) && (!alternate.size() || !match(alternate)))
            throw std::runtime_error("native_entry_unverified");
    };
    auto operand = [&] {
        const auto displacement = consume(4);
        return relative(displacement, pc);
    };
    auto call = [&] {
        expect({0xe8});
        return Call{operand(), pc};
    };

    match({0xf3, 0x0f, 0x1e, 0xfa});
    expect({0x55});
    expect({0x48, 0x89, 0xe5}, {0x48, 0x8b, 0xec}); // RBP = RSP
    expect({0x41, 0x57});
    expect({0x41, 0x56});
    expect({0x53});
    expect({0x50});
    expect({0x44, 0x8b, 0x37});                     // argc
    expect({0x48, 0x89, 0xf3}, {0x48, 0x8b, 0xde}); // RBX = RSI
    expect({0x4c, 0x8d, 0x7f, 8}, {0x4c, 0x8d, 0xbf, 8, 0, 0, 0}); // argv
    Entry entry{};
    skip_padding();
    entry.indirect_environment = capabilities.indirect_environment && match({0xff, 0x15});
    if (!entry.indirect_environment) expect({0xe8});
    entry.environment = {operand(), pc};
    expect({0x48, 0x89, 0xdf}, {0x48, 0x8b, 0xfb}); // RDI = RBX
    entry.forward = call();
    if (capabilities.callback_load)
        expect({0x48, 0x8d, 0x3d}, {0x48, 0x8b, 0x3d});
    else
        expect({0x48, 0x8d, 0x3d});
    entry.callback_operand = operand();
    entry.registration = call();
    entry.init = call();

    const auto init = entry.init.target;
    if ((init >= m.entry && init < pc) ||
        loader::initializer_plan(plan, init).front().owner != loader::InitializerOwner::entry)
        throw std::runtime_error("native_init_owner_unverified");
    text(m, file, init, 1);
    auto check_call = [&](uint64_t target) {
        if (target == init) throw std::runtime_error("duplicate_initializer");
        text(m, file, target, 1);
    };
    if (!entry.indirect_environment) check_call(entry.environment.target);
    check_call(entry.forward.target);
    check_call(entry.registration.target);
    return entry;
}
}
