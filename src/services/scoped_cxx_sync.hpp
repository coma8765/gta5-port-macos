#pragma once
#include "ps5/cpu.hpp"
#include "services/scoped_posix.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <string_view>
#include <vector>

namespace ps5::services {
inline constexpr auto mutex_init_nid = "YaHc3GS7y7g";
inline constexpr auto mutex_destroy_nid = "5Lf51jvohTQ";
inline constexpr auto mutex_lock_nid = "iS4aWbUonl0";
inline constexpr auto mutex_unlock_nid = "gTuXQwP9rrs";
inline constexpr std::string_view mutex_try_nid = "k6pGNMwJB08", timed_condition_nid = "McaImWKXong",
                                  thread_sleep_nid = "jfRI3snge3o";

// AnyPS5 libc/include/Api.hpp and src/Threads.cpp. Xtime uses two signed
// 64-bit fields, including the nanoseconds. Convert the absolute realtime
// instant once, before releasing the mutex or suspending the caller.
inline std::chrono::steady_clock::time_point scoped_xtime(cpu::GuestMemory& m, uint64_t at) {
    std::array<uint8_t,16> bytes{};
    if (!at || at > UINT64_MAX - 15 || m.read(at, bytes) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_cxx_xtime");
    const auto [sec, ns] = std::bit_cast<std::array<int64_t,2>>(bytes);
    constexpr int64_t billion = 1'000'000'000;
    const auto target = __int128(sec) * billion + ns;
    if (target < __int128(INT64_MIN) * billion || target >= (__int128(INT64_MAX) + 1) * billion)
        throw std::runtime_error("invalid_cxx_xtime");
    timespec real{};
    if (GuestClock::read(CLOCK_REALTIME, &real)) throw std::runtime_error("clock_unavailable");
    const auto now = GuestClock::steady_now();
    const auto delta = target - (__int128(real.tv_sec) * billion + real.tv_nsec);
    if (delta <= 0) return now;
    const auto limit = std::chrono::steady_clock::time_point::max();
    if (delta >= std::chrono::duration_cast<std::chrono::nanoseconds>(limit - now).count()) return limit;
    return now + std::chrono::nanoseconds(int64_t(delta));
}

// ps5rs 6122a08e libc.txt. Dinkumware void** exports followed by
// _Locksyslock and _Unlocksyslock, which take no arguments.
inline constexpr std::array<std::string_view, 12> scoped_cxx_sync_nids{
    "0uuqgRz9qfo", mutex_destroy_nid, "7yMFgcS8EPA", "SreZybSRWpU", "VsP3daJgmVA",
    mutex_init_nid, mutex_unlock_nid, mutex_lock_nid, "tgioGpKtmbE", "vEaqE-7IZYc",
    "kALvdgEv5ME", "9nf8joUTSaQ"
};

// AnyPS5 7251c7a8 libc/src/Threads.cpp:112-122,209-310,382-465,494-501.
// Retain the scoped ABI's slot-bound tokens. Each session owns its table
// and never recycles a token, including after destruction.
class ScopedCxxSync {
    using Word = std::array<uint8_t, 8>;
    struct Object {
        uint64_t token;
        bool condition, recursive;
        uint64_t owner{};
        uint32_t depth{};
    };
    struct Pending {
        uint64_t fs, condition, mutex;
        bool signalled{};
        std::optional<std::chrono::steady_clock::time_point> deadline{};
        bool expired() const { return !signalled && deadline && GuestClock::steady_now() >= *deadline; }
    };
    static constexpr uint64_t limit = 1ull << 47;
    static constexpr uint64_t destroyed = 0x420000000000ull;
    uint64_t next = destroyed + 8;
    std::map<uint64_t, Object> objects;
    std::vector<Pending> pending;
    // RuntimeSupport.cpp:82,410-416 uses one recursive mutex per process.
    // Token zero is private to this lock and never assigned to a guest slot.
    Object system_lock{0, false, true};

    static uint64_t load(cpu::GuestMemory& m, uint64_t slot) {
        Word bytes{};
        if (!slot || slot % 8 || slot > limit - 8 || m.read(slot, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_cxx_read");
        return std::bit_cast<uint64_t>(bytes);
    }
    static void store(cpu::GuestMemory& m, uint64_t slot, uint64_t token) {
        if (!slot || slot % 8 || slot > limit - 8 ||
            m.write(slot, std::bit_cast<Word>(token)) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_cxx_write");
    }
    Object& resolve(uint64_t slot, uint64_t token, bool condition) {
        auto it = objects.find(slot);
        if (it == objects.end() || it->second.token != token || it->second.condition != condition)
            throw std::runtime_error(condition ? "invalid_scoped_condition" : "invalid_scoped_mutex");
        return it->second;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(next, objects, pending, system_lock); }

    bool condition_signalled(uint64_t fs) const {
        const auto it = std::ranges::find(pending, fs, &Pending::fs);
        return it != pending.end() && it->signalled;
    }
    auto condition_deadline(uint64_t fs) const {
        const auto it = std::ranges::find(pending, fs, &Pending::fs);
        return it == pending.end() ? std::nullopt : it->deadline;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r, uint64_t fs) {
        const auto& [signal, destroy_mutex, destroy_cond, init_cond, broadcast,
                     init_mutex, unlock, lock, init_named, wait, sys_lock, sys_unlock] = scoped_cxx_sync_nids;
        if (nid == init_mutex || nid == init_named || nid == init_cond) {
            // _Mtx_init_with_name ignores its third argument.
            const bool condition = nid == init_cond;
            const auto type = uint32_t(r.rsi);
            if (!condition && type != 1 && type != 2 && type != 0x101 && type != 0x102)
                throw std::runtime_error("unsupported_scoped_mutex_type");
            if (objects.contains(r.rdi))
                throw std::runtime_error(condition ? "invalid_scoped_condition_init" : "invalid_scoped_mutex_init");
            if (objects.size() >= 4096 || next > UINT64_MAX - 8) {
                store(m, r.rdi, 0);
                return 1;
            }
            objects.emplace(r.rdi, Object{next, condition, !condition && (type & 0x100)});
            try { store(m, r.rdi, next); }
            catch (...) { objects.erase(r.rdi); throw; }
            next += 8;
            return 0;
        }
        const bool system = nid == sys_lock || nid == sys_unlock;
        const bool waiting = nid == wait || nid == timed_condition_nid;
        const bool attempt = nid == mutex_try_nid;
        if (!system && nid != signal && nid != broadcast && nid != destroy_cond && nid != destroy_mutex &&
            nid != lock && nid != unlock && !waiting && !attempt)
            throw std::runtime_error("unsupported_cxx_sync");
        auto token = system ? system_lock.token : load(m, r.rdi);
        if (attempt) {
            // _Mtx_trylock lazily initializes a zero slot as nonrecursive.
            if (!token && !objects.contains(r.rdi)) {
                if (auto error = dispatch(init_mutex, m, {.rdi=r.rdi, .rsi=1}, fs)) return error;
                token = objects.at(r.rdi).token;
            }
            auto it = objects.find(r.rdi);
            if (it == objects.end() || it->second.token != token || it->second.condition) return 4;
        }
        if (nid == destroy_cond || nid == destroy_mutex) {
            if (!token || (nid == destroy_mutex && token == destroyed)) return r.rax;
            if (resolve(r.rdi, token, nid == destroy_cond).depth)
                throw std::runtime_error("scoped_mutex_locked");
            if (std::ranges::any_of(pending, [&](auto& p) {
                    return p.mutex == token || p.condition == token;
                })) throw std::runtime_error("cxx_sync_in_use");
            store(m, r.rdi, nid == destroy_mutex ? destroyed : 0);
            objects.erase(r.rdi);
            return r.rax; // void
        }
        if (nid == signal || nid == broadcast) {
            resolve(r.rdi, token, true);
            for (auto& p : pending) {
                if (p.condition != token || p.signalled || p.expired()) continue;
                p.signalled = true;
                if (nid == signal) break;
            }
            return 0;
        }
        if (waiting) resolve(r.rdi, token, true);
        const auto mutex = waiting ? load(m, r.rsi) : token;
        auto& obj = system ? system_lock : resolve(waiting ? r.rsi : r.rdi, mutex, false);
        if (nid == unlock || nid == sys_unlock) {
            if (system && (!obj.depth || obj.owner != fs))
                throw std::runtime_error("invalid_scoped_syslock_unlock");
            if (obj.depth && obj.owner == fs && !--obj.depth) obj.owner = 0;
            return system ? r.rax : 0;
        }
        const uint64_t condition = waiting ? token : 0;
        const auto p = std::ranges::find(pending, fs, &Pending::fs);
        bool timed_out = false;
        if (p != pending.end()) {
            if (p->condition != condition || p->mutex != mutex ||
                p->deadline.has_value() != (nid == timed_condition_nid))
                throw std::runtime_error("changed_cxx_sync_wait");
            timed_out = p->expired();
            if ((waiting && !p->signalled && !timed_out) || obj.depth) throw std::runtime_error("scoped_lock_wait");
            pending.erase(p);
        } else {
            const auto deadline = nid == timed_condition_nid ? std::optional{scoped_xtime(m, r.rdx)} : std::nullopt;
            // The C++ ABI treats foreign and multiply locked waits as no-ops.
            if (waiting && (obj.owner != fs || obj.depth != 1)) return 0;
            if (!waiting && obj.depth && obj.owner == fs) {
                if (!obj.recursive) return 3;
                if (obj.depth == INT32_MAX) throw std::runtime_error("cxx_sync_recursion_limit");
            } else if (waiting || obj.depth) {
                if (attempt) return 3;
                if (pending.size() >= scoped_worker_limit + 1) throw std::runtime_error("cxx_sync_wait_limit");
                pending.push_back({fs, condition, mutex, false, deadline});
                if (!waiting) throw std::runtime_error("scoped_lock_wait");
                obj.owner = 0;
                obj.depth = 0;
                throw std::runtime_error("scoped_cond_release");
            }
        }
        obj.owner = fs;
        ++obj.depth;
        return system ? r.rax : timed_out ? 2 : 0;
    }
};
}
