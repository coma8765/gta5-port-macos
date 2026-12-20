#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e, data/stubs/by_library/libScePosix.txt.
// libkernel.prx / libkernel / libScePosix, not the scePthread exports.
namespace scoped_posix {
inline constexpr std::string_view thread_self = "EotR8a3ASf4";
inline constexpr std::string_view attr_init = "dQHWEsJtoE4", attr_type = "mDmgMOGVUqg",
    attr_protocol = "5txKfcMUAok", attr_destroy = "HF7lK46xzjY",
    mutex_init = "ttHNfU+qDBU", mutex_lock = "7H0iTOciTLo", mutex_try = "K-jXhbt2gn4",
    mutex_unlock = "2Z+PpY6CaJg", mutex_destroy = "ltCfaGr2JGE",
    rw_init = "ytQULN-nhL4", rw_read = "iGjsr1WAtI0", rw_write = "sIlRvQqsN2Y",
    rw_unlock = "EgmLo6EWgso", rw_destroy = "1471ajPzxh0",
    cond_init = "0TyVk4MSLt0", cond_destroy = "RXXqi4CtF8w",
    cond_signal = "2MOy+rUfuhQ", cond_broadcast = "mkx2fVhNMsg";

// Same revision, data/stubs/by_library/libkernel.txt. These are separate
// library exports even when the underlying operation is shared.
struct Alias { std::string_view kernel, posix; };
inline constexpr std::array aliases{
    Alias{"F8bUHwAG284", attr_init}, Alias{"iMp8QpE+XO4", attr_type},
    Alias{"1FGvU0i9saQ", attr_protocol}, Alias{"smWEktiyyG0", attr_destroy},
    Alias{"cmo1RIYva9o", mutex_init}, Alias{"9UK1vLZQft4", mutex_lock},
    Alias{"upoVrzMHFeE", mutex_try}, Alias{"tn3VlD0hG60", mutex_unlock},
    Alias{"2Of0f+3mhhE", mutex_destroy}, Alias{"aI+OeCz8xrQ", thread_self}
};
}

inline constexpr auto scoped_posix_nids = [] {
    using namespace scoped_posix;
    return std::array{attr_init, attr_type, attr_protocol, attr_destroy, mutex_init, mutex_lock,
                      mutex_try, mutex_unlock, mutex_destroy, rw_init, rw_read, rw_write, rw_unlock, rw_destroy,
                      thread_self, cond_init, cond_destroy, cond_signal, cond_broadcast};
}();

inline constexpr auto scoped_pthread_nids = [] {
    std::array<std::string_view, scoped_posix::aliases.size()> nids{};
    for (size_t i = 0; i < nids.size(); ++i) nids[i] = scoped_posix::aliases[i].kernel;
    return nids;
}();

// AnyPS5 7251c7a8, core/libs/prx/libkernel/Pthread/{Posix,src}/{Mutex,Rwlock,Cond}.cpp.
// One instance per single-threaded startup. No host locks, guest pointers
// interpreted as host addresses, or priority scheduling. The guest owns an
// eight-byte slot. Its opaque token is valid only at its original address.
class ScopedPosix {
    enum class Kind { attribute, mutex, rwlock, condition };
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
        bool writer{};
    };
    std::map<uint64_t, Entry> entries;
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

    uint32_t operate(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r, bool kernel) {
        using namespace scoped_posix;
        const auto slot = r.rdi;
        const bool condition = nid == cond_init || nid == cond_destroy ||
                               nid == cond_signal || nid == cond_broadcast;
        if (condition && !slot) return invalid;
        if (nid == cond_init) {
            if (slot % 8) return fault;
            if (r.rsi) {
                uint64_t handle{};
                if (!read(memory, r.rsi, handle)) return fault;
                if (handle) return invalid; // Only default condition attributes are modeled.
            }
            auto it = entries.find(slot);
            if (it == entries.end()) return create(memory, slot, Kind::condition, {});
            // The pinned initializer replaces an existing condition. Never
            // replace another object's slot or retire a mismatched token.
            if (it->second.kind != Kind::condition) return busy;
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
                return create(memory, slot, Kind::condition, {});
            }
            if (it->second.kind != Kind::condition || it->second.token != token) return invalid;
            // No wait operations are registered in single-threaded startup.
            // A notification with no waiters leaves no pending signal.
            if (nid == cond_destroy) {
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
            if (state.depth) return busy;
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
            --state.depth;
            state.writer = false;
        } else {
            if (rw) {
                if (state.writer || (nid == rw_write && state.depth)) return deadlock;
                state.writer = nid == rw_write;
            } else if (state.depth && state.attr.type != recursive) {
                if (nid == mutex_try) return state.attr.type == adaptive ? invalid : busy;
                if (state.attr.type == normal) throw std::runtime_error("scoped_posix_mutex_would_block");
                return deadlock;
            }
            if (state.depth == INT32_MAX) return again;
            ++state.depth;
        }
        return 0;
    }

public:
    // The caller qualifies the full binding before dispatch. pthread calls
    // report positive errors, while scePthread calls return kernel error bits.
    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                      uint64_t self = 0) {
        if (nid == scoped_posix::thread_self) return identity(memory, self);
        if (std::find(scoped_posix_nids.begin(), scoped_posix_nids.end(), nid) == scoped_posix_nids.end())
            throw std::runtime_error("unsupported_scoped_posix");
        return operate(nid, memory, r, false);
    }

    uint64_t dispatch_kernel(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                             uint64_t self) {
        for (const auto& alias : scoped_posix::aliases) {
            if (nid != alias.kernel) continue;
            if (alias.posix == scoped_posix::thread_self) return identity(memory, self);
            const auto error = operate(alias.posix, memory, r, true);
            return error ? 0x80020000u | error : 0;
        }
        throw std::runtime_error("unsupported_scoped_pthread");
    }
};
}
