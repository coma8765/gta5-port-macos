#pragma once
#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e. AnyPS5 7251c7a8 libkernel/{Aio,DirectMemory,Module},
// libSceFiber/Export.cpp and core/libs/SceTypes.hpp.
inline constexpr std::string_view dlsym_nid = "LwG8g3niqwA", load_start_nid = "wzvqT4UqKX8",
                                  stop_unload_nid = "QKd0qM58Qes";
inline constexpr std::array<std::string_view, 9> system_extra_nids{
    "5TgME6AYty4", "HgX7+AORI58", "XQ8C8y+de+E", "KOF-oJbQVvc", "rTXw65xmLIA",
    dlsym_nid, load_start_nid, "BQQniolj9tQ", stop_unload_nid};
inline constexpr std::array<std::string_view, 5> fiber_extra_nids{
    "hVYD7Ou2pCQ", "JeNX5F-NzQU", "B0ZX2hx9DMw", "a0LLrZWac0M", "PFT2S-tJ7Uk"};

namespace scoped_io {
template<class T> bool get(cpu::GuestMemory& mem, uint64_t at, T& out) {
    return at && at <= UINT64_MAX - (sizeof(T)-1) &&
        mem.read(at, {reinterpret_cast<uint8_t*>(&out), sizeof(out)}) == cpu::CopyResult::ok;
}
template<class T> bool put(cpu::GuestMemory& mem, uint64_t at, const T& value) {
    return at && at <= UINT64_MAX - (sizeof(T)-1) &&
        mem.write(at, {reinterpret_cast<const uint8_t*>(&value), sizeof(value)}) == cpu::CopyResult::ok;
}
template<class T> bool writable(cpu::GuestMemory& m, uint64_t at) {
    T old{};
    return get(m, at, old) && put(m, at, old);
}
}

// Only the idle fiber lifecycle is modeled. Never enter a guest callback on
// a host stack or synthesize a return from a successful context switch.
inline uint32_t scoped_fiber(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
    using namespace scoped_io;
    const auto [init, finish, back, run, change] = fiber_extra_nids;
    constexpr uint32_t null_arg = 0x80590001, alignment = 0x80590002, range = 0x80590003,
                       invalid = 0x80590004, permission = 0x80590005, state = 0x80590006;
    constexpr uint64_t magic = 0x5245424946355041ULL;
    if (nid == back) return permission;
    if (!r.rdi) return null_arg;
    struct Fiber {
        uint64_t tag, status, entry, arg, context, size, saved;
        char name[32];
        uint8_t rest[168];
    } f{};
    static_assert(sizeof(f) == 256);
    if (nid == init) {
        if (!r.rsi || !r.rdx) return null_arg;
        if (r.rdi % 8) return alignment;
        if (!r.r8 && r.r9) return invalid;
        if ((r.r8 | r.r9) & 15) return alignment;
        if (r.r8 && r.r9 < 512) return range;
        if (r.r8 > UINT64_MAX - r.r9) return invalid;
        for (unsigned i = 0; i < 31; ++i) {
            if (r.rsi > UINT64_MAX - i || !get(m, r.rsi+i, f.name[i])) return invalid;
            if (!f.name[i]) break;
        }
        Fiber prior{};
        if (!get(m, r.rdi, prior)) return invalid;
        if (prior.tag == magic && (prior.status == 2 || prior.status == 3)) return state;
        f.tag = magic;
        f.status = 1;
        f.entry = r.rdx;
        f.arg = r.rcx;
        f.context = r.r8;
        f.size = r.r9;
        return put(m, r.rdi, f) ? 0 : invalid;
    }
    if (nid != finish && nid != run && nid != change) throw std::runtime_error("unsupported_fiber_call");
    if (!get(m, r.rdi, f) || f.tag != magic) return invalid;
    if (nid == change) return permission;
    if (f.status == 2 || f.status == 3) return state;
    if (nid == run) throw std::runtime_error("unsupported_fiber_resume");
    return put(m, r.rdi, uint64_t{}) ? 0 : invalid;
}

class ScopedSystemExtra {
    struct Request { uint64_t offset, bytes, address, result; int32_t fd; uint32_t pad; };
    static_assert(sizeof(Request)==40);
    std::map<uint32_t, uint32_t> completed;
    uint32_t next = 1;
public:
    template<class A> void checkpoint(A& ar) { ar(completed, next); }

    static bool module_call(std::string_view nid) {
        return nid == dlsym_nid || nid == load_start_nid || nid == stop_unload_nid;
    }

    // Decode the guest ABI here. Only the session's loader owns executable
    // pages. An empty result means a guest start/stop routine is pending.
    static std::optional<uint32_t> module_request(std::string_view nid, cpu::GuestMemory& m,
                                                 const cpu::Registers& r, auto action) {
        using namespace scoped_io;
        constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e;
        const bool lookup = nid == dlsym_nid, unload = nid == stop_unload_nid;
        if (lookup) {
            if (!r.rsi || !writable<uint64_t>(m, r.rdx)) return fault;
        } else {
            if (uint32_t(r.rcx) || r.r8 || (unload && !uint32_t(r.rdi))) return invalid;
            if (r.r9 && !(unload ? writable<uint32_t>(m, r.r9) : put(m, r.r9, uint32_t{}))) return fault;
            if (r.rsi && (!r.rdx || r.rsi - 1 > UINT64_MAX - r.rdx)) return fault;
            if (unload) return action(std::string_view{});
        }
        const auto address = lookup ? r.rsi : r.rdi;
        std::string text;
        for (unsigned i = 0; i < 1024; ++i) {
            char c{};
            if (address > UINT64_MAX - i || !get(m, address + i, c)) return fault;
            if (!c) return action(std::string_view(text));
            text += c;
        }
        return fault;
    }

    // Execute synchronously through the existing read-only guest file
    // provider. Completion state belongs to the session, never a host fd.
    template<class Read, class Allocate, class Map>
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r,
                      Read read, Allocate allocate, Map map) {
        using namespace scoped_io;
        constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, absent = 0x80020003;
        const auto [remove, submit, write, wait, alloc, symbol, load, map2, unload] = system_extra_nids;
        if (nid == alloc) return allocate(r);
        if (nid == map2) {
            uint64_t alignment{};
            if (r.rsp > UINT64_MAX-8 || !get(m, r.rsp+8, alignment)) return fault;
            if (uint32_t(r.r8) >= 0x1000000 || alignment > (1ull << 30) ||
                (alignment && (!std::has_single_bit(alignment) || alignment < 0x4000))) return invalid;
            auto args = r;
            args.rdx = r.rcx;
            args.rcx = r.r8;
            args.r8 = r.r9;
            args.r9 = alignment;
            return map(args);
        }
        if (nid == wait || nid == remove) {
            auto it = completed.find(uint32_t(r.rdi));
            const auto status = it == completed.end() ? absent : nid == remove ? 0 : it->second;
            if (!put(m, r.rsi, status)) return fault;
            if (it != completed.end()) {
                if (nid == remove) completed.erase(it);
                else it->second |= 0x10000;
            }
            return 0;
        }
        if (nid != submit && nid != write) throw std::runtime_error("unsupported_kernel_call");
        if (!r.rdi || !r.rcx) return fault;
        auto count = uint32_t(r.rsi);
        if (!count || count > 128 || uint32_t(r.rdx)-1u > 2) return invalid;
        if (completed.size() >= 512 || next > INT32_MAX) return 0x8002000b;
        std::array<Request, 128> req{};
        if (r.rdi > UINT64_MAX - count*sizeof(Request) ||
            m.read(r.rdi, {reinterpret_cast<uint8_t*>(req.data()), count*sizeof(Request)}) != cpu::CopyResult::ok ||
            !writable<uint32_t>(m, r.rcx)) return fault;
        for (size_t i = 0; i < count; ++i)
            if (!writable<std::array<uint8_t,16>>(m, req[i].result)) return fault;
        for (size_t i = 0; i < count; ++i) {
            auto& item = req[i];
            const auto result = nid == write ? uint64_t{0xffffffff8002001e} :
                read(uint32_t(item.fd), item.address, item.bytes, item.offset);
            if (!put(m, item.result, result) || !put(m, item.result+8, uint32_t{3})) return fault;
        }
        if (!put(m, r.rcx, next)) return fault;
        completed.emplace(next++, 3);
        return 0;
    }
};
}
