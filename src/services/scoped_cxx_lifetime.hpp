#pragma once
#include "services/heap.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <string_view>
#include <vector>

namespace ps5::services {
// ps5rs 6122a08e libc.txt and AnyPS5 libc/src/{CxxAbiSupport,StdioExtras,
// exception/Runtime,exception/StandardExceptions}.cpp. The scoped launcher
// handles _Execute_once separately because it must call a guest function.
inline constexpr std::string_view execute_once_nid = "DiGVep5yB5w";
inline constexpr std::array<std::string_view, 8> scoped_cxx_lifetime_nids{
    execute_once_nid,
    "cfAXurvfl5o", // __cxa_allocate_exception
    "nOIEswYD4Ig", // __cxa_free_exception
    "PsrRUg671K0", // __cxa_increment_exception_refcount
    "MQFPAqQPt1s", // __cxa_decrement_exception_refcount
    "RY8mQlhg7mI", // __cxa_current_primary_exception
    "CkY0AVa-frg", // _ZSt15get_new_handlerv
    "MOBxtefPZUg"  // _ZNSt9exceptionD2Ev
};

inline constexpr std::array<std::string_view, 2> scoped_catch_nids{
    "vkuuLfhnSZI", // __cxa_throw
    "lX+4FNUklF0"  // __cxa_end_catch
};

// One owner per serialized guest session. The guest unwind token is
// opaque. Only a validated non-destructing primary can be in flight.
class ScopedCxxLifetime {
    struct Object { uint64_t bytes, references, creator; };
    struct Catch { uint64_t object; bool begun{}; };
    // Catch handlers nest per guest TLS identity. Only the top can be in flight.
    std::map<uint64_t, std::vector<Catch>> catches;
    std::map<uint64_t, Object> objects;
    bool caught(uint64_t fs, uint64_t object) const {
        const auto it = catches.find(fs);
        return it != catches.end() &&
               std::ranges::find(it->second, object, &Catch::object) != it->second.end();
    }
    // Keep the opaque exception prefix and payload in one aligned block.
    // The payload is never an ordinary free/realloc target. The authoritative
    // count lives outside guest memory, independent of the payload bytes.
    static constexpr uint64_t prefix = Heap::alignment;

    uint64_t allocate(cpu::GuestMemory& memory, Heap& heap, uint64_t size, uint64_t fs) {
        if (size > heap.request_limit() - prefix) throw std::runtime_error("exception_allocation_exhausted");
        const auto bytes = prefix + std::max<uint64_t>(size, 1);
        const auto base = heap.candidate(bytes, Heap::alignment);
        if (!base) throw std::runtime_error("exception_allocation_exhausted");
        if (memory.fill(base, 0, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("exception_allocation_write_denied");
        const auto object = base + prefix;
        if (!objects.emplace(object, Object{bytes, 1, fs}).second)
            throw std::runtime_error("duplicate_exception_allocation");
        try { heap.publish(base, bytes, Heap::alignment); }
        catch (...) { objects.erase(object); throw; }
        return object;
    }

public:
    bool active() const { return !objects.empty(); }
    bool handling(uint64_t fs) const { return catches.contains(fs); }
    bool uncaught(uint64_t fs) const {
        const auto it = catches.find(fs);
        return it != catches.end() && !it->second.back().begun;
    }
    void raise(const cpu::Registers& r, Heap& heap, auto&& transfer) {
        if (r.rdx) throw std::runtime_error("unsupported_exception_destructor");
        if (uncaught(r.fs)) throw std::runtime_error("unsupported_nested_guest_catch");
        const auto it = objects.find(r.rdi);
        if (!r.fs || !r.rsi || it == objects.end() || it->second.creator != r.fs ||
            it->second.references != 1 || caught(r.fs, r.rdi) || !heap.owns(r.rdi - prefix, it->second.bytes))
            throw std::runtime_error("invalid_guest_throw");
        auto& stack = catches[r.fs];
        try {
            stack.push_back({r.rdi});
            transfer(r.rdi - prefix);
        } catch (...) {
            if (!stack.empty() && !stack.back().begun) stack.pop_back();
            if (stack.empty()) catches.erase(r.fs);
            throw;
        }
    }
    uint64_t begin(const cpu::Registers& r) {
        auto it = catches.find(r.fs);
        if (!uncaught(r.fs) || r.rdi != it->second.back().object - prefix)
            throw std::runtime_error("invalid_guest_begin_catch");
        it->second.back().begun = true;
        return it->second.back().object;
    }
    uint64_t end(cpu::GuestMemory& memory, const cpu::Registers& r, Heap& heap, bool cleanup = false) {
        auto it = catches.find(r.fs);
        // A cleanup may close the previous handler while the new throw is in flight.
        const size_t depth = cleanup ? 2 : 1;
        if (it == catches.end() || it->second.size() < depth || cleanup != uncaught(r.fs))
            throw std::runtime_error("invalid_guest_end_catch");
        auto handler = it->second.end() - depth;
        auto release = r;
        release.rdi = handler->object;
        it->second.erase(handler);
        if (it->second.empty()) catches.erase(it);
        return dispatch(scoped_cxx_lifetime_nids[4], memory, release, heap);
    }
    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r, Heap& heap) {
        const auto& [once, create, release, retain, drop, current, handler, destroy] = scoped_cxx_lifetime_nids;
        if (nid == create) return allocate(memory, heap, r.rdi, r.fs);
        if (nid == handler) return 0;
        if (nid == current) {
            auto it = catches.find(r.fs);
            if (it == catches.end() || !it->second.back().begun) return 0;
            auto copy = r;
            copy.rdi = it->second.back().object;
            dispatch(retain, memory, copy, heap);
            return copy.rdi;
        }
        if (nid == destroy) {
            // StandardExceptions.cpp DestroyPlain owns no message and the
            // base destructor never deletes storage. Check its vptr-sized object.
            std::array<uint8_t, 8> data{};
            if (!r.rdi || r.rdi % 8 || r.rdi > UINT64_MAX - 7 ||
                (heap.overlaps_arena(r.rdi, 8) && !heap.contains(r.rdi, 8)) ||
                memory.read(r.rdi, data) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_exception_object");
            return r.rax;
        }
        if (nid != release && nid != retain && nid != drop)
            throw std::runtime_error("unsupported_cxx_lifetime");
        if (!r.rdi) return r.rax;
        auto it = objects.find(r.rdi);
        const auto base = r.rdi - prefix;
        if (it == objects.end() || !heap.owns(base, it->second.bytes) || !heap.releasable(base, Heap::alignment))
            throw std::runtime_error("invalid_exception_object");
        auto& count = it->second.references;
        if (nid == retain) {
            if (count == UINT64_MAX) throw std::runtime_error("exception_refcount_overflow");
            ++count;
        } else if (count == 1) {
            if (caught(it->second.creator, r.rdi))
                throw std::runtime_error("exception_still_caught");
            heap.free(base, Heap::alignment);
            objects.erase(it);
        } else if (nid == drop) --count;
        else throw std::runtime_error("exception_still_referenced");
        return r.rax;
    }
};
}
