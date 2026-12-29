#pragma once
#include "services/heap.hpp"

#include <array>
#include <map>
#include <string_view>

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

// One owner per serialized guest session. Cross-thread references retain
// unthrown objects. No guest catch, destructor registration or stack unwind
// can begin in this profile. Keep those services explicit stops.
class ScopedCxxLifetime {
    struct Object { uint64_t bytes, references; };
    std::map<uint64_t, Object> objects;
    // Keep the opaque exception prefix and payload in one aligned block.
    // The payload is never an ordinary free/realloc target. The authoritative
    // count lives outside guest memory, independent of the payload bytes.
    static constexpr uint64_t prefix = Heap::alignment;

    uint64_t allocate(cpu::GuestMemory& memory, Heap& heap, uint64_t size) {
        if (size > heap.request_limit() - prefix) throw std::runtime_error("exception_allocation_exhausted");
        const auto bytes = prefix + std::max<uint64_t>(size, 1);
        const auto base = heap.candidate(bytes, Heap::alignment);
        if (!base) throw std::runtime_error("exception_allocation_exhausted");
        if (memory.fill(base, 0, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("exception_allocation_write_denied");
        const auto object = base + prefix;
        if (!objects.emplace(object, Object{bytes, 1}).second)
            throw std::runtime_error("duplicate_exception_allocation");
        try { heap.publish(base, bytes, Heap::alignment); }
        catch (...) { objects.erase(object); throw; }
        return object;
    }

public:
    bool active() const { return !objects.empty(); }
    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r, Heap& heap) {
        const auto& [once, create, release, retain, drop, current, handler, destroy] = scoped_cxx_lifetime_nids;
        if (nid == create) return allocate(memory, heap, r.rdi);
        // __cxa_begin_catch is terminal. No new-handler setter is admitted.
        // Both queries therefore return the ABI's null guest pointer.
        if (nid == current || nid == handler) return 0;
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
            heap.free(base, Heap::alignment);
            objects.erase(it);
        } else if (nid == drop) --count;
        else throw std::runtime_error("exception_still_referenced");
        return r.rax;
    }
};
}
