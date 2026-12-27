#include "services/constructors.hpp"
#include "services/memory.hpp"
#include "services/scalar_math.hpp"

#include <bit>
#include <cmath>

namespace ps5::services {
void ConstructorServices::destroy_mutex(cpu::GuestMemory& memory, uint64_t address) {
    sync.dispatch(mutex_destroy_nid, memory, {.rdi = address}, 0);
}

uint32_t ConstructorServices::mutex(cpu::GuestMemory& memory, unsigned thread, uint64_t address, bool unlock) {
    return uint32_t(sync.dispatch(unlock ? mutex_unlock_nid : mutex_lock_nid, memory, {.rdi = address}, thread));
}

void ConstructorServices::invoke(cpu::Engine& engine, unsigned thread, const loader::Binding& b,
                                 const cpu::Registers& regs, uint64_t trap) {
    using Word = std::array<uint8_t, 8>;
    auto& memory = engine.memory();
    Word slot{};
    std::array<uint8_t, 2> stub{};
    if (!trap || trap == UINT64_MAX || regs.rip != trap + 1 ||
        memory.read(b.target, slot) != cpu::CopyResult::ok || std::bit_cast<uint64_t>(slot) != trap ||
        memory.read(trap, stub) != cpu::CopyResult::ok || stub != std::array<uint8_t, 2>{0xcc, 0xc3})
        throw std::runtime_error("invalid_constructor_trap");

    constexpr size_t capacity = 1024;
    if (powf_binding(b, trap)) {
        auto [base, exponent] = engine.scalar_args(thread);
        engine.set_scalar_result(thread, guest_powf(base, exponent));
    } else if (libc_function_binding(b, trap, "8zTFvBIAIN8")) { // memset
        engine.set_rax(thread, guest_memset(memory, regs.rdi, regs.rsi, regs.rdx));
    } else if (libc_function_binding(b, trap, mutex_init_nid)) {
        engine.set_rax(thread, sync.dispatch(mutex_init_nid, memory, regs, thread));
    } else if (libc_function_binding(b, trap, cxa_atexit_nid)) {
        if (!regs.rdi) throw std::runtime_error("invalid_destructor");
        if (destructors.size() >= capacity) throw std::runtime_error("destructor_limit");
        destructors.push_back(CxxExit::from_call(regs, true));
        engine.set_rax(thread, 0);
    } else {
        throw std::runtime_error("invalid_constructor_binding");
    }
}
}
