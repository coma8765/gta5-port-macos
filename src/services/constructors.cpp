#include "services/constructors.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cmath>

namespace ps5::services {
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
    if (libc_function_binding(b, trap, "1D0H2KNjshE")) { // powf
        auto [base, exponent] = engine.scalar_args(thread);
        if (!std::isfinite(base) || base <= 0 || !std::isfinite(exponent))
            throw std::runtime_error("unsupported_powf_arguments");
        const float result = std::pow(base, exponent);
        if (!std::isfinite(result)) throw std::runtime_error("unsupported_powf_result");
        engine.set_scalar_result(thread, result);
    } else if (libc_function_binding(b, trap, "8zTFvBIAIN8")) { // memset
        if (regs.rdx > 1024 * 1024) throw std::runtime_error("memset_limit");
        // One checked write validates the entire range before touching any page.
        const std::vector<uint8_t> bytes(regs.rdx, static_cast<uint8_t>(regs.rsi));
        if (memory.write(regs.rdi, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("memset_write_denied");
        engine.set_rax(thread, regs.rdi);
    } else if (libc_function_binding(b, trap, "YaHc3GS7y7g")) { // _Mtx_init
        if (regs.rsi != 2) throw std::runtime_error("unsupported_mutex_type");
        if (mutexes.size() >= capacity) throw std::runtime_error("mutex_limit");
        mutexes.reserve(capacity);
        const uint64_t handle = mutexes.size() + 1;
        if (memory.write(regs.rdi, std::bit_cast<Word>(handle)) != cpu::CopyResult::ok)
            throw std::runtime_error("mutex_write_denied");
        mutexes.push_back(2);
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
