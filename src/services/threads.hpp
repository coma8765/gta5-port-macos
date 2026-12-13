#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <optional>

namespace ps5::services {
// https://github.com/zecoxao/sce_symbols/blob/2883963a0a514ba6e77407a08ef4730a65e88254/aerolib.csv
inline constexpr auto thread_attr_init_nid = "nsYoNRywwNg";
inline constexpr auto thread_attr_stack_nid = "UTXzJbWhhTE";
inline constexpr auto thread_attr_destroy_nid = "62KCwEMmzcM";
inline constexpr auto thread_create_nid = "6UgtwV+0zb4";
inline constexpr uint32_t thread_eagain = 0x80020023u;

inline bool thread_attr_init_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", thread_attr_init_nid);
}

inline bool thread_attr_stack_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", thread_attr_stack_nid);
}

inline bool thread_attr_destroy_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", thread_attr_destroy_nid);
}

inline bool thread_create_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", thread_create_nid);
}

// Single-thread offline profile. The caller pins RW slots and an executable
// entry point. One live attribute per session, represented by an opaque
// pointer-sized token. No host pointers or native thread objects are exposed.
// AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1:
// core/libs/SceTypes.hpp:197, prx/libkernel/Pthread/src/Attr.cpp:53-75,99-108
// and Thread.cpp:73,1424-1441 (32-byte name bound and five-argument ABI).
class Threads {
    using Word = std::array<uint8_t, 8>;
    static_assert(std::endian::native == std::endian::little);
    uint64_t slot_{}, generation_{};
    std::optional<uint64_t> requested_;

    void validate(cpu::GuestMemory& memory, uint64_t slot) const {
        Word bytes{};
        if (!slot || slot != slot_ || memory.read(slot, bytes) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(bytes) != generation_)
            throw std::runtime_error("invalid_thread_attribute");
    }

public:
    std::optional<uint64_t> stack_size() const { return requested_; }

    uint32_t attr_init(cpu::GuestMemory& memory, uint64_t slot) {
        if (slot_ || generation_ == UINT64_MAX)
            throw std::runtime_error("thread_attribute_limit");
        const auto token = std::bit_cast<Word>(generation_ + 1);
        if (!slot || memory.write(slot, token) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_attribute_unwritable");
        ++generation_;
        slot_ = slot;
        return 0;
    }

    uint32_t attr_stack(cpu::GuestMemory& memory, uint64_t slot, uint64_t size) {
        validate(memory, slot);
        if (size != 262144) throw std::runtime_error("unsupported_thread_stack_size");
        requested_ = size;
        return 0;
    }

    uint32_t attr_destroy(cpu::GuestMemory& memory, uint64_t slot) {
        validate(memory, slot);
        if (memory.write(slot, Word{}) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_attribute_unwritable");
        slot_ = 0;
        requested_.reset();
        return 0;
    }

    // The guest's sole runnable slot is occupied by its main thread. Capacity
    // exhaustion publishes no thread handle and never enters the callback.
    // https://www.man7.org/linux/man-pages/man3/pthread_create.3p.html
    // https://github.com/ymatrix1/PortPS5/blob/aa7d6da4759b3e9d5da8c1e580bf7b3ec3739725/core/libs/prx/libkernel/Pthread/src/Thread.cpp#L221-L252
    uint32_t create(cpu::GuestMemory& memory, uint64_t output, uint64_t slot,
                    uint64_t entry, uint64_t arg, uint64_t name) const {
        validate(memory, slot);
        if (!requested_ || !entry || arg || !name)
            throw std::runtime_error("unsupported_thread_configuration");
        Word unused{};
        if (!output || (output > slot ? output - slot : slot - output) < sizeof(Word) ||
            memory.read(output, unused) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_thread_output");
        for (uint64_t i = 0; i < 32; ++i) {
            std::array<uint8_t, 1> byte{};
            if (name > UINT64_MAX - i || memory.read(name + i, byte) != cpu::CopyResult::ok)
                throw std::runtime_error("thread_name_unreadable");
            if (!byte[0]) return thread_eagain;
        }
        throw std::runtime_error("thread_name_unterminated");
    }
};
}
