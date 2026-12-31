#pragma once

#include "ps5/cpu.hpp"
#include "services/allocation_trace.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#if PS5_TRACE_SCOPED_MAP
#include <cstdio>
#include <cstdlib>
#endif
#include <new>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ps5::services {
// libkernel.prx: sceKernelGetDirectMemorySize, sceKernelAllocateMainDirectMemory,
// sceKernelReleaseDirectMemory. The caller qualifies the scoped binding.
inline constexpr std::array<std::string_view, 3> scoped_direct_nids{
    "pO96TwzOm5E", "B+vc2AO2Zrc", "MBuItvba6z8"};
inline constexpr std::string_view scoped_direct_query_nid = "BHouLQzh0X0";
inline constexpr std::string_view scoped_checked_release_nid = "hwVSPCmp5tM";

// AnyPS5 7251c7a8 core/libs/prx/libkernel/DirectMemory/DirectMemory.hpp:11-13,
// Export.cpp:314-348,408-410,525-533 and MemoryPool.cpp:60-90,302-328.
// One serialized session, default physical pool. Offsets are not guest
// addresses. AMM donations reserve pages here without creating backing storage.
class ScopedDirect {
public:
    template<class A> void checkpoint(A& ar) {
        if (block_limit != max_blocks) throw std::runtime_error("checkpoint_large_mappings");
        if (installing) throw std::runtime_error("checkpoint_direct_install");
        ar(blocks, mapped);
        if (blocks.size() > max_blocks || mapped.size() > max_blocks)
            throw std::runtime_error("checkpoint_direct_limit");
        // Restore the derived prefix only from ordered, valid intervals.
        uint64_t end = 0;
        for (const auto& b : blocks) {
            if (b.start < end || b.end <= b.start || !valid_span(b.start, b.end - b.start) ||
                (b.pooled && (b.type || overlaps_mapping(b.start, b.end))))
                throw std::runtime_error("checkpoint_direct_range");
            end = b.end;
        }
        prefix = 0;
        extend_prefix();
    }

    static constexpr uint64_t page = 0x4000;
    static constexpr uint64_t capacity = 13824ull << 20;
    static constexpr size_t max_blocks = 4096;

    // Non-checkpoint live sessions can track one disjoint allocation or pin per
    // physical page. Grow metadata on demand without increasing the pool.
    static ScopedDirect large() {
        ScopedDirect result;
        result.block_limit = capacity / page;
        return result;
    }

    // AnyPS5 DirectMemory/Export.cpp:324-346. A zero upper limit is a
    // sentinel only for a nonzero lower limit inside the physical pool.
    uint32_t allocate_range(cpu::GuestMemory& memory, const cpu::Registers& r, bool pooled = false) {
        auto end = r.rsi;
        if (!end && r.rdi && r.rdi < capacity) end = capacity;
        if (end > INT64_MAX || end <= r.rdi) return invalid;
        return allocate(memory, r.rdx, r.rcx, pooled ? 0 : uint32_t(r.r8), r.r9, r.rdi,
                        std::min(end, capacity), pooled);
    }

    // AMM free runs are disjoint physical allocations. Neighboring donations
    // may satisfy one contiguous request even if they arrived separately.
    uint64_t amm_bytes() const {
        uint64_t total = 0;
        for (const auto& b : blocks) if (b.pooled) total += b.end - b.start;
        return total;
    }
    bool amm_contains(uint64_t start, uint64_t size) const {
        if (!valid_span(start, size)) return false;
        const auto end = start + size;
        auto it = std::upper_bound(blocks.begin(), blocks.end(), start,
            [](uint64_t value, const Block& b) { return value < b.end; });
        for (; start < end; ++it) {
            if (it == blocks.end() || !it->pooled || it->start > start) return false;
            start = it->end;
        }
        return true;
    }

    static bool valid_span(uint64_t start, uint64_t length) {
        return length && !(start % page) && !(length % page) &&
               length <= capacity && start <= capacity - length;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& regs) {
        if (nid == scoped_direct_nids[0]) return capacity;
        if (nid == scoped_direct_nids[1])
            return allocate(memory, regs.rdi, regs.rsi, uint32_t(regs.rdx), regs.rcx);
        if (nid == scoped_direct_nids[2]) return release(regs.rdi, regs.rsi);
        throw std::runtime_error("unsupported_scoped_direct");
    }

    // Check allocation ownership only. A separate mapping owner must guard
    // against aliases and overlapping releases if it doesn't use map().
    [[nodiscard]] bool contains(uint64_t start, uint64_t size) const {
        return valid_span(start, size) && allocation(start, start + size);
    }

    bool query_type(uint64_t start, uint64_t size, uint32_t& type) const {
        if (!valid_span(start, size)) return false;
        const auto* owner = allocation(start, start + size);
        if (!owner) return false;
        type = owner->type;
        return true;
    }

    // AnyPS5 7251c7a8 DirectMemory/{Export,MemoryPool}.cpp. Both the
    // containing-block query and find-next accept interior byte offsets.
    uint32_t query(cpu::GuestMemory& memory, const cpu::Registers& r) const {
        constexpr uint32_t denied = 0x8002000d;
        const auto mode = uint32_t(r.rsi) & 0xf0000001u;
        if (r.rdi > INT64_MAX) {
            if (!mode || mode == 0x40000000 || mode == 0x80000000) return denied;
            throw std::runtime_error("unsupported_direct_query_offset");
        }
        if (!r.rdx) return fault;
        if (uint32_t(r.rsi) == 0x10000000) return invalid;
        if (mode > 1 && mode != 0x20000000 && mode != 0x40000000 && mode != 0x80000000 &&
            mode != 0xc0000000) throw std::runtime_error("unsupported_direct_query_flags");
        const auto it = std::ranges::upper_bound(blocks, r.rdi, {}, &Block::end);
        if (it == blocks.end() || (it->start > r.rdi && mode != 1)) {
            if (!r.rcx) throw std::runtime_error("unsupported_direct_query_size");
            return denied;
        }
        if (mode == 0x40000000) return invalid;
        if (mode > 1) throw std::runtime_error("unsupported_direct_query_record");
        const std::array<uint64_t, 3> info{it->start, it->end, it->type};
        const auto size = std::min<uint64_t>(r.rcx, sizeof(info));
        if (size && (r.rdx > UINT64_MAX - (size - 1) ||
            memory.write(r.rdx, {reinterpret_cast<const uint8_t*>(info.data()), size}) != cpu::CopyResult::ok))
            return fault;
        return 0;
    }

    // A checked release requires complete coverage before the mapping
    // owner unmaps anything. It never claims intervening holes or AMM pages.
    uint32_t checked_release(uint64_t start, uint64_t size, auto&& release_views) const {
        constexpr uint32_t missing = 0x80020002;
        if (start > INT64_MAX || (start | size) % page) return invalid;
        if (!size) return 0;
        if (!valid_span(start, size)) return missing;
        const auto end = start + size;
        auto it = std::ranges::upper_bound(blocks, start, {}, &Block::end);
        for (; start < end; ++it) {
            if (it == blocks.end() || it->start > start || it->pooled) return missing;
            start = it->end;
        }
        return release_views();
    }

    // The caller owns virtual placement, permissions and the engine map.
    // Install must return void and throw on failure. A successful installation
    // pins exactly these physical pages for the remaining session lifetime.
    template<class Install>
    void map(uint64_t physical, uint64_t length, Install&& install) {
        static_assert(std::is_void_v<std::invoke_result_t<Install&, uint32_t>>);
        if (!valid_span(physical, length)) throw std::runtime_error("invalid_direct_range");
        const auto end = physical + length;
        const auto* owner = allocation(physical, end);
        if (!owner) throw std::runtime_error("invalid_direct_allocation");
        if (installing || overlaps_mapping(physical, end))
            throw std::runtime_error("overlapping_direct_mapping");
        if (mapped.size() >= block_limit) throw std::runtime_error("direct_mapping_limit");
        const auto type = owner->type;
        mapped.push_back({physical, end});
        installing = true;
        try {
            install(type);
        } catch (...) {
            installing = false;
            mapped.pop_back();
            throw;
        }
        installing = false;
    }

private:
    friend struct ReservedMemory;
    friend class ScopedMap;
    friend class ScopedPrt;

    // Only the virtual mapping owner may publish a release that intersects
    // installed guest pages. Prepare the physical split before the engine's
    // irreversible unmap. Independently pinned map() ranges remain busy.
    template<class Unmap>
    uint32_t release_mapped(uint64_t start, uint64_t length, Unmap&& unmap) {
        if (installing || !contains(start, length)) return busy;
        ScopedDirect next;
        try {
            next = *this;
        } catch (const std::bad_alloc&) {
            return no_memory;
        }
        if (const auto error = next.release(start, length)) return error;
        if (!unmap()) return busy;
        blocks.swap(next.blocks);
        prefix = next.prefix;
        return 0;
    }

    // libkernel/KernelErrors.hpp: EINVAL, EFAULT, EBUSY, EAGAIN, ENOMEM.
    static constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e;
    static constexpr uint32_t busy = 0x80020010;
    static constexpr uint32_t exhausted = 0x80020023, no_memory = 0x8002000c;
    struct Block {
        uint64_t start, end;
        uint32_t type;
        bool pooled{};
    };
    size_t block_limit = max_blocks;
    std::vector<Block> blocks; // Sorted, disjoint, half-open physical ranges.

    // Number of adjacent blocks covering [0, first free page). This
    // avoids a linear scan per allocation when filling an empty pool.
    size_t prefix{};
    uint64_t first_free() const { return prefix ? blocks[prefix-1].end : 0; }
    void extend_prefix() {
        while (prefix < blocks.size() && blocks[prefix].start == first_free()) ++prefix;
    }

    struct Mapping { uint64_t start, end; };
    std::vector<Mapping> mapped;
    bool installing{};

    const Block* allocation(uint64_t start, uint64_t end) const {
        const auto after = std::ranges::upper_bound(blocks, start, {}, &Block::start);
        if (after == blocks.begin() || (after - 1)->pooled || (after - 1)->end < end) return nullptr;
        return &*(after - 1);
    }

    bool overlaps_mapping(uint64_t start, uint64_t end) const {
        return std::ranges::any_of(mapped, [&](const Mapping& m) {
            return start < m.end && m.start < end;
        });
    }

    enum class MetadataFailure { ledger, reserve };
#if PS5_TRACE_SCOPED_MAP
    unsigned traced_failures{};
#endif
    uint32_t allocation_failure(MetadataFailure cause) noexcept {
        AllocationTrace::event(cause == MetadataFailure::ledger ? "direct_ledger" : "direct_reserve");
#if PS5_TRACE_SCOPED_MAP
        const auto* option = std::getenv("PS5_TRACE_SCOPED_MAP");
        if (option && std::string_view(option) == "1" && traced_failures < 16) {
            ++traced_failures;
            std::fprintf(stderr, "SCOPED_DIRECT_FAILURE reason=%s result=%08x live=%zu limit=%zu\n",
                         cause == MetadataFailure::ledger ? "ledger" : "reserve",
                         no_memory, blocks.size(), block_limit);
        }
#endif
        return no_memory;
    }

    uint32_t allocate(cpu::GuestMemory& memory, uint64_t length, uint64_t alignment,
                      uint32_t type, uint64_t output, uint64_t lower = 0, uint64_t upper = capacity,
                      bool pooled = false) {
        if (!output || !length || length % page || alignment % page) return invalid;
        const auto no_space = [&] {
            // Only a rejected request needs a second pass. Measure the
            // largest aligned hole inside the caller's eligible interval.
            if (AllocationTrace::enabled()) {
                const auto step = alignment ? alignment : page;
                uint64_t cursor = lower, largest = 0;
                auto gap = [&](uint64_t end) {
                    if (end <= cursor) return;
                    const auto padding = (step - cursor % step) % step;
                    if (padding < end - cursor) largest = std::max(largest, end - cursor - padding);
                };
                for (const auto& block : blocks) {
                    if (block.start >= upper) break;
                    gap(block.start);
                    cursor = std::max(cursor, block.end);
                }
                gap(upper);
                AllocationTrace::event("direct_exhausted", length, largest);
            }
            return exhausted;
        };
        if (length > capacity) return no_space();
        if (!alignment) alignment = page;

        // Physical alignment can be any page multiple. Offset zero satisfies
        // even an alignment larger than the pool.
        lower = std::max(lower, first_free());
        if (lower >= upper) return no_space();
        uint64_t start = lower;
        if (auto remainder = start % alignment) {
            const auto padding = alignment - remainder;
            if (padding > upper - start) return no_space();
            start += padding;
        }
        auto next = std::upper_bound(blocks.begin() + prefix, blocks.end(), start,
            [](uint64_t value, const Block& b) { return value < b.end; });
        for (; next != blocks.end(); ++next) {
            if (start <= next->start && length <= next->start - start) break;
            if (start >= next->end) continue;
            start = next->end;
            if (auto remainder = start % alignment) {
                const auto padding = alignment - remainder;
                if (padding > capacity - start) return no_space();
                start += padding;
            }
        }
        if (start > upper || length > upper - start) return no_space();
        if (blocks.size() >= block_limit) return allocation_failure(MetadataFailure::ledger);
        if (output > UINT64_MAX - 7) return fault;

        // Secure metadata space before copy-out. Inserting a trivial Block
        // into the reserved capacity cannot fail after the guest sees it.
        const auto index = next - blocks.begin();
        try {
            if (blocks.size() == blocks.capacity())
                blocks.reserve(std::min(block_limit, blocks.size() * 2 + 1));
        } catch (const std::bad_alloc&) {
            return allocation_failure(MetadataFailure::reserve);
        }
        static_assert(std::endian::native == std::endian::little);
        const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(start);
        if (memory.write(output, bytes) != cpu::CopyResult::ok) return fault;
        blocks.insert(blocks.begin() + index, Block{start, start + length, type, pooled});
        extend_prefix();
        return 0;
    }

    uint32_t release(uint64_t start, uint64_t length) {
        if (!valid_span(start, length)) return invalid;
        const auto end = start + length;
        // Mappings installed by map() are pinned independently of ScopedMap.
        if (overlaps_mapping(start, end)) return busy;
        // Locate just the intersecting slice. An interior cut is the
        // only case that needs another slot, so stage it before edits.
        auto first = std::upper_bound(blocks.begin(), blocks.end(), start,
            [](uint64_t value, const Block& b) { return value < b.end; });
        if (first == blocks.end() || first->start >= end) return 0;
        // Apr.cpp AmmClaimRelease: donated pages stay owned by the mapper.
        // Reject the entire operation before splitting any ordinary neighbors.
        for (auto it = first; it != blocks.end() && it->start < end; ++it)
            if (it->pooled) return busy;
        const auto index = size_t(first - blocks.begin());
        if (first->start < start && first->end > end) {
            if (blocks.size() >= block_limit) return no_memory;
            try {
                auto right = blocks.insert(first + 1, Block{end, first->end, first->type});
                (right - 1)->end = start;
            } catch (const std::bad_alloc&) {
                return no_memory;
            }
        } else {
            auto last = std::lower_bound(first, blocks.end(), end,
                [](const Block& b, uint64_t value) { return b.start < value; });
            if (first->start < start) {
                first->end = start;
                ++first;
            }
            if (first != last && (last - 1)->end > end) {
                --last;
                last->start = end;
            }
            blocks.erase(first, last);
        }
        prefix = std::min(prefix, index);
        extend_prefix();
        return 0;
    }
};
}
