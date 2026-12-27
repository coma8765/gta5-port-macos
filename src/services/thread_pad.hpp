#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <bit>
#include <cstring>

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1731-L2812
inline constexpr auto thread_pad_construct_nid = "dGYo9mE8K2A";
inline constexpr auto thread_pad_launch_nid = "xZqiZvmcp9k";
inline constexpr auto thread_pad_release_nid = "a-z7wxuYO2E";
inline constexpr auto thread_pad_destroy_nid = "gjLRZgfb3i0";

// _Thrd_id returns the current guest pthread identity. The runtime
// installs a distinct self-pointer at FS for the main and worker contexts.
// https://github.com/boykopovar/AnyPS5/blob/main/docs/dev/debt/libc.md
inline constexpr auto thread_join_nid = "YvmY5Jf0VYU";
inline bool thread_join_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_join_nid);
}
inline constexpr auto thread_id_nid = "np6xXcXEnXE";
inline bool thread_id_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_id_nid);
}
inline uint64_t current_thread_id(cpu::GuestMemory& memory, uint64_t fs) {
    std::array<uint8_t, 8> bytes{};
    if (!fs || memory.read(fs, bytes) != cpu::CopyResult::ok || std::bit_cast<uint64_t>(bytes) != fs)
        throw std::runtime_error("invalid_thread_self");
    return fs;
}

inline bool thread_pad_construct_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_pad_construct_nid);
}
inline bool thread_pad_launch_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_pad_launch_nid);
}
inline bool thread_pad_release_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_pad_release_nid);
}
inline bool thread_pad_destroy_binding(const loader::Binding& b, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(b, trap, thread_pad_destroy_nid);
}

// Model a single live std::_Pad per session, not the lifetime of its worker.
// Layout inferred from public implementations, not measured on PS5. Preserve
// the caller's vptr, tail padding and derived object starting at +32.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libc/src/Threads.cpp#L629-L734
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/docs/dev/debt/libc.md#L385
// https://github.com/ganboing/crt.vc12/blob/f1d47126/src/thr/xthread#L159-L200
class ThreadPad {
    static_assert(std::endian::native == std::endian::little);
    using Block = std::array<uint8_t, 32>;
    enum class Phase { idle, locked, waiting, signalled, resumed };
    Phase phase_{Phase::idle};
    uint64_t address_{}, child_{}, output_{};
    // Private tokens valid only for this pad and generation. They are never
    // dereferenced or used as native mutexes, conditions or thread handles.
    uint64_t condition_{}, mutex_{};

    static uint64_t word(const Block& bytes, size_t offset) {
        uint64_t value;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    static Block read(cpu::GuestMemory& memory, uint64_t pad) {
        Block bytes;
        if (!pad || pad % 8 || pad > UINT64_MAX - 31 ||
            memory.read(pad, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_unreadable");
        return bytes;
    }

    static uint64_t slot(cpu::GuestMemory& memory, uint64_t address) {
        std::array<uint8_t, 8> bytes;
        if (!address || address % 8 || memory.read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_invalid_slot");
        return std::bit_cast<uint64_t>(bytes);
    }

    Block checked(cpu::GuestMemory& memory, uint64_t pad) const {
        if (!active() || pad != address_) throw std::runtime_error("thread_pad_wrong_owner");
        auto bytes = read(memory, pad);
        const bool started = released() || phase_ == Phase::resumed;
        if (word(bytes, 8) != condition_ || word(bytes, 16) != mutex_ || bytes[24] != started)
            throw std::runtime_error("thread_pad_corrupt");
        return bytes;
    }

public:
    bool active() const { return phase_ != Phase::idle; }
    bool waiting() const { return phase_ == Phase::waiting; }
    bool released() const { return phase_ == Phase::signalled; }

    void construct(cpu::GuestMemory& memory, uint64_t pad) {
        if (active() || mutex_ > UINT64_MAX - 2) throw std::runtime_error("thread_pad_busy");
        auto bytes = read(memory, pad);
        const uint64_t condition = mutex_ + 1, mutex = mutex_ + 2;
        std::memcpy(bytes.data() + 8, &condition, 8);
        std::memcpy(bytes.data() + 16, &mutex, 8);
        bytes[24] = 0;
        if (memory.write(pad + 8, {bytes.data() + 8, 17}) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_unwritable");
        condition_ = condition;
        mutex_ = mutex;
        address_ = pad;
        phase_ = Phase::locked;
    }

    // Resolve the guest vtable before the scheduler publishes a handle.
    // The scheduler must independently verify executable ownership.
    uint64_t launch_entry(cpu::GuestMemory& memory, uint64_t pad, uint64_t output) const {
        if (phase_ != Phase::locked) throw std::runtime_error("thread_pad_invalid_launch");
        const auto bytes = checked(memory, pad);
        const auto vtable = word(bytes, 0);
        if ((output >= pad && output - pad < bytes.size()) || output == vtable ||
            (vtable >= pad && vtable - pad < bytes.size()))
            throw std::runtime_error("thread_pad_overlap");
        const auto entry = slot(memory, vtable);
        if (!entry) throw std::runtime_error("thread_pad_invalid_entry");
        slot(memory, output);
        return entry;
    }

    // RDI = this, RSI = pthread**. The scheduler reserves an actual child
    // first. It validates the executable target before publishing the handle,
    // then runs _Go(this) while the parent waits. The entry is for the
    // scheduler only. _Launch itself returns void after finish_launch.
    uint64_t begin_launch(cpu::GuestMemory& memory, uint64_t pad, uint64_t output,
                          uint64_t child, uint64_t expected_entry) {
        if (phase_ != Phase::locked || !child) throw std::runtime_error("thread_pad_invalid_launch");
        const auto entry = launch_entry(memory, pad, output);
        if (entry != expected_entry) throw std::runtime_error("thread_pad_invalid_entry");
        if (memory.write(output, std::bit_cast<std::array<uint8_t, 8>>(child)) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_output_unwritable");
        child_ = child;
        output_ = output;
        phase_ = Phase::waiting;
        return entry;
    }

    // Only the child may signal, after moving its callable to local storage.
    // The parent must reacquire the mutex before destroying the pad.
    void child_release(cpu::GuestMemory& memory, uint64_t pad, uint64_t child) {
        if (!waiting() || child != child_) throw std::runtime_error("thread_pad_invalid_release");
        checked(memory, pad);
        if (slot(memory, output_) != child_) throw std::runtime_error("thread_pad_output_changed");
        if (memory.write(pad + 24, std::array<uint8_t, 1>{1}) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_unwritable");
        phase_ = Phase::signalled;
    }

    void finish_launch(cpu::GuestMemory& memory, uint64_t pad) {
        if (!released()) throw std::runtime_error("thread_pad_not_released");
        checked(memory, pad);
        if (slot(memory, output_) != child_) throw std::runtime_error("thread_pad_output_changed");
        phase_ = Phase::resumed;
    }

    void destroy(cpu::GuestMemory& memory, uint64_t pad) {
        if (phase_ != Phase::locked && phase_ != Phase::resumed)
            throw std::runtime_error("thread_pad_invalid_destroy");
        checked(memory, pad);
        if (memory.write(pad + 8, std::array<uint8_t, 16>{}) != cpu::CopyResult::ok)
            throw std::runtime_error("thread_pad_unwritable");
        address_ = child_ = output_ = 0;
        phase_ = Phase::idle;
    }
};
}
