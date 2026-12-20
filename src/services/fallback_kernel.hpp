#pragma once

#include "ps5/cpu.hpp"
#include "services/counter.hpp"

#include <bit>
#include <string_view>

namespace ps5::services {
// libkernel.prx / libkernel only. NIDs from claimore22/ps5rs 6122a08e,
// data/stubs/by_library/libkernel.txt. Reuse the existing counter identities.
// libScePosix.txt, same revision. Keep the kernel key operation order.
inline constexpr std::array<std::string_view, 4> scoped_posix_key_nids{
    "mqULNdimTn0", "6BpEZuDT7YI", "0-KXaS70xy4", "WrOLvHU0yQM"
};
inline constexpr std::array<std::string_view, 3> scoped_aio_nids{
    "nu4a0-arQis", "vYU8P9Td2Zo", "9WK-vhNXimw"
};
inline constexpr std::string_view scoped_set_affinity = "bt3CTBKmGyI", scoped_get_affinity = "rcrVFJsQWRY";
inline constexpr std::string_view scoped_tid_nid = "EI-5-jlq2dE";
inline constexpr std::array<std::string_view, 8> fallback_kernel_nids{
    "4J2sUJmuHZQ", counter_nid, counter_frequency_nid, "g0VTBxfJyu0",
    "geDaqgH9lTg", "PrdHuuDekhY", "eoht7mQOCmo", "+BzXYkqYeLE"
};

// AnyPS5 7251c7a8 core/libs/prx/libkernel/Time/Time.cpp:366-379,
// System/src/Process.cpp:1061-1083. Map serialized execution lane zero
// to the first allowed guest CPU. Never query the host processor, PID or wall clock.
class FallbackKernel {
    using Sample = Counter::Time (*)();
    // Pthread/include/Pthread.hpp DEFAULT_THREAD_AFFINITY and GuestCpuFromHost.
    static constexpr uint64_t process_mask = 0x1fff;
    uint64_t affinity = process_mask;
    const uint64_t self;
    const Sample sample;
    const Counter::Time origin;

    // AnyPS5 7251c7a8 libkernel/Pthread/src/Tsd.cpp:91-135.
    // The scoped session owns exactly one guest thread. Clear its value
    // on key reuse. Keep destructor addresses opaque until a guest exit
    // path exists. A diagnostic stop never invokes a guest destructor.
    struct Key { bool used{}; uint64_t destructor{}, value{}; };
    std::array<Key, 512> keys{};

public:
    // Construct once per session. An injected time source must be monotonic.
    explicit FallbackKernel(Sample now = nullptr, uint64_t thread_identity = 0)
        : self(thread_identity), sample(now ? now : +[]() -> Counter::Time { return Counter::Clock::now(); }),
          origin(sample()) {}

    // AnyPS5 7251c7a8 libkernel/Pthread/Posix/Tsd.cpp shares kernel keys.
    // Only status results use errno conversion. A pointer can have any bits.
    uint64_t posix_key(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        for (size_t i = 0; i < scoped_posix_key_nids.size(); ++i) {
            if (nid != scoped_posix_key_nids[i]) continue;
            if (!i && !r.rdi) return 22;
            const auto result = dispatch(fallback_kernel_nids[4 + i], memory, r);
            return i == 2 ? result : result & 0xffffu;
        }
        throw std::runtime_error("unsupported_posix_key");
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        // AnyPS5 7251c7a8 Pthread/include/Pthread.hpp nextThreadId and
        // Pthread/src/Thread.cpp scePthreadGetthreadid. Only the initial
        // thread exists in this session. This is distinct from its FS token.
        if (nid == scoped_tid_nid) return 100000;
        // AnyPS5 7251c7a8 libkernel/Aio/src/Aio.cpp:353-375. Initialization
        // consumes no state. Request submission has a separate ABI.
        if (nid == scoped_aio_nids[1]) return 0;
        if (nid == scoped_aio_nids[0] || nid == scoped_aio_nids[2]) {
            if (!r.rdi) throw std::runtime_error("null_aio_param");
            auto store = [&](const auto& words) {
                auto bytes = std::bit_cast<std::array<uint8_t, sizeof(words)>>(words);
                return r.rdi <= UINT64_MAX - (bytes.size() - 1) &&
                       memory.write(r.rdi, bytes) == cpu::CopyResult::ok;
            };
            if (nid == scoped_aio_nids[0]) {
                constexpr uint32_t split = 1u << 20;
                constexpr std::array<uint32_t, 15> defaults{
                    32, 32, 1, split, split, 32, 32, 1, split, split, 32, 32, 0, 0, 0};
                if (!store(defaults)) throw std::runtime_error("aio_param_write_denied");
                return 0;
            }
            const std::array words{uint32_t(r.rsi), uint32_t(r.rdx), uint32_t(r.rcx),
                                   uint32_t(r.r8), uint32_t(r.r9)};
            const auto& [window, delayed, enabled, size, chunk] = words;
            if (window > 128 || delayed > 128 || enabled > 1 ||
                (enabled && (!size || size > 0x1000000 || !chunk || chunk > 0x1000000)))
                return 0x80020016;
            return store(words) ? 0 : 0x8002000e;
        }
        if (nid == counter_frequency_nid) return Counter::frequency();
        if (nid == counter_nid) return Counter(origin).read(sample());
        if (nid == "4J2sUJmuHZQ") {
            const auto now = sample();
            if (now <= origin) return 0;
            const auto ns = uint64_t(now.time_since_epoch().count()) -
                            uint64_t(origin.time_since_epoch().count());
            return ns / 1000;
        }
        if (nid == "g0VTBxfJyu0") return std::countr_zero(affinity);
        // Pthread/src/Thread.cpp scePthread{Set,Get}affinity. Only the initial
        // guest thread is registered. No host scheduling state is changed.
        if (nid == scoped_set_affinity || nid == scoped_get_affinity) {
            if (!r.rdi || !r.rsi) return 0x80020016;
            if (r.rdi != self) return 0x80020003;
            if (nid == scoped_set_affinity) {
                const auto mask = r.rsi & process_mask;
                if (!mask) return 0x80020016;
                affinity = mask;
                return 0;
            }
            const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(affinity);
            return r.rsi <= UINT64_MAX - 7 && memory.write(r.rsi, bytes) == cpu::CopyResult::ok
                ? 0 : 0x8002000e;
        }
        constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x80020023;
        if (nid == fallback_kernel_nids[4]) {
            for (uint32_t i = 0; i < keys.size(); ++i) {
                if (keys[i].used) continue;
                const auto encoded = std::bit_cast<std::array<uint8_t, 4>>(uint32_t(i + 1));
                if (!r.rdi || r.rdi > UINT64_MAX - 3 ||
                    memory.write(r.rdi, encoded) != cpu::CopyResult::ok) return fault;
                keys[i] = {true, r.rsi, 0};
                return 0;
            }
            return exhausted;
        }
        const auto index = uint32_t(r.rdi) - 1u;
        const bool live = index < keys.size() && keys[index].used;
        if (nid == fallback_kernel_nids[6]) return live ? keys[index].value : 0;
        if (nid == fallback_kernel_nids[5] || nid == fallback_kernel_nids[7]) {
            if (!live) return invalid;
            if (nid == fallback_kernel_nids[5]) keys[index] = {};
            else keys[index].value = r.rsi;
            return 0;
        }
        throw std::runtime_error("unsupported_fallback_kernel");
    }
};
}
