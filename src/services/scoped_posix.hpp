#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <bit>
#include <ctime>
#include <chrono>
#include <optional>
#include <map>
#include <vector>
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libScePosix.txt.
// libkernel.prx / libkernel / libScePosix, not the scePthread exports.
inline constexpr unsigned scoped_worker_limit = 64;
namespace scoped_posix {
inline constexpr std::string_view thread_self = "EotR8a3ASf4";
inline constexpr std::string_view attr_init = "dQHWEsJtoE4", attr_type = "mDmgMOGVUqg",
    attr_protocol = "5txKfcMUAok", attr_destroy = "HF7lK46xzjY",
    mutex_init = "ttHNfU+qDBU", mutex_lock = "7H0iTOciTLo", mutex_try = "K-jXhbt2gn4",
    mutex_unlock = "2Z+PpY6CaJg", mutex_destroy = "ltCfaGr2JGE",
    rw_init = "ytQULN-nhL4", rw_read = "iGjsr1WAtI0", rw_write = "sIlRvQqsN2Y",
    rw_unlock = "EgmLo6EWgso", rw_destroy = "1471ajPzxh0",
    condattr_init = "mKoTx03HRWA", condattr_destroy = "dJcuQVn6-Iw",
    cond_init = "0TyVk4MSLt0", cond_destroy = "RXXqi4CtF8w",
    cond_signal = "2MOy+rUfuhQ", cond_broadcast = "mkx2fVhNMsg", cond_wait = "Op8TBGY5KHg",
    cond_timedwait = "27bAgiJmOh0";

// Same revision, data/stubs/by_library/libkernel.txt. These are separate
// library exports even when the underlying operation is shared.
struct Alias { std::string_view kernel, posix; };
inline constexpr std::array aliases{
    Alias{"F8bUHwAG284", attr_init}, Alias{"iMp8QpE+XO4", attr_type},
    Alias{"1FGvU0i9saQ", attr_protocol}, Alias{"smWEktiyyG0", attr_destroy},
    Alias{"cmo1RIYva9o", mutex_init}, Alias{"9UK1vLZQft4", mutex_lock},
    Alias{"upoVrzMHFeE", mutex_try}, Alias{"tn3VlD0hG60", mutex_unlock},
    Alias{"2Of0f+3mhhE", mutex_destroy}, Alias{"aI+OeCz8xrQ", thread_self},
    Alias{"2Tb92quprl0", cond_init}, Alias{"g+PZd2hiacg", cond_destroy},
    Alias{"kDh-NfxgMtE", cond_signal}, Alias{"JGgj7Uvrl+A", cond_broadcast},
    Alias{"WKAXJ4XBPQ4", cond_wait},
    Alias{"m5-2bsNfv7s", condattr_init}, Alias{"waPcxYiR3WA", condattr_destroy}
};
constexpr std::string_view operation(std::string_view nid) {
    for (const auto& alias : aliases)
        if (alias.kernel == nid) return alias.posix;
    return nid;
}
}

inline constexpr auto scoped_posix_nids = [] {
    using namespace scoped_posix;
    return std::array{attr_init, attr_type, attr_protocol, attr_destroy, mutex_init, mutex_lock,
                      mutex_try, mutex_unlock, mutex_destroy, rw_init, rw_read, rw_write, rw_unlock, rw_destroy,
                      thread_self, cond_init, cond_destroy, cond_signal, cond_broadcast, cond_wait, cond_timedwait};
}();

inline constexpr auto scoped_pthread_nids = [] {
    std::array<std::string_view, scoped_posix::aliases.size()> nids{};
    for (size_t i = 0; i < nids.size(); ++i) nids[i] = scoped_posix::aliases[i].kernel;
    return nids;
}();

// ps5rs libScePosix + AnyPS5 7251c7a8 libkernel/Time/Time.cpp:931.
// Publish timeval before the optional timezone, including on a late EFAULT.
inline constexpr std::string_view scoped_gettimeofday_nid = "n88vx3C5nW8";
inline uint32_t scoped_gettimeofday(cpu::GuestMemory& memory, uint64_t tv,
                                    uint64_t zone, uint64_t error_slot) {
    timespec now{};
    if (::clock_gettime(CLOCK_REALTIME, &now)) return UINT32_MAX;
    const std::array<int64_t, 2> time{now.tv_sec, now.tv_nsec / 1000};
    if ((tv && (tv > UINT64_MAX - 15 ||
                memory.write(tv, std::bit_cast<std::array<uint8_t, 16>>(time)) != cpu::CopyResult::ok)) ||
        (zone && (zone > UINT64_MAX - 7 ||
                  memory.write(zone, std::array<uint8_t, 8>{}) != cpu::CopyResult::ok))) {
        if (!error_slot || memory.write(error_slot, std::array<uint8_t, 4>{14}) != cpu::CopyResult::ok)
            throw std::runtime_error("invalid_scoped_errno");
        return UINT32_MAX;
    }
    return 0;
}

// AnyPS5 7251c7a8 System/src/Process.cpp and Pthread/Posix/Thread.cpp.
// Each service trap already yields to the next runnable guest.
inline constexpr std::array<std::string_view, 3> scoped_scheduler_nids{
    "6XG4B33N09g", "CBNtXOoef-E", "m0iS6jNsXds"
};
inline uint32_t scoped_scheduler(std::string_view nid, cpu::GuestMemory& memory,
                                 uint32_t policy, uint64_t error_slot) {
    const auto [yield, maximum, minimum] = scoped_scheduler_nids;
    if (nid == yield) return 0;
    if (nid != maximum && nid != minimum) throw std::runtime_error("invalid_scheduler_call");
    if (policy == 1 || policy == 3) return nid == maximum ? 767 : 256;
    if (memory.write(error_slot, std::bit_cast<std::array<uint8_t, 4>>(uint32_t{22})) != cpu::CopyResult::ok)
        throw std::runtime_error("invalid_scoped_errno");
    return UINT32_MAX;
}

// AnyPS5 7251c7a8, core/libs/prx/libkernel/Pthread/{Posix,src}/{Mutex,Rwlock,Cond}.cpp.
// One instance shared by serialized guest threads. No host locks, guest pointers
// interpreted as host addresses, or priority scheduling. The guest owns an
// eight-byte slot. Its opaque token is valid only at its original address.
class ScopedPosix {
    enum class Kind { attribute, mutex, rwlock, condition, condition_attribute };
    enum Type : uint32_t { error_check = 1, recursive, normal, adaptive };
    enum Error : uint32_t { permission = 1, deadlock = 11, no_memory = 12, fault = 14,
                            busy = 16, invalid = 22, again = 35 };
    struct Attributes {
        Type type = error_check;
        uint32_t protocol{};
    };
    struct Entry {
        Kind kind;
        uint64_t token;
        Attributes attr;
        uint32_t depth{};
        // Depth distinguishes an unlocked entry from the legacy zero identity.
        uint64_t owner{};
        std::map<uint64_t, uint32_t> readers{};
    };
    std::map<uint64_t, Entry> entries;
    using Clock = std::chrono::steady_clock;
    struct Waiter {
        uint64_t self, condition, mutex;
        uint32_t depth;
        bool signalled{};
        std::optional<Clock::time_point> deadline{};
        bool expired() const { return !signalled && deadline && Clock::now() >= *deadline; }
    };
    std::vector<Waiter> waits;
    bool in_use(uint64_t slot) const {
        return std::ranges::any_of(waits, [=](auto& w) { return w.condition == slot || w.mutex == slot; });
    }
    size_t reader_slots{};
    uint64_t next = 0x10000;
    using Word = std::array<uint8_t, 8>;

    static bool read(cpu::GuestMemory& memory, uint64_t slot, uint64_t& value) {
        static_assert(std::endian::native == std::endian::little);
        Word bytes{};
        if (!slot || slot % 8 || memory.read(slot, bytes) != cpu::CopyResult::ok) return false;
        value = std::bit_cast<uint64_t>(bytes);
        return true;
    }

    static bool write(cpu::GuestMemory& memory, uint64_t slot, uint64_t value) {
        return memory.write(slot, std::bit_cast<Word>(value)) == cpu::CopyResult::ok;
    }

    uint32_t create(cpu::GuestMemory& memory, uint64_t slot, Kind kind, Attributes attr) {
        if (entries.contains(slot)) return busy;
        if (entries.size() >= 16384 || next > UINT64_MAX - 8) return no_memory;
        entries.emplace(slot, Entry{kind, next, attr});
        if (!write(memory, slot, next)) {
            entries.erase(slot);
            return fault;
        }
        next += 8;
        return 0;
    }

    // AnyPS5 Pthread/Posix/Thread.cpp forwards pthread_self to scePthreadSelf.
    // The caller supplies a mapped guest identity, never a host thread ID.
    static uint64_t identity(cpu::GuestMemory& memory, uint64_t self) {
        uint64_t ignored{};
        if (!read(memory, self, ignored)) throw std::runtime_error("invalid_scoped_pthread_self");
        return self;
    }

    std::optional<uint32_t> operate(std::string_view nid, cpu::GuestMemory& memory,
                                    const cpu::Registers& r, bool kernel, uint64_t self) {
        using namespace scoped_posix;
        const auto slot = r.rdi;
        const bool wait = nid == cond_wait || nid == cond_timedwait;
        std::optional<Clock::time_point> deadline;
        const bool condition = nid == cond_init || nid == cond_destroy ||
                               nid == cond_signal || nid == cond_broadcast || wait;
        if (wait) {
            const auto w = std::ranges::find(waits, self, &Waiter::self);
            if (w != waits.end()) {
                uint64_t token{};
                if (w->condition != slot || w->mutex != r.rsi ||
                    !read(memory, slot, token) || token != entries.at(slot).token ||
                    !read(memory, r.rsi, token) || token != entries.at(r.rsi).token)
                    throw std::runtime_error("changed_condition_wait");
                auto& lock = entries.at(r.rsi);
                const bool expired = w->expired();
                if ((!w->signalled && !expired) || lock.depth) throw std::runtime_error("scoped_lock_wait");
                lock.owner = self;
                lock.depth = w->depth;
                waits.erase(w);
                return expired ? 60 : 0; // Guest ETIMEDOUT, with mutex reacquired.
            }
            if (nid == cond_timedwait) {
                // AnyPS5 7251c7a8 libkernel/Pthread/Posix/Cond.cpp, absolute
                // realtime timespec copied once, before releasing the mutex.
                std::array<uint8_t, 16> bytes{};
                if (!slot || !r.rsi || !r.rdx || r.rdx > UINT64_MAX - 15 ||
                    memory.read(r.rdx, bytes) != cpu::CopyResult::ok) return invalid;
                const auto [sec, ns] = std::bit_cast<std::array<int64_t, 2>>(bytes);
                timespec now{};
                if (sec < 0 || ns < 0 || ns >= 1000000000 || clock_gettime(CLOCK_REALTIME, &now))
                    return invalid;
                const auto start = Clock::now();
                // The session deadline is much shorter than one day.
                if (sec > now.tv_sec + 86400) deadline = Clock::time_point::max();
                else if (sec < now.tv_sec) deadline = start;
                else deadline = start + std::chrono::seconds(sec - now.tv_sec) +
                                std::chrono::nanoseconds(ns - now.tv_nsec);
            }
        }
        if ((condition || nid == condattr_destroy) && !slot) return invalid;
        // AnyPS5 Pthread/src/Cond.cpp:190,227-268. The only supported
        // attribute is the default realtime clock. CondInit consumes it
        // by value, so destroying its slot cannot invalidate a condition.
        if (nid == condattr_destroy) {
            uint64_t handle{};
            if (!read(memory, slot, handle)) return fault;
            const auto it = entries.find(slot);
            if (!handle || it == entries.end() || it->second.kind != Kind::condition_attribute ||
                it->second.token != handle) return invalid;
            if (!write(memory, slot, 0)) return fault;
            entries.erase(it);
            return 0;
        }
        if (nid == cond_init || nid == condattr_init) {
            if (!slot || slot % 8) return fault;
            if (nid == cond_init && r.rsi) {
                uint64_t handle{};
                if (!read(memory, r.rsi, handle)) return fault;
                const auto attr = entries.find(r.rsi);
                if (attr == entries.end()) {
                    if (handle) return invalid;
                } else if (attr->second.kind != Kind::condition_attribute || attr->second.token != handle)
                    return invalid;
            }
            const auto kind = nid == cond_init ? Kind::condition : Kind::condition_attribute;
            auto it = entries.find(slot);
            if (it == entries.end()) return create(memory, slot, kind, {});
            // The pinned initializer replaces an existing handle. Never
            // replace another object's slot or retire a mismatched token.
            if (it->second.kind != kind || in_use(slot)) return busy;
            uint64_t current{};
            if (!read(memory, slot, current)) return fault;
            if (current != it->second.token) return invalid;
            if (next > UINT64_MAX - 8) return no_memory;
            if (!write(memory, slot, next)) return fault;
            it->second.token = next;
            next += 8;
            return 0;
        }
        uint64_t token{};
        if (!read(memory, slot, token)) return fault;
        if (condition) {
            auto it = entries.find(slot);
            if (it == entries.end()) {
                if (token) return invalid;
                if (nid == cond_destroy) return 0;
                if (auto error = create(memory, slot, Kind::condition, {})) return error;
                it = entries.find(slot);
                token = it->second.token;
            }
            if (it->second.kind != Kind::condition || it->second.token != token) return invalid;
            if (wait) {
                uint64_t handle{};
                if (!r.rsi) return invalid;
                if (!read(memory, r.rsi, handle)) return fault;
                const auto m = entries.find(r.rsi);
                if (m == entries.end()) return handle <= 1 ? permission : invalid;
                auto& lock = m->second;
                if (lock.kind != Kind::mutex || lock.token != handle) return invalid;
                if (!lock.depth || lock.owner != self) return permission;
                if (waits.size() >= scoped_worker_limit + 1) return again;
                // Serialized execution makes waiter insertion and unlock atomic.
                waits.push_back({self, slot, r.rsi, lock.depth, false, deadline});
                lock.depth = 0;
                lock.owner = 0;
                throw std::runtime_error("scoped_cond_release");
            }
            if (nid == cond_signal || nid == cond_broadcast) {
                for (auto& w : waits) {
                    if (w.condition != slot || w.signalled || w.expired()) continue;
                    w.signalled = true;
                    if (nid == cond_signal) break;
                }
            }
            // A notification with no waiters leaves no pending signal.
            if (nid == cond_destroy) {
                if (in_use(slot)) return busy;
                if (!write(memory, slot, 1)) return fault;
                entries.erase(it);
            }
            return 0;
        }
        if (nid == attr_init) return create(memory, slot, Kind::attribute, {});
        if (nid == mutex_init) {
            Attributes attr;
            if (r.rsi) {
                uint64_t handle{};
                if (!read(memory, r.rsi, handle)) return fault;
                auto it = entries.find(r.rsi);
                if (it == entries.end() || it->second.kind != Kind::attribute || it->second.token != handle)
                    return invalid;
                attr = it->second.attr;
            }
            return create(memory, slot, Kind::mutex, attr);
        }
        if (nid == rw_init) {
            if (r.rsi) return invalid; // Only default rwlock attributes.
            return create(memory, slot, Kind::rwlock, {});
        }

        const bool attribute = nid == attr_type || nid == attr_protocol || nid == attr_destroy;
        const bool rw = nid == rw_read || nid == rw_write || nid == rw_unlock || nid == rw_destroy;
        const auto kind = attribute ? Kind::attribute : rw ? Kind::rwlock : Kind::mutex;
        auto it = entries.find(slot);
        if (it == entries.end()) {
            // Static initializers are zero or, for adaptive mutexes, one.
            if (attribute || token > (rw ? 0u : 1u)) return invalid;
            // Unlike the POSIX wrappers, SCE unlock never creates a mutex,
            // and SCE destroy marks even an unused static slot destroyed.
            if (kernel && nid == mutex_unlock) return permission;
            if (kernel && nid == mutex_destroy) return write(memory, slot, 2) ? 0 : fault;
            if (nid == mutex_destroy || nid == rw_destroy) {
                if (token && !write(memory, slot, 0)) return fault;
                return 0;
            }
            if (auto error = create(memory, slot, kind, {token ? adaptive : error_check})) return error;
            it = entries.find(slot);
        } else if (it->second.kind != kind || it->second.token != token) return invalid;

        auto& state = it->second;
        if (nid == attr_destroy || nid == mutex_destroy || nid == rw_destroy) {
            if (state.depth || in_use(slot)) return busy;
            if (!write(memory, slot, attribute ? 0 : rw ? 1 : 2)) return fault;
            entries.erase(it);
            return 0;
        }
        const auto arg = uint32_t(r.rsi);
        if (nid == attr_type) {
            if (arg < error_check || arg > adaptive) return invalid;
            state.attr.type = Type(arg);
        } else if (nid == attr_protocol) {
            if (arg > 2) return invalid;
            state.attr.protocol = arg;
        } else if (nid == mutex_unlock || nid == rw_unlock) {
            if (!state.depth) return permission;
            if (!state.readers.empty()) {
                auto reader = state.readers.find(self);
                if (reader == state.readers.end()) return permission;
                if (!--reader->second) {
                    state.readers.erase(reader);
                    --reader_slots;
                }
            } else if (state.owner != self) return permission;
            if (!--state.depth) state.owner = 0;
        } else if (rw && nid == rw_read && (!state.depth || !state.readers.empty())) {
            if (state.depth == INT32_MAX) return again;
            if (reader_slots >= 65536 && !state.readers.contains(self)) return again;
            auto [reader, fresh] = state.readers.try_emplace(self, 0);
            if (fresh) ++reader_slots;
            ++reader->second;
            ++state.depth;
        } else {
            // A retry must leave ownership, depths and the guest slot intact.
            // The scheduler resumes this call after other guest threads run.
            if (state.depth && !state.readers.empty()) {
                if (state.readers.contains(self)) return deadlock;
                throw std::runtime_error("scoped_lock_wait");
            }
            if (state.depth && state.owner != self) {
                if (nid == mutex_try) return busy;
                if (nid == mutex_lock) return std::nullopt;
                throw std::runtime_error("scoped_lock_wait");
            }
            if (state.depth && (rw || state.attr.type != recursive)) {
                if (nid == mutex_try) return state.attr.type == adaptive ? invalid : busy;
                if (state.attr.type == normal) throw std::runtime_error("scoped_posix_mutex_would_block");
                return deadlock;
            }
            if (state.depth == INT32_MAX) return again;
            state.owner = self;
            ++state.depth;
        }
        return 0;
    }

    static uint64_t completed(std::optional<uint64_t> result) {
        if (!result) throw std::runtime_error("scoped_lock_wait");
        return *result;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(entries, waits, reader_slots, next); }

    std::optional<Clock::time_point> condition_deadline(uint64_t self) const {
        const auto it = std::ranges::find(waits, self, &Waiter::self);
        return it == waits.end() ? std::nullopt : it->deadline;
    }

    bool condition_signalled(uint64_t self) const {
        const auto it = std::ranges::find(waits, self, &Waiter::self);
        return it != waits.end() && it->signalled;
    }

    // The caller qualifies the full binding before dispatch. pthread calls
    // report positive errors, while scePthread calls return kernel error bits.
    // Only mutex_lock contention returns nullopt. Each retry checks the
    // live guest slot again. Condition waits and rwlocks retain their signals.
    std::optional<uint64_t> dispatch_result(std::string_view nid, cpu::GuestMemory& memory,
                                            const cpu::Registers& r, uint64_t self = 0) {
        if (nid == scoped_posix::thread_self) return identity(memory, self);
        if (std::find(scoped_posix_nids.begin(), scoped_posix_nids.end(), nid) == scoped_posix_nids.end())
            throw std::runtime_error("unsupported_scoped_posix");
        return operate(nid, memory, r, false, self ? self : r.fs);
    }

    std::optional<uint64_t> dispatch_kernel_result(std::string_view nid, cpu::GuestMemory& memory,
                                                   const cpu::Registers& r, uint64_t self) {
        for (const auto& alias : scoped_posix::aliases) {
            if (nid != alias.kernel) continue;
            if (alias.posix == scoped_posix::thread_self) return identity(memory, self);
            const auto error = operate(alias.posix, memory, r, true, self ? self : r.fs);
            if (!error) return std::nullopt;
            return *error ? 0x80020000u | *error : 0;
        }
        throw std::runtime_error("unsupported_scoped_pthread");
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      uint64_t self = 0) {
        return completed(dispatch_result(nid, memory, r, self));
    }

    uint64_t dispatch_kernel(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                             uint64_t self) {
        return completed(dispatch_kernel_result(nid, memory, r, self));
    }
};
}
