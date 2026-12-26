#pragma once

#include "ps5/cpu.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <type_traits>
#include <iterator>
#include <string_view>

namespace ps5::services {
// claimore22/ps5rs 6122a08e data/stubs/by_library/{libkernel,libScePosix}.txt.
// Paired by operation. Only the kernel interface exposes affinity here.
inline constexpr std::array<std::string_view, 16> scoped_kernel_attr_nids{
    "nsYoNRywwNg", "62KCwEMmzcM", // init, destroy
    "UTXzJbWhhTE", "-fA+7ZlGDQs", // set/get stack size
    "eXbUSpEaTsA", "lpMP8HhkBbg", // set/get inherit scheduling
    "4+h9EzwKF4I", "NMyIQ9WgWbU", // set/get policy
    "DzES9hQF4f4", "FXPWHNk8Of0", // set/get sched_param
    "-Wreprtu0Qs", "JaRMy+QcpeU", // set/get detach state
    "Dk6FC-TI+7Q", "9RnL-m0+diQ", // set/get solo scheduling
    "3qxgM4ezETA", "8+s5BzZjxSg"  // set/get affinity
};
inline constexpr std::array<std::string_view, 14> scoped_posix_attr_nids{
    "wtkt-teR1so", "zHchY8ft5pk", "2Q0z6rnBrTE", "0qOtCR-ZHck",
    "7ZlAakEf0Qg", "oLjPqUKhzes", "JarMIy8kKEY", "RtLRV-pBTTY",
    "euKRgm0Vn2M", "qlk9pSLsUmM", "E+tyo3lp5Lw", "VUT1ZSrHT0I",
    "2+pVfgiEd7A", "ApMLfJ527Ag"
};

// AnyPS5 7251c7a8 libkernel/Pthread/{src,Posix}/Attr.cpp and include/Pthread.hpp.
// Serialized session state. These are requests only. Creation must independently
// qualify stack allocation, scheduling, inheritance and affinity support.
class ScopedThreadAttrs {
    friend struct Batch1;
public:
    template<class A> void checkpoint(A& ar) { ar(entries, next); }

    struct Attributes {
        uint64_t stack_size = 1u << 20, affinity = UINT64_MAX;
        uint32_t inherit = 4, policy = 1, detach = 0, solo = 0;
        int32_t priority = 700;
        bool affinity_explicit = false;
        uint64_t stack_address{}, guard_size = 16384;
        bool operator==(const Attributes&) const = default;
    };

private:
    enum Op { init, destroy, set_stack, get_stack, set_inherit, get_inherit,
              set_policy, get_policy, set_priority, get_priority, set_detach,
              get_detach, set_solo, get_solo, set_affinity, get_affinity };
    struct Entry { uint64_t token; Attributes value; };
    std::map<uint64_t, Entry> entries;
    uint64_t next = 0x410000000000ull;
    static constexpr uint32_t fault = 14, invalid = 22, unsupported = 45;

    static bool read(cpu::GuestMemory& memory, uint64_t address, auto& value) {
        static_assert(std::endian::native == std::endian::little);
        std::array<uint8_t, sizeof(value)> bytes{};
        if (address > UINT64_MAX - (sizeof(value) - 1) ||
            memory.read(address, bytes) != cpu::CopyResult::ok) return false;
        value = std::bit_cast<std::remove_reference_t<decltype(value)>>(bytes);
        return true;
    }

    static uint32_t store(cpu::GuestMemory& memory, uint64_t address, auto value) {
        if (!address) return invalid;
        using Bytes = std::array<uint8_t, sizeof(value)>;
        return address <= UINT64_MAX - (sizeof(value) - 1) &&
               memory.write(address, std::bit_cast<Bytes>(value)) == cpu::CopyResult::ok ? 0 : fault;
    }

    uint32_t apply(Op op, bool kernel, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto slot = r.rdi, arg = r.rsi;
        if (!slot && kernel && op == init) throw std::runtime_error("null_kernel_thread_attr");
        if (!slot) return invalid;
        if (op == init) {
            const auto it = entries.lower_bound(slot);
            if ((it != entries.end() && it->first - slot < 8) ||
                (it != entries.begin() && slot - std::prev(it)->first < 8)) return 16;
            if (entries.size() >= 16384 || next > UINT64_MAX - 8) return 12;
            entries.emplace_hint(it, slot, Entry{next, {}});
            if (auto error = store(memory, slot, next)) {
                entries.erase(slot);
                return error;
            }
            next += 8;
            return 0;
        }
        uint64_t token{};
        if (!read(memory, slot, token)) return fault;
        const auto it = entries.find(slot);
        if (it == entries.end() || it->second.token != token) return invalid;
        auto& a = it->second.value;
        const auto v = uint32_t(arg);
        switch (op) {
        case destroy:
            if (auto error = store(memory, slot, uint64_t{})) return error;
            entries.erase(it);
            break;
        case set_stack:
            if (arg < 16384) return invalid;
            a.stack_size = arg;
            break;
        case set_affinity:
            a.affinity = arg;
            a.affinity_explicit = true;
            break;
        case set_inherit:
            if (v != 0 && v != 4) return unsupported;
            a.inherit = v;
            break;
        case set_policy:
            if (v != 1 && v != 3 && (kernel || v != 2)) return unsupported;
            a.policy = v;
            break;
        case set_priority: {
            if (!arg) return unsupported;
            int32_t priority{};
            if (!read(memory, arg, priority)) return fault;
            if ((kernel || a.policy != 2) && (priority < 256 || priority > 767)) return unsupported;
            a.priority = priority;
            break;
        }
        case set_detach:
            if (v > 1) return invalid;
            a.detach = v;
            break;
        case set_solo:
            if (v != 0 && v != 16) return unsupported;
            a.solo = v;
            break;
        case get_stack: return store(memory, arg, a.stack_size);
        case get_affinity: return store(memory, arg, a.affinity);
        case get_inherit: return store(memory, arg, a.inherit);
        case get_policy: return store(memory, arg, a.policy);
        case get_priority: return store(memory, arg, a.priority);
        case get_detach: return store(memory, arg, a.detach);
        case get_solo: return store(memory, arg, a.solo);
        default: throw std::runtime_error("unknown_thread_attr");
        }
        return 0;
    }

public:
    // Return POSIX errno and leave out untouched on failure. As in Thread.cpp,
    // a null attribute pointer or an empty handle selects the default request.
    uint32_t for_create(cpu::GuestMemory& memory, uint64_t slot, Attributes& out) const {
        uint64_t token{};
        if (slot && !read(memory, slot, token)) return fault;
        if (!token) {
            if (entries.contains(slot)) return invalid;
            out = {};
            return 0;
        }
        const auto it = entries.find(slot);
        if (it == entries.end() || it->second.token != token) return invalid;
        out = it->second.value;
        return 0;
    }

    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& ids = scoped_posix_attr_nids;
        const auto it = std::ranges::find(ids, nid);
        if (it == ids.end()) throw std::runtime_error("unknown_posix_thread_attr");
        const auto op = Op(it - ids.begin());
        const auto error = apply(op, false, memory, r);
        // libkernel_sys/Export.Discovery.cpp maps both copy failures to EINVAL.
        return op == get_solo && error == fault ? invalid : error;
    }

    uint32_t dispatch_kernel(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r) {
        const auto& ids = scoped_kernel_attr_nids;
        const auto it = std::ranges::find(ids, nid);
        if (it == ids.end()) throw std::runtime_error("unknown_kernel_thread_attr");
        const auto error = apply(Op(it - ids.begin()), true, memory, r);
        return error ? 0x80020000u | error : 0;
    }
};
}
