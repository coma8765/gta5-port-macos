#pragma once
#include "services/guest_clock.hpp"

#include "ps5/cpu.hpp"
#include "services/counter.hpp"

#include <bit>
#include <map>
#include <string_view>

namespace ps5::services {
// libkernel.prx / libkernel only. NIDs from claimore22/ps5rs 6122a08e,
// data/stubs/by_library/libkernel.txt. Reuse the existing counter identities.
// libScePosix.txt, same revision. Keep the kernel key operation order.
inline constexpr std::array<std::string_view, 4> scoped_posix_key_nids{
    "mqULNdimTn0", "6BpEZuDT7YI", "0-KXaS70xy4", "WrOLvHU0yQM"
};
inline constexpr std::array<std::string_view, 2> scoped_posix_sched_nids{
    "Xs9hdiD7sAA", "FIs3-UQT9sg" // pthread_setschedparam, pthread_getschedparam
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
    friend struct Batch1;
    using Sample = Counter::Time (*)();
    // Pthread/include/Pthread.hpp DEFAULT_THREAD_AFFINITY and GuestCpuFromHost.
    static constexpr uint64_t process_mask = 0x1fff;
    struct Thread {
        uint32_t tid;
        uint64_t affinity;
        int32_t policy = 1, priority = 700;
        std::array<uint64_t, 512> values{};
    };
    const uint64_t main_fs;
    uint64_t current_fs;
    std::map<uint64_t, Thread> threads;
    uint32_t next_tid = 100001;
    const Sample sample;
    Counter::Time origin;

    // Pthread/src/Tsd.cpp: keys belong to the session, values to each FS.
    // Clearing a deleted key across all threads prevents stale values on reuse.
    struct Key { bool used{}; uint64_t destructor{}; };
    std::array<Key, 512> keys{};

public:
    // Retiring a guest thread removes its name along with its scheduling
    // and key records. No host thread metadata is changed.
    struct Metadata {
        std::map<uint64_t, std::array<uint8_t, 32>> names;
        std::array<uint8_t, 8> uuid_node{};
        uint64_t uuid_time{};
        uint32_t gpo{};
    } metadata;

    template<class A> void checkpoint(A& ar) {
        // Preserve legacy archives when no optional state exists.
        // UINT64_MAX cannot be a mapped guest thread FS base.
        auto tag = metadata.names.empty() && !metadata.uuid_time && !metadata.gpo ? current_fs : UINT64_MAX;
        ar(tag);
        if (tag == UINT64_MAX) ar(current_fs, metadata);
        else { current_fs = tag; metadata = {}; }
        ar(threads, next_tid, origin, keys);
        if (!threads.contains(main_fs) || !threads.contains(current_fs))
            throw std::runtime_error("checkpoint_kernel_thread");
        for (const auto& [fs, name] : metadata.names)
            if (!threads.contains(fs) || name.back()) throw std::runtime_error("checkpoint_kernel_name");
        if (metadata.uuid_time >= (uint64_t{1} << 60)) throw std::runtime_error("checkpoint_kernel_uuid");
    }

    static constexpr uint64_t clip_affinity(uint64_t mask) { return mask & process_mask; }

    // Construct once per session. An injected time source must be monotonic.
    explicit FallbackKernel(Sample now = nullptr, uint64_t thread_identity = 0)
        : main_fs(thread_identity), current_fs(thread_identity),
          sample(now ? now : +[]() -> Counter::Time { return GuestClock::steady_now(); }),
          origin(sample()) {
        threads.emplace(main_fs, Thread{100000, process_mask});
    }

    // Pthread/include/Pthread.hpp:136 and Pthread/src/Thread.cpp:681-699.
    // Without explicit attributes, copy the creating thread's mask and scheduling state.
    void register_thread(uint64_t fs, int32_t policy = 0, int32_t priority = 0, uint64_t selected = 0) {
        if (!fs || threads.contains(fs)) throw std::runtime_error("invalid_kernel_thread");
        if (next_tid > INT32_MAX) throw std::runtime_error("kernel_tid_exhausted");
        const auto& parent = threads.at(current_fs);
        threads.emplace(fs, Thread{next_tid, selected ? selected : parent.affinity, policy ? policy : parent.policy,
                                   policy ? priority : parent.priority});
        ++next_tid;
    }

    void select_thread(uint64_t fs) {
        if (!threads.contains(fs)) throw std::runtime_error("invalid_kernel_thread");
        current_fs = fs;
    }

    bool registered(uint64_t fs) const { return threads.contains(fs); }

    uint64_t elapsed_ns() const {
        const auto now = sample();
        if (now <= origin) return 0;
        return uint64_t(now.time_since_epoch().count()) - uint64_t(origin.time_since_epoch().count());
    }

    void retire_thread(uint64_t fs) {
        auto it = threads.find(fs);
        if (fs == main_fs || it == threads.end()) throw std::runtime_error("invalid_kernel_thread");
        // A guest destructor needs a guest callback lane. Stop with all state
        // intact so that a live destructor is never silently skipped.
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i].used && keys[i].destructor && it->second.values[i])
                throw std::runtime_error("unsupported_thread_key_destructor");
        threads.erase(it);
        metadata.names.erase(fs);
        if (current_fs == fs) current_fs = main_fs;
    }

    // AnyPS5 7251c7a8 Pthread/Posix/Thread.cpp:32-42,272-310,547-552.
    // Scheduling parameters are guest metadata. Preserve POSIX copy order
    // and return positive errno values without changing host priorities.
    uint64_t posix_sched(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                         bool kernel_order = false) {
        const auto& [set, get] = scoped_posix_sched_nids;
        if (nid != set && nid != get) throw std::runtime_error("unsupported_posix_sched");
        if (!r.rdx || (nid == get && !r.rsi)) return 22;
        if (nid == set) {
            std::array<uint8_t, 4> bytes;
            if (r.rdx > UINT64_MAX - 3 || memory.read(r.rdx, bytes) != cpu::CopyResult::ok) return 14;
            const auto policy = int32_t(r.rsi);
            const auto priority = std::bit_cast<int32_t>(bytes);
            if (!r.rdi || (policy != 1 && policy != 3) ||
                !((priority >= 256 && priority <= 767) || (priority >= 896 && priority <= 959))) return 22;
            auto it = threads.find(r.rdi);
            if (it == threads.end()) return 3;
            it->second.policy = policy;
            it->second.priority = priority;
            return 0;
        }
        auto it = threads.find(r.rdi);
        if (!r.rdi || it == threads.end()) return 3;
        auto store = [&](uint64_t address, int32_t value) {
            return address <= UINT64_MAX - 3 &&
                   memory.write(address, std::bit_cast<std::array<uint8_t, 4>>(value)) == cpu::CopyResult::ok;
        };
        // The kernel getter copies the priority before the policy. Its
        // POSIX wrapper reverses that order, observable on a late fault.
        if (kernel_order) return store(r.rdx, it->second.priority) && store(r.rsi, it->second.policy) ? 0 : 14;
        return store(r.rsi, it->second.policy) && store(r.rdx, it->second.priority) ? 0 : 14;
    }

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
        if (nid == scoped_tid_nid) return threads.at(current_fs).tid;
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
        if (nid == "4J2sUJmuHZQ") return elapsed_ns() / 1000;
        if (nid == "g0VTBxfJyu0") return std::countr_zero(threads.at(current_fs).affinity);
        // Pthread/src/Thread.cpp scePthread{Set,Get}affinity. No host scheduling changes.
        if (nid == scoped_set_affinity || nid == scoped_get_affinity) {
            if (!r.rdi || !r.rsi) return 0x80020016;
            auto it = threads.find(r.rdi);
            if (it == threads.end()) return 0x80020003;
            auto& affinity = it->second.affinity;
            if (nid == scoped_set_affinity) {
                const auto mask = clip_affinity(r.rsi);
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
                keys[i] = {true, r.rsi};
                return 0;
            }
            return exhausted;
        }
        const auto index = uint32_t(r.rdi) - 1u;
        const bool live = index < keys.size() && keys[index].used;
        if (nid == fallback_kernel_nids[6]) return live ? threads.at(current_fs).values[index] : 0;
        if (nid == fallback_kernel_nids[5] || nid == fallback_kernel_nids[7]) {
            if (!live) return invalid;
            if (nid == fallback_kernel_nids[5]) {
                keys[index] = {};
                for (auto& thread : threads) thread.second.values[index] = 0;
            } else threads.at(current_fs).values[index] = r.rsi;
            return 0;
        }
        throw std::runtime_error("unsupported_fallback_kernel");
    }
};
}
