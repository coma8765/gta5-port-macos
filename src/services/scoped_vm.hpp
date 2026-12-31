#pragma once

#include "ps5/cpu.hpp"
#include "services/allocation_trace.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ps5::services {
inline constexpr std::string_view reserve_virtual_range_nid = "7oxv3PPCumo";
inline constexpr std::string_view munmap_nid = "cQke9UuBQOk";

// AnyPS5 7251c7a8 core/libs/prx/libkernel/DirectMemory/Export.cpp:164-178,
// 486-503,535-543 and DirectMemory.cpp:359-365,2107-2184. This subset
// records unbacked reservations only. The session must keep this high arena
// disjoint from all engine mappings. No range here grants guest access.
class ScopedVm {
    static constexpr uint32_t fixed = 0x10, no_overwrite = 0x80, no_coalesce = 0x400000;
public:
    template<class A> void checkpoint(A& ar) {
        // Preserve the original fixed prefix. Older readers reject larger
        // counts before touching the additional live reservations.
        constexpr size_t prefix = 256;
        for (size_t i = 0; i < prefix; ++i) ar(ranges[i]);
        // Keep the unnamed representation intact. An out-of-range count
        // marks the optional table of labels on live reservations.
        size_t tag = names.empty() ? count : max_ranges + 1;
        ar(tag);
        if (tag == max_ranges + 1) ar(count);
        else count = tag;
        if (count > max_ranges) throw std::runtime_error("checkpoint_vm_limit");
        for (size_t i = prefix; i < count; ++i) ar(ranges[i]);
        if (tag == max_ranges + 1) {
            size_t size = names.size();
            ar(size);
            if (!size || size > max_ranges) throw std::runtime_error("checkpoint_vm_names");
            names.resize(size);
            uint64_t previous{};
            for (auto& name : names) {
                ar(name.start);
                ar(name.end);
                for (auto& byte : name.text) ar(byte);
                if (name.start < previous || name.end <= name.start || name.text.back() ||
                    !contains(name.start, name.end - name.start)) throw std::runtime_error("checkpoint_vm_name");
                previous = name.end;
            }
        } else names.clear();
    }

    static constexpr uint64_t page = 0x4000;
    // AnyPS5 7251c7a8 core/libs/prx/libc/src/GuestArena.cpp:61-63.
    // Use only [SystemReservedEnd, ApplicationAreaEnd) in guest coordinates.
    static constexpr uint64_t base = 0x1000000000ull;
    static constexpr uint64_t end = 0xfc00000000ull;
    static constexpr uint64_t capacity = end - base;
    // Small independent CPU buffers can exhaust reservation metadata well
    // before the direct mapping byte budget. Keep staged copies bounded.
    static constexpr size_t max_ranges = 1024;

    void validate_checkpoint() const {
        uint64_t previous = base;
        for (size_t i = 0; i < count; ++i) {
            const auto& r = ranges[i];
            if (r.start < previous || r.end <= r.start || r.end > end || (r.start | r.end) % page)
                throw std::runtime_error("checkpoint_vm_range");
            previous = r.end;
        }
    }

    bool query_range(uint64_t address, bool next, uint64_t& start, uint64_t& stop) const {
        for (size_t i = 0; i < count; ++i) {
            const auto& range = ranges[i];
            if (address >= range.end) continue;
            if (!next && address < range.start) return false;
            start = range.start;
            stop = range.end;
            return true;
        }
        return false;
    }

    uint32_t reserve(cpu::GuestMemory& memory, uint64_t slot, uint64_t length,
                     uint32_t flags, uint64_t alignment) {
        static_assert(std::endian::native == std::endian::little);
        using Word = std::array<uint8_t, 8>;
        Word bytes{};
        if (!slot || slot > UINT64_MAX - 7 || (slot < end && slot + 7 >= base) ||
            memory.read(slot, bytes) != cpu::CopyResult::ok) return fault;
        if (!alignment) alignment = page;
        if (!length || length % page || alignment < page || !std::has_single_bit(alignment) ||
            (flags & ~(fixed | no_overwrite | no_coalesce))) return invalid;
        if (length > capacity || alignment > capacity || count == max_ranges) return exhausted;

        const auto hint = std::bit_cast<uint64_t>(bytes);
        // Fixed requests may take free space only. Never replace, refine or
        // merge an existing reservation, even if the caller allows overwrite.
        const bool exact = hint && (flags & fixed);
        if (exact && (hint % alignment || hint > UINT64_MAX - length)) return invalid;
        if (exact && (hint < base || hint >= end || length > end - hint)) return exhausted;

        // GuestArena.cpp:129-133,457-476. Prefer space at or above the
        // hint, falling back to the start of our arena for non-fixed requests.
        auto align = [&](uint64_t at) { return (at + alignment - 1) & ~(alignment - 1); };
        auto find = [&](uint64_t start) -> uint64_t {
            if (start >= end) return 0;
            auto cursor = align(std::max(start, base));
            for (size_t i = 0; i < count; ++i) {
                const auto& range = ranges[i];
                if (cursor <= range.start && length <= range.start - cursor) return cursor;
                if (cursor < range.end) cursor = align(range.end);
            }
            return cursor < end && length <= end - cursor ? cursor : 0;
        };
        auto address = find(hint);
        if (exact && address != hint) {
            AllocationTrace::event("reservation_overlap");
            return exhausted;
        }
        if (!address && hint > base) address = find(base);
        if (!address) return exhausted;
        auto first = ranges.begin();
        auto last = first + count;
        auto insertion = std::ranges::lower_bound(first, last, address, {}, &Range::start);

        // The memory API checks the entire slot. No fallible operation may
        // remain after publishing the guest pointer.
        if (memory.write(slot, std::bit_cast<Word>(address)) != cpu::CopyResult::ok)
            return fault;
        std::move_backward(insertion, last, last + 1);
        *insertion = {address, address + length};
        ++count;
        return 0;
    }

    // No-coalesce affects the resulting view, not the choice of address.
    static bool can_place_direct(uint32_t flags) { return !(flags & ~no_coalesce); }

    // Non-fixed direct mappings need a fresh reservation. The guest is
    // paused while the fixed mapper checks physical ownership and access.
    // Restore both the address slot and the arena on a rejected request.
    uint32_t map_anywhere(cpu::GuestMemory& memory, cpu::Registers args, auto&& install) {
        const auto flags = uint32_t(args.rcx);
        if (!can_place_direct(flags)) return invalid;
        std::array<uint8_t, 8> hint{};
        if (!args.rdi || memory.read(args.rdi, hint) != cpu::CopyResult::ok) return fault;
        const auto before = *this;
        if (auto result = reserve(memory, args.rdi, args.rsi, flags, args.r9)) return result;
        args.rcx = fixed | flags;
        const auto result = install(args);
        if (result) {
            *this = before;
            if (memory.write(args.rdi, hint) != cpu::CopyResult::ok)
                throw std::runtime_error("direct_address_restore_failed");
        }
        return result;
    }

    bool contains(uint64_t start, uint64_t size) const {
        if (!size) return false;
        for (size_t i = 0; i < count; ++i)
            if (start >= ranges[i].start && start < ranges[i].end && size <= ranges[i].end - start)
                return true;
        return false;
    }

    // AnyPS5 7251c7a8 DirectMemory/Export.cpp. Range names refine queries
    // without granting access or changing the underlying reservation.
    uint32_t name_range(uint64_t start, uint64_t size, std::array<uint8_t, 32> text) {
        if (!start || size > UINT64_MAX - start) return invalid;
        if (!size) return 0;
        if (!contains(start, size)) return 0x8002000d;
        const auto stop = start + size;
        std::vector<Name> next;
        for (const auto& entry : names) {
            if (entry.end <= start || entry.start >= stop) next.push_back(entry);
            else {
                if (entry.start < start) next.push_back({entry.start, start, entry.text});
                if (entry.end > stop) next.push_back({stop, entry.end, entry.text});
            }
        }
        if (next.size() >= max_ranges) return exhausted;
        next.insert(std::ranges::lower_bound(next, start, {}, &Name::start), Name{start, stop, text});
        names.swap(next);
        return 0;
    }

    void apply_name(uint64_t at, uint64_t& start, uint64_t& stop, uint8_t (&out)[32]) const {
        for (const auto& entry : names) {
            if (entry.end <= at) start = std::max(start, entry.end);
            else if (at < entry.start) { stop = std::min(stop, entry.start); break; }
            else {
                start = std::max(start, entry.start);
                stop = std::min(stop, entry.end);
                std::ranges::copy(entry.text, out);
                break;
            }
        }
    }

    // Only an exact live reservation can be removed. No unmapping of guest
    // pages, partial releases, or releases spanning adjacent reservations.
    uint32_t munmap(uint64_t address, uint64_t length) {
        for (size_t i = 0; i < count; ++i) {
            if (ranges[i].start != address || ranges[i].end - address != length) continue;
            std::erase_if(names, [&](const Name& entry) {
                return entry.start >= address && entry.start < address + length;
            });
            std::move(ranges.begin() + i + 1, ranges.begin() + count, ranges.begin() + i);
            --count;
            return 0;
        }
        return invalid;
    }

private:
    // libkernel/KernelErrors.hpp (EINVAL, EFAULT, ENOMEM).
    static constexpr uint32_t invalid = 0x80020016, fault = 0x8002000e, exhausted = 0x8002000c;
    struct Range { uint64_t start, end; };
    struct Name { uint64_t start, end; std::array<uint8_t, 32> text; };
    std::vector<Name> names;
    std::array<Range, max_ranges> ranges{};
    size_t count{};
};
}
