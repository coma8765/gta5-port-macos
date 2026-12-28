#pragma once
#include "runtime/agc_prim_tail.hpp"
#include <bit>
#include <stdexcept>
#ifdef PS5_ARM_NATIVE_SERVICES
#include "cpu/native_service_text.hpp"
#endif

namespace ps5::runtime {
// One DT-init invocation and one immutable image range. No guest pointers,
// slot contents, stubs, service identities or wrapper decisions are saved.
class DirectServiceCalls {
    cpu::Engine& owner;
#ifdef PS5_ARM_NATIVE_SERVICES
    struct Entry { uint64_t epoch{}, ret{}, slot{}; };
    using Table = std::array<Entry, 256>;
    cpu::NativeServiceText* text;
    const uint64_t begin, end;
    std::unique_ptr<Table> table;
    Entry& entry(uint64_t ret) const {
        return (*table)[(ret * 0x9e3779b97f4a7c15ULL) >> 56];
    }
    bool direct(uint64_t ret, uint64_t slot, uint64_t expected_plt, auto read) const {
        std::array<uint8_t, 5> call;
        std::array<uint8_t, 6> jump;
        if (ret >= end || ret < call.size() ||
            !agc_text_range(ret - call.size(), call.size(), begin, end) ||
            !read(ret - call.size(), call) || call[0] != 0xe8) return false;
        const auto plt = agc_relative_target(ret - call.size(), call);
        return plt && (!expected_plt || *plt == expected_plt) &&
               agc_text_range(*plt, jump.size(), begin, end) && read(*plt, jump) &&
               jump[0] == 0xff && jump[1] == 0x25 && agc_relative_target(*plt, jump) == slot;
    }
public:
    DirectServiceCalls(cpu::Engine& engine, uint64_t first, uint64_t last)
        : owner(engine), text(cpu::native_service_text(engine)), begin(first), end(last),
          table(text ? std::make_unique<Table>() : nullptr) {}

    bool known(uint64_t ret, uint64_t slot) const {
        if (!text) return false;
        const auto& e = entry(ret);
        return e.epoch && e.ret == ret && e.slot == slot && e.epoch == text->service_text_epoch();
    }

    // In-flight reads may neither publish pending GPU work nor populate the
    // paused-owner cache. The CPU brackets admission with its generation check.
    bool compiled(uint64_t ret, uint64_t slot, uint64_t plt) const {
        return text && plt && direct(ret, slot, plt, [&](uint64_t pc, auto& bytes) {
            return text->read_scalar_text(pc, bytes);
        });
    }

    // Called only after the ordinary service path succeeds. Prove both
    // mappings and both instruction encodings using checked guest reads.
    void remember(uint64_t ret, uint64_t slot) {
        if (!text) return;
        const auto epoch = text->service_text_epoch();
        if (epoch && direct(ret, slot, 0, [&](uint64_t pc, auto& bytes) {
                return text->read_service_text(pc, bytes);
            }) && epoch == text->service_text_epoch())
            entry(ret) = {epoch, ret, slot};
    }
#else
public:
    DirectServiceCalls(cpu::Engine& engine, uint64_t, uint64_t) : owner(engine) {}
    bool known(uint64_t, uint64_t) const { return false; }
    void remember(uint64_t, uint64_t) {}
#endif

    // Dynamic guards read the current values on every call. Keep fallback
    // access in the same order so faults and deferred publications are visible.
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> bytes) const {
#ifdef PS5_ARM_NATIVE_SERVICES
        if (text && text->read_service_operand(address, bytes)) return cpu::CopyResult::ok;
#endif
        return owner.memory().read(address, bytes);
    }
};

namespace service_guard {
// Validate an observed return at a diagnostic boundary without granting
// execution. Deferred imports have an INT3 but no authorized RET stub.
inline bool direct_return(cpu::Engine& engine, uint64_t begin, uint64_t end,
                          uint64_t ret, uint64_t slot) {
    std::array<uint8_t, 5> call{};
    std::array<uint8_t, 6> jump{};
    if (ret >= end || ret < call.size() || !agc_text_range(ret - call.size(), call.size(), begin, end))
        return false;
    engine.read(ret - call.size(), call);
    const auto plt = agc_relative_target(ret - call.size(), call);
    if (call[0] != 0xe8 || !plt || !agc_text_range(*plt, jump.size(), begin, end)) return false;
    engine.read(*plt, jump);
    return jump[0] == 0xff && jump[1] == 0x25 && agc_relative_target(*plt, jump) == slot;
}

template<class Memory>
uint64_t stack_word(Memory& memory, uint64_t address) {
    std::array<uint8_t, 8> bytes{};
    if (memory.read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("init_stack_unreadable");
    return std::bit_cast<uint64_t>(bytes);
}

template<class Memory>
bool slot_and_stub(Memory& memory, uint64_t slot_address, uint64_t trap_pc) {
    std::array<uint8_t, 8> slot{};
    std::array<uint8_t, 2> stub{};
    return memory.read(slot_address, slot) == cpu::CopyResult::ok &&
           std::bit_cast<uint64_t>(slot) == trap_pc &&
           memory.read(trap_pc, stub) == cpu::CopyResult::ok &&
           stub == std::array<uint8_t, 2>{0xcc, 0xc3};
}
}
}
