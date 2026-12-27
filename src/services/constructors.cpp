#include "services/constructors.hpp"
#include "services/memory.hpp"
#include "services/scalar_math.hpp"

#include <bit>
#include <cmath>

namespace ps5::services {
static uint64_t mutex_handle(cpu::GuestMemory& memory, uint64_t address) {
    std::array<uint8_t, 8> bytes{};
    if (!address || memory.read(address, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("mutex_read_denied");
    return std::bit_cast<uint64_t>(bytes);
}

void ConstructorServices::destroy_mutex(cpu::GuestMemory& memory, uint64_t address) {
    constexpr uint64_t destroyed = 0x420000000000ull; // ScopedCxxSync marker
    const auto handle = mutex_handle(memory, address);
    if (!handle || handle == destroyed) return;
    if (handle > mutexes.size() || mutexes[handle - 1].slot != address)
        throw std::runtime_error("invalid_mutex_handle");
    auto& mutex = mutexes[handle - 1];
    if (mutex.owner) throw std::runtime_error("mutex_locked");
    if (memory.write(address, std::bit_cast<std::array<uint8_t, 8>>(destroyed)) != cpu::CopyResult::ok)
        throw std::runtime_error("mutex_write_denied");
    mutex.slot = 0; // Do not recycle an ID that the guest might still hold.
}

uint32_t ConstructorServices::mutex(cpu::GuestMemory& memory, unsigned thread, uint64_t address, bool unlock) {
    const auto handle = mutex_handle(memory, address);
    if (!handle || handle > mutexes.size() || mutexes[handle - 1].slot != address)
        throw std::runtime_error("invalid_mutex_handle");

    // Never block the dispatch thread. No waiting or recursive acquisition
    // has been observed on the serialized path.
    auto& owner = mutexes[handle - 1].owner;
    if (unlock) {
        if (owner != thread) throw std::runtime_error("invalid_mutex_owner");
        owner.reset();
    } else {
        if (owner) throw std::runtime_error(*owner == thread ? "recursive_mutex_lock" : "mutex_contention");
        owner = thread;
    }
    return 0;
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
    } else if (libc_function_binding(b, trap, "YaHc3GS7y7g")) { // _Mtx_init
        if (regs.rsi != 2) throw std::runtime_error("unsupported_mutex_type");
        if (mutexes.size() >= capacity) throw std::runtime_error("mutex_limit");
        mutexes.reserve(capacity);
        const uint64_t handle = mutexes.size() + 1;
        if (memory.write(regs.rdi, std::bit_cast<Word>(handle)) != cpu::CopyResult::ok)
            throw std::runtime_error("mutex_write_denied");
        mutexes.push_back({regs.rdi, std::nullopt});
        engine.set_rax(thread, 0);
    } else if (libc_function_binding(b, trap, "tsvEmnenz48")) { // __cxa_atexit
        if (!regs.rdi) throw std::runtime_error("invalid_destructor");
        if (destructors.size() >= capacity) throw std::runtime_error("destructor_limit");
        destructors.push_back({regs.rdi, regs.rsi, regs.rdx});
        engine.set_rax(thread, 0);
    } else {
        throw std::runtime_error("invalid_constructor_binding");
    }
}
}
