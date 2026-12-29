#pragma once

#include "ps5/cpu.hpp"
#include "services/libc_binding.hpp"
#include "services/allocation_trace.hpp"

#include <algorithm>
#include <bit>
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
    template<class A> void checkpoint(A& ar) {
        ar(available_, live_, secondary_enabled_);
        if (ar.loading()) {
            in_use_ = 0;
            for (const auto& [_, block] : live_) {
                if (block.size > request_limit() || extent(block.size) > mapped_size() - in_use_)
                    throw std::runtime_error("checkpoint_heap_usage");
                in_use_ += extent(block.size);
            }
            peak_ = in_use_;
        }
    }

    // Store the high-water mark separately to preserve legacy heap archives.
    template<class A> void checkpoint_usage(A& ar) {
        ar(peak_);
        if (peak_ < in_use_ || peak_ > mapped_size()) throw std::runtime_error("checkpoint_heap_usage");
    }

    uint64_t mapped_size() const { return capacity + (secondary_enabled_ ? secondary_size_ : 0); }
    uint64_t in_use() const { return in_use_; }
    uint64_t peak_in_use() const { return peak_; }

    static constexpr uint64_t base = 0x50000000;
    static constexpr uint64_t capacity = 16 * 1024 * 1024;
    static constexpr uint64_t alignment = 16;
    static constexpr uint64_t secondary_base = 0x5a000000;
    static constexpr uint64_t secondary_capacity = 16 * 1024 * 1024;
    static constexpr uint64_t expanded_capacity = 64 * 1024 * 1024;

private:
    // Free ranges hold aligned lengths for first fit. Live entries retain
    // requested lengths so callers cannot claim the allocator's padding.
    struct Block {
        uint64_t size, aligned_to{}; // zero for ordinary allocations
    };
    std::map<uint64_t, Block> available_{{base, {capacity}}};
    std::map<uint64_t, Block> live_;
    uint64_t in_use_{}, peak_{};
    bool secondary_enabled_{};
    // Host-selected extent is part of the checkpoint identity. Preserve the
    // legacy wire format and never take the capacity from a saved free list.
    uint64_t secondary_size_ = secondary_capacity;

    static constexpr uint64_t extent(uint64_t size) {
        return size ? (size + alignment - 1) & ~(alignment - 1) : alignment;
    }

public:
    // Install the second extent before serving any allocations. Keep it
    // separate from the primary heap and preserve first-fit ordering.
    void enable_secondary_arena(uint64_t bytes = secondary_capacity) {
        if ((bytes != secondary_capacity && bytes != expanded_capacity) || secondary_enabled_ ||
            !live_.empty() || available_.size() != 1 ||
            !available_.emplace(secondary_base, Block{bytes}).second)
            throw std::logic_error("invalid_secondary_heap");
        secondary_size_ = bytes;
        secondary_enabled_ = true;
    }

    uint64_t request_limit() const { return secondary_enabled_ ? secondary_size_ : capacity; }

    [[nodiscard]] bool overlaps_arena(uint64_t address, uint64_t size) const {
        if (!size) return false;
        const auto overlaps = [&](uint64_t start, uint64_t length) {
            if (address < start) return size > start - address;
            return address - start < length;
        };
        return overlaps(base, capacity) ||
               (secondary_enabled_ && overlaps(secondary_base, secondary_size_));
    }

    // Unlike a span check, ownership requires the original allocation base.
    [[nodiscard]] bool owns(uint64_t address) const { return live_.contains(address); }

    [[nodiscard]] bool owns(uint64_t address, uint64_t requested) const {
        const auto block = live_.find(address);
        return block != live_.end() && block->second.size == requested;
    }

    [[nodiscard]] bool contains(uint64_t address, uint64_t size) const {
        const auto next = live_.upper_bound(address);
        if (!size || next == live_.begin()) return false;
        const auto& [start, requested] = *std::prev(next);
        const auto offset = address - start;
        return offset < requested.size && size <= requested.size - offset;
    }

    bool releasable(uint64_t address, uint64_t aligned_to = 0) const {
        const auto it = live_.find(address);
        return it != live_.end() && it->second.aligned_to == aligned_to;
    }

    // Selection and publication are serialized by the guest return boundary.
    uint64_t candidate(uint64_t size, uint64_t aligned_to = 0) const {
        if (size > request_limit() || (aligned_to && (!std::has_single_bit(aligned_to) || aligned_to > capacity))) {
            AllocationTrace::event("request_limit");
            return 0;
        }
        const auto mask = std::max(alignment, aligned_to) - 1;
        for (const auto& [start, space] : available_) {
            const auto address = (start + mask) & ~mask;
            if (address - start + extent(size) <= space.size) return address;
        }
        if (AllocationTrace::enabled()) {
            uint64_t total = 0, largest = 0;
            for (const auto& [start, space] : available_) {
                total += space.size;
                largest = std::max(largest, space.size);
            }
            const auto need = extent(size);
            AllocationTrace::event(total < need ? "exhausted" : largest < need ? "fragmented" : "alignment",
                                   need, largest);
        }
        return 0;
    }

    // Diagnostics must not expose arbitrary guest-supplied pointers.
    void trace_invalid_free(uint64_t address) const {
        if (AllocationTrace::enabled())
            AllocationTrace::event("invalid_free", overlaps_arena(address, 1) ? address - base : UINT64_MAX);
    }

    void publish(uint64_t address, uint64_t size, uint64_t aligned_to = 0) {
        auto it = available_.upper_bound(address);
        if (it == available_.begin() || size > request_limit() || address % alignment ||
            (aligned_to && (!std::has_single_bit(aligned_to) || aligned_to > capacity || address % aligned_to)))
            throw std::logic_error("invalid_heap_reservation");
        --it;
        const auto prefix = address - it->first;
        if (prefix > it->second.size || extent(size) > it->second.size - prefix ||
            !live_.emplace(address, Block{size, aligned_to}).second)
            throw std::logic_error("invalid_heap_reservation");
        const auto tail = it->second.size - prefix - extent(size);
        // Keep both alignment padding and the unused tail available. Allocate
        // the extra node before shortening the original free range.
        if (prefix) {
            try {
                if (tail) available_.emplace(address + extent(size), Block{tail});
            } catch (...) {
                live_.erase(address);
                throw;
            }
            it->second.size = prefix;
        } else {
            auto remainder = available_.extract(it);
            if (tail) {
                remainder.key() += extent(size);
                remainder.mapped().size = tail;
                available_.insert(std::move(remainder));
            }
        }
        in_use_ += extent(size);
        peak_ = std::max(peak_, in_use_);
        AllocationTrace::event("alloc", address - base, extent(size));
    }

    uint64_t malloc(uint64_t size) {
        const auto address = candidate(size);
        if (address) publish(address, size);
        return address;
    }

    // https://pubs.opengroup.org/onlinepubs/9799919799/functions/realloc.html
    // Only positive sizes. Reserve a distinct replacement and keep the old
    // block live until the checked prefix transfer has committed.
    uint64_t prepare_realloc(cpu::GuestMemory& memory, uint64_t pointer, uint64_t size,
                             uint64_t aligned_to = 0) const {
        if (!size && !aligned_to) throw std::runtime_error("unsupported_realloc_zero");
        if (!pointer) return candidate(size, aligned_to);
        const auto old = live_.find(pointer);
        if (old == live_.end() || old->second.aligned_to) {
            AllocationTrace::event("invalid_realloc");
            throw std::runtime_error("invalid_heap_realloc");
        }
        const auto replacement = candidate(size, aligned_to);
        if (!replacement) return 0;
        const auto count = std::min(old->second.size, size);
        if (count) {
            std::vector<uint8_t> bytes(count);
            if (memory.read(pointer, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("realloc_read_denied");
            if (memory.write(replacement, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("realloc_write_denied");
        }
        return replacement;
    }

    uint64_t realloc(cpu::GuestMemory& memory, uint64_t pointer, uint64_t size) {
        const auto replacement = prepare_realloc(memory, pointer, size);
        if (replacement) {
            publish(replacement, size);
            free(pointer);
        }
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
        if (!owns(address, 16) || !releasable(address)) throw std::runtime_error("invalid_worker_delete");
        live_.erase(address);
        in_use_ -= extent(16);
        AllocationTrace::event("retire", address - base);
    }

    void free(uint64_t address, uint64_t aligned_to = 0) {
        if (!address) return;
        if (!releasable(address, aligned_to)) {
            trace_invalid_free(address);
            throw std::runtime_error("invalid_heap_free");
        }
        auto block = live_.extract(address);
        block.mapped().aligned_to = 0;

        // Reuse the allocation's node so free cannot need new metadata.
        block.mapped().size = extent(block.mapped().size);
        in_use_ -= block.mapped().size;
        auto next = available_.lower_bound(address);
        if (next != available_.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second.size == address) {
                block.key() = prev->first;
                block.mapped().size += prev->second.size;
                available_.erase(prev);
            }
        }
        if (next != available_.end() && block.key() + block.mapped().size == next->first) {
            block.mapped().size += next->second.size;
            available_.erase(next);
        }
        available_.insert(std::move(block));
        AllocationTrace::event("free", address - base);
    }
};
}
