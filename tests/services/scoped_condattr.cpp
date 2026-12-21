#include "services/scoped_posix.hpp"

#include <cstring>

using namespace ps5;
namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_condattr_test_failed");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint64_t, 8> slots{};
    bool writable = true;
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address % 8 || address / 8 >= slots.size() || out.size() != 8) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), &slots[address / 8], 8);
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (address % 8 || address / 8 >= slots.size() || in.size() != 8) return cpu::CopyResult::unmapped;
        std::memcpy(&slots[address / 8], in.data(), 8);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    constexpr std::string_view init = "m5-2bsNfv7s", destroy = "waPcxYiR3WA";
    constexpr std::string_view cond = "2Tb92quprl0", signal = "kDh-NfxgMtE", drop = "g+PZd2hiacg";
    constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, busy = 0x80020010;
    Memory memory;
    services::ScopedPosix posix;
    auto call = [&](std::string_view nid, uint64_t slot, uint64_t arg = 0) {
        return posix.dispatch_kernel(nid, memory, {.rdi=slot, .rsi=arg}, 1);
    };
    check(call(init, 0) == fault && call(destroy, 0) == invalid);
    check(call(init, 64) == fault && call(destroy, 64) == fault && call(destroy, 8) == invalid);
    memory.writable = false;
    check(call(init, 8) == fault && !memory.slots[1]);
    memory.writable = true;
    check(!call(init, 8));
    const auto original = memory.slots[1];
    check(original && !call(init, 8) && original != memory.slots[1]);
    const auto live = memory.slots[1];
    memory.slots[3] = live;
    check(call(cond, 16, 24) == invalid && call(destroy, 24) == invalid && !memory.slots[2]);
    memory.slots[1] = original;
    check(call(cond, 16, 8) == invalid && call(destroy, 8) == invalid && !memory.slots[2]);
    memory.slots[1] = live;
    check(!call(cond, 16, 8) && memory.slots[2] && memory.slots[2] != live);
    check(call(init, 16) == busy && call(destroy, 16) == invalid && call(signal, 8) == invalid);
    check(call("cmo1RIYva9o", 32, 8) == invalid && !memory.slots[4]); // mutex init
    memory.writable = false;
    check(call(destroy, 8) == fault && memory.slots[1] == live);
    memory.writable = true;
    check(!call(destroy, 8) && !memory.slots[1] && call(destroy, 8) == invalid);
    check(!call(signal, 16) && !call(drop, 16)); // condition lifetime is independent
    check(!call(cond, 16, 8) && !call(drop, 16)); // cleared attribute selects the default
}
