#pragma once

#include "loader/initializers.hpp"

#include <algorithm>
#include <array>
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
        if (s.filesz > s.memsz || s.filesz > UINT64_MAX - s.vaddr)
            throw std::runtime_error("native_text_unverified");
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
    unsigned argc_reg{}, argv_reg{}, frame_bytes{};
    std::vector<loader::ModuleStartup> initializers;
};
// Additional ABI forms require support from the caller's service and TLS setup.
struct Capabilities {
    bool indirect_environment{};
    bool eager_environment{};
    bool callback_load{};
    uint64_t tls_resolver{}; // Nonzero for a launcher installing native TLS and its resolver.
};

// Decode only the straight-line operations whose effects we can prove.
// The containing file-backed executable segment bounds every instruction.
struct Cursor {
    std::span<const uint8_t> bytes;
    uint64_t pc;
    const char* error;

    void require(bool condition) const {
        if (!condition) throw std::runtime_error(error);
    }
    auto consume(size_t count) {
        require(count <= bytes.size() && count <= UINT64_MAX - pc);
        const auto value = bytes.first(count);
        bytes = bytes.subspan(count);
        pc += count;
        return value;
    }
    bool match(std::initializer_list<uint8_t> opcode) {
        if (bytes.size() < opcode.size() || !std::ranges::equal(bytes.first(opcode.size()), opcode))
            return false;
        consume(opcode.size());
        return true;
    }
    void padding() {
        while (match({0x90}) || match({0x66, 0x90}) || match({0x0f, 0x1f, 0x00}) ||
               match({0x0f, 0x1f, 0x40, 0}) || match({0x0f, 0x1f, 0x44, 0, 0})) {}
    }
    uint64_t operand() {
        const auto displacement = consume(4);
        return relative(displacement, pc);
    }
    Call call() {
        padding();
        require(match({0xe8}));
        return {operand(), pc};
    }
    // Either direction of register MOV, including the REX register extensions.
    bool move(unsigned dst, unsigned src, bool wide) {
        auto encoding = [&](uint8_t opcode, unsigned reg, unsigned rm) {
            const auto rex = uint8_t(0x40 | (wide ? 8 : 0) | ((reg >> 3) << 2) | (rm >> 3));
            const auto modrm = uint8_t(0xc0 | ((reg & 7) << 3) | (rm & 7));
            return rex == 0x40 ? match({opcode, modrm}) : match({rex, opcode, modrm});
        };
        return encoding(0x89, src, dst) || encoding(0x8b, dst, src);
    }
};

inline Entry decode(const loader::Plan& plan, std::span<const uint8_t> file, Capabilities capabilities,
                    bool native_dependencies = false) {
    const auto& m = plan.modules.front().module;
    // Even the shortest four calls need twenty bytes.
    Cursor code{text(m, file, m.entry, 4 * 5), m.entry, "native_entry_unverified"};
    code.match({0xf3, 0x0f, 0x1e, 0xfa});
    Entry entry{};
    unsigned callback_reg = 0;
    // The minimum native stack reserves one page below the argument record.
    auto push = [&] {
        entry.frame_bytes += 8;
        code.require(entry.frame_bytes + 8 <= 4096); // include CALL return address
    };
    enum class State { untouched, saved, assigned };
    std::array<State, 16> registers{};
    constexpr unsigned preserved[]{3, 5, 12, 13, 14, 15}; // RBX, RBP, R12-R15
    for (;;) {
        code.padding();
        if (code.match({0x50}) || code.match({0x48, 0x83, 0xec, 8})) {
            push();
            continue;
        }
        bool decoded = false;
        for (auto reg : preserved) {
            auto& state = registers[reg];
            if (state == State::untouched) {
                if (!(reg < 8 ? code.match({uint8_t(0x50 + reg)})
                              : code.match({0x41, uint8_t(0x50 + reg - 8)}))) continue;
                state = State::saved;
                push();
            } else if (state == State::saved) {
                const auto rm = uint8_t(((reg & 7) << 3) | 7); // [RDI]
                const auto rex = uint8_t(reg < 8 ? 0x48 : 0x4c);
                if (!entry.argc_reg && (reg < 8 ? code.match({0x8b, rm}) : code.match({0x44, 0x8b, rm})))
                    entry.argc_reg = reg;
                else if (!entry.argv_reg && (code.match({rex, 0x8d, uint8_t(rm | 0x40), 8}) ||
                                             code.match({rex, 0x8d, uint8_t(rm | 0x80), 8, 0, 0, 0})))
                    entry.argv_reg = reg;
                else if (!callback_reg && code.move(reg, 6, true))
                    callback_reg = reg;
                else if (reg != 5 || !code.move(5, 4, true)) continue; // optional frame pointer
                state = State::assigned;
            } else continue;
            decoded = true;
            break;
        }
        if (!decoded) break;
    }
    code.require(entry.argc_reg && entry.argv_reg && callback_reg && entry.frame_bytes % 16 == 8);
    entry.indirect_environment = capabilities.indirect_environment && code.match({0xff, 0x15});
    entry.environment = entry.indirect_environment ? Call{code.operand(), code.pc} : code.call();
    code.padding();
    code.require(code.move(7, callback_reg, true));
    entry.forward = code.call();
    code.padding();
    code.require(code.match({0x48, 0x8d, 0x3d}) ||
                 (capabilities.callback_load && code.match({0x48, 0x8b, 0x3d})));
    entry.callback_operand = code.operand();
    entry.registration = code.call();
    entry.init = code.call();

    const auto init = entry.init.target;
    entry.initializers = loader::initializer_plan(plan, init, native_dependencies);
    if ((init >= m.entry && init < code.pc) || entry.initializers.back().owner != loader::InitializerOwner::entry)
        throw std::runtime_error("native_init_owner_unverified");
    text(m, file, init, 1);
    auto check_call = [&](uint64_t target) {
        if (target == init) throw std::runtime_error("duplicate_initializer");
        code.require(target < m.entry || target >= code.pc);
        text(m, file, target, 1);
    };
    if (!entry.indirect_environment) check_call(entry.environment.target);
    check_call(entry.forward.target);
    check_call(entry.registration.target);
    return entry;
}
}
