#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
inline constexpr auto malloc_nid = "gQX+4GDQjpM";
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1656
inline constexpr auto realloc_nid = "Y7aJ1uydPMo";
inline constexpr auto free_nid = "tIhsqj0qsFE";
// _Znwm: scalar operator new(size_t), distinct from aligned and nothrow forms.
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libc.txt#L1985
inline constexpr auto operator_delete_nid = "z+P+xCnWLBk";
inline constexpr auto operator_new_nid = "fJnpuVVBbKk";

inline bool malloc_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, malloc_nid);
}

inline bool realloc_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, realloc_nid);
}

inline bool free_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, free_nid);
}

inline bool operator_delete_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, operator_delete_nid);
}

inline bool operator_new_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX && libc_function_binding(binding, trap, operator_new_nid);
}

// One allocator per guest session. The caller reserves and maps this entire
// range RW before enabling heap services. Metadata stays outside guest RAM.
class Heap {
public:
    template<class A> void checkpoint(A& ar) { ar(available_, live_, secondary_enabled_); }

    static constexpr uint64_t base = 0x50000000;
    static constexpr uint64_t capacity = 16 * 1024 * 1024;
    static constexpr uint64_t alignment = 16;
    static constexpr uint64_t secondary_base = 0x5a000000;
    static constexpr uint64_t secondary_capacity = 16 * 1024 * 1024;

private:
    // Free ranges hold aligned lengths for first fit. Live entries retain
    // requested lengths so callers cannot claim the allocator's padding.
    std::map<uint64_t, uint64_t> available_{{base, capacity}};
    std::map<uint64_t, uint64_t> live_;
    bool secondary_enabled_{};

    static constexpr uint64_t extent(uint64_t size) {
        return size ? (size + alignment - 1) & ~(alignment - 1) : alignment;
    }

public:
    // Install the second extent before serving any allocations. Keep it
    // separate from the primary heap and preserve first-fit ordering.
    void enable_secondary_arena() {
        if (!live_.empty() || available_.size() != 1 ||
            !available_.emplace(secondary_base, secondary_capacity).second)
            throw std::logic_error("invalid_secondary_heap");
        secondary_enabled_ = true;
    }

    [[nodiscard]] bool overlaps_arena(uint64_t address, uint64_t size) const {
        if (!size) return false;
        const auto overlaps = [&](uint64_t start, uint64_t length) {
            if (address < start) return size > start - address;
            return address - start < length;
        };
        return overlaps(base, capacity) ||
               (secondary_enabled_ && overlaps(secondary_base, secondary_capacity));
    }

    // Unlike a span check, ownership requires the original allocation base.
    [[nodiscard]] bool owns(uint64_t address) const { return live_.contains(address); }

    [[nodiscard]] bool owns(uint64_t address, uint64_t requested) const {
        const auto block = live_.find(address);
        return block != live_.end() && block->second == requested;
    }

    [[nodiscard]] bool contains(uint64_t address, uint64_t size) const {
        const auto next = live_.upper_bound(address);
        if (!size || next == live_.begin()) return false;
        const auto& [start, requested] = *std::prev(next);
        const auto offset = address - start;
        return offset < requested && size <= requested - offset;
    }

    uint64_t malloc(uint64_t size) {
        // Reject before rounding to prevent overflow. This model gives a
        // zero-size request one minimum-sized, individually freeable slot.
        if (size > capacity) return 0;
        const auto length = extent(size);
        for (auto it = available_.begin(); it != available_.end(); ++it) {
            if (it->second < length) continue;
            const auto address = it->first;
            live_.emplace(address, size);
            auto remainder = available_.extract(it);
            if (remainder.mapped() > length) {
                remainder.key() += length;
                remainder.mapped() -= length;
                available_.insert(std::move(remainder));
            }
            return address;
        }
        return 0;
    }

    // https://pubs.opengroup.org/onlinepubs/9799919799/functions/realloc.html
    // Only positive sizes. Reserve a distinct replacement and keep the old
    // block live until the checked prefix transfer has committed.
    uint64_t realloc(cpu::GuestMemory& memory, uint64_t pointer, uint64_t size) {
        if (!size) throw std::runtime_error("unsupported_realloc_zero");
        if (!pointer) return malloc(size);
        const auto old = live_.find(pointer);
        if (old == live_.end()) throw std::runtime_error("invalid_heap_realloc");
        const auto replacement = malloc(size);
        if (!replacement) return 0;
        try {
            const auto count = std::min(old->second, size);
            if (count) {
                std::vector<uint8_t> bytes(count);
                if (memory.read(pointer, bytes) != cpu::CopyResult::ok)
                    throw std::runtime_error("realloc_read_denied");
                if (memory.write(replacement, bytes) != cpu::CopyResult::ok)
                    throw std::runtime_error("realloc_write_denied");
            }
        } catch (...) {
            free(replacement);
            throw;
        }
        free(pointer);
        return replacement;
    }

    // https://eel.is/c++draft/new.delete.single
    // Guest new_handler and bad_alloc unwinding are unsupported. Stop the
    // session on exhaustion so the throwing overload never returns null.
    uint64_t operator_new(uint64_t size) {
        const auto address = malloc(size);
        if (!address) throw std::runtime_error("operator_new_exhausted");
        return address;
    }

    // The parked callables occupy reserved slots below temporary_begin.
    // Retire ownership without returning those slots to first-fit malloc.
    void retire_callable(uint64_t address) {
        if (!owns(address, 16)) throw std::runtime_error("invalid_worker_delete");
        live_.erase(address);
    }

    void free(uint64_t address) {
        if (!address) return;
        auto block = live_.extract(address);
        if (block.empty()) throw std::runtime_error("invalid_heap_free");

        // Reuse the allocation's node so free cannot need new metadata.
        block.mapped() = extent(block.mapped());
        auto next = available_.lower_bound(address);
        if (next != available_.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == address) {
                block.key() = prev->first;
                block.mapped() += prev->second;
                available_.erase(prev);
            }
        }
        if (next != available_.end() && block.key() + block.mapped() == next->first) {
            block.mapped() += next->second;
            available_.erase(next);
        }
        available_.insert(std::move(block));
    }
};
}
