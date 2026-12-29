#include "services/atexit.hpp"
#include "services/callback_nids.hpp"
#include "services/libc_binding.hpp"
#include <bit>

namespace ps5::services {
bool atexit_binding(const loader::Binding& b, uint64_t trap) {
    return libc_function_binding(b, trap, atexit_nid);
}

bool atexit_call(cpu::GuestMemory& memory, const cpu::Registers& regs, uint64_t slot,
                 uint64_t return_pc, uint64_t callback) {
    using Word = std::array<uint8_t, 8>;
    Word caller{}, target{};
    std::array<uint8_t, atexit_stub.size()> stub{};
    return callback && regs.rdi == callback && (regs.rsp & 15) == 8 &&
           memory.read(regs.rsp, caller) == cpu::CopyResult::ok &&
           std::bit_cast<uint64_t>(caller) == return_pc &&
           memory.read(slot, target) == cpu::CopyResult::ok &&
           std::bit_cast<uint64_t>(target) == regs.rip - 1 &&
           memory.read(regs.rip - 1, stub) == cpu::CopyResult::ok && stub == atexit_stub;
}

uint32_t ExitHandlers::add(uint64_t callback, size_t capacity) {
    // 64 static records precede the optional virtual allocation pool.
    if (callbacks.size() >= 64 && callbacks.size() >= capacity) return UINT32_MAX;
    callbacks.push_back(callback);
    return 0;
}

uint64_t ExitHandlers::take_last() {
    auto callback = callbacks.back();
    callbacks.pop_back();
    return callback;
}
}
