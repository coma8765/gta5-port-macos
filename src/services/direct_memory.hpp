#pragma once

#include "ps5/cpu.hpp"
#ifdef PS5_ARM_CAPTURE_REFRESH
#include "cpu/arm_capture_refresh.hpp"
#endif
#include "services/libc_binding.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>

namespace ps5::services {
// DNNDHH/PS5-3.20_Libs@b2a77c09cd71c01f34c790cfbe98c751a13262ad
// libkernel.c:8253,8551.
inline constexpr auto direct_allocate_nid = "B+vc2AO2Zrc";
inline constexpr auto direct_map_nid = "NcaWUxfMNIQ";

inline bool direct_allocate_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", direct_allocate_nid);
}
inline bool direct_map_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libkernel.prx", direct_map_nid);
}

// boykopovar/AnyPS5@18251e626141b2f8d3b6e8459270738d8a61b1d1
// core/libs/prx/libkernel/DirectMemory/Export.cpp:329-348,448-458,
// MemoryPool.cpp:60-90 and DirectMemory.cpp:1554-1570.
// Guest offsets are session-local. Limit this model to one named mapping
// of each whole type-12 allocation. No release, fixed mappings or aliases.
class DirectMemory {
    struct Allocation {
        uint64_t size;
        std::unique_ptr<uint8_t[]> backing;
        uint64_t address{};
        bool cpu_only{};
        std::array<uint8_t, 32> name{};
    };
    std::map<uint64_t, Allocation> allocations;
    uint64_t next_physical{}, next_virtual{base};
    uint64_t worker_physical{capacity}, worker_virtual{worker_base};

    static uint64_t aligned(uint64_t start, uint64_t size, uint64_t alignment, uint64_t limit) {
        constexpr uint64_t page = 16384;
        if (!alignment) alignment = page;
        if (!size || size % page || alignment < page || alignment > capacity ||
            !std::has_single_bit(alignment))
            throw std::runtime_error("invalid_direct_range");
        const auto address = (start + alignment - 1) & ~(alignment - 1);
        if (address >= limit || size > limit - address)
            throw std::runtime_error("direct_memory_exhausted");
        return address;
    }

    static void store(cpu::GuestMemory& memory, uint64_t output, uint64_t value) {
        static_assert(std::endian::native == std::endian::little);
        const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(value);
        if (!output || memory.write(output, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("direct_output_unwritable");
    }

    static std::array<uint8_t, 32> read_name(cpu::GuestMemory& memory, uint64_t name) {
        std::array<uint8_t, 32> bytes{};
        for (size_t i = 0; i < bytes.size(); ++i) {
            if (!name || name > UINT64_MAX - i ||
                memory.read(name + i, std::span(bytes).subspan(i, 1)) != cpu::CopyResult::ok)
                throw std::runtime_error("direct_name_unreadable");
            if (!bytes[i]) return bytes;
        }
        throw std::runtime_error("unsupported_direct_name");
    }

public:
    static constexpr uint64_t base = 0x52000000;
    // Reserve enough offset space for two 4K color targets plus command
    // storage. The backing is allocated only on a supported request.
    static constexpr uint64_t capacity = 128 * 1024 * 1024;
    static_assert(base + capacity <= 0x60000000);

    // CPU-only worker storage uses a disjoint offset range and guest arena.
    // Each request still has the ordinary per-allocation limit.
    static constexpr uint64_t worker_base = 0x20000000;
    static constexpr uint64_t worker_capacity = 384 * 1024 * 1024;
    static_assert(worker_base + worker_capacity <= 0x50000000);

    // GPU registration requires an entire GPU-visible allocation owned by this
    // session. Adjacent mappings do not form one larger surface.
    bool mapped(uint64_t address, uint64_t size) const {
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Leaf refresh(cpu::CaptureRefresh::ownership);
#endif
        if (!address || !size) return false;
        for (const auto& [_, allocation] : allocations) {
            if (!allocation.cpu_only && allocation.address == address && allocation.size == size)
                return true;
        }
        return false;
    }

    // Capture may read a subrange of one mapped GPU allocation. A
    // reserved physical offset has no virtual address until map_named
    // commits. Engine GPU permissions are an independent requirement.
    [[nodiscard]] bool gpu_contains(uint64_t address, uint64_t size) const {
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Leaf refresh(cpu::CaptureRefresh::ownership);
#endif
        if (!size) return false;
        for (const auto& [_, allocation] : allocations) {
            if (allocation.cpu_only || !allocation.address || address < allocation.address) continue;
            if (size <= allocation.size && address - allocation.address <= allocation.size - size)
                return true;
        }
        return false;
    }

    // Guest CPU ranges may start inside one live CPU-only mapping. Check
    // the offset by subtraction so a wrapped end cannot pass.
    bool cpu_contains(uint64_t address, uint64_t size) const {
#ifdef PS5_ARM_CAPTURE_REFRESH
        cpu::CaptureRefresh::Leaf refresh(cpu::CaptureRefresh::ownership);
#endif
        if (!size) return false;
        for (const auto& [_, allocation] : allocations) {
            if (allocation.cpu_only && address >= allocation.address && size <= allocation.size &&
                address - allocation.address <= allocation.size - size)
                return true;
        }
        return false;
    }

    uint32_t allocate(cpu::GuestMemory& memory, uint64_t size, uint64_t alignment,
                      uint64_t type, uint64_t output, bool worker = false) {
        if (type != 12) throw std::runtime_error("unsupported_direct_type");
        if (size > capacity) throw std::runtime_error("direct_memory_exhausted");
        auto& cursor = worker ? worker_physical : next_physical;
        const auto offset = aligned(cursor, size, alignment, worker ? capacity + worker_capacity : capacity);
        auto [it, added] = allocations.emplace(offset, Allocation{size, std::make_unique<uint8_t[]>(size)});
        if (!added) throw std::runtime_error("direct_allocation_conflict");
        try {
            store(memory, output, offset);
        } catch (...) {
            allocations.erase(it);
            throw;
        }
        cursor = offset + size;
        return 0;
    }

    // OpenAGC/OpenAGC@3c7e8072f0d7684e930454794fd5c02056946d73
    // examples/cube/ps5_platform.c:14-17. 0x32 requests CPU RW and GPU RW.
    // The paused runtime installs non-executable RW pages, copies the backing
    // and marks GPU visibility only for the default profile. CPU-only
    // mapping requires explicit opt-in and the exact observed protection.
    template<class Map>
    uint32_t map_named(cpu::GuestMemory& memory, uint64_t output, uint64_t size,
                       uint64_t protection, uint64_t flags, uint64_t physical,
                       uint64_t alignment, uint64_t name, Map map, bool cpu_only = false) {
        if (protection != (cpu_only ? 2u : 0x32u) || flags)
            throw std::runtime_error("unsupported_direct_mapping");
        auto it = allocations.find(physical);
        if (it == allocations.end() || size != it->second.size || !it->second.backing)
            throw std::runtime_error("invalid_direct_allocation");
        auto& allocation = it->second;
        const bool worker = physical >= capacity;
        if (worker && !cpu_only) throw std::runtime_error("unsupported_direct_mapping");
        auto& cursor = worker ? worker_virtual : next_virtual;
        const auto address = aligned(cursor, size, alignment, worker ? worker_base + worker_capacity : base + capacity);
        const auto label = read_name(memory, name);
        std::array<uint8_t, 8> hint{};
        if (!output || memory.read(output, hint) != cpu::CopyResult::ok ||
            std::bit_cast<uint64_t>(hint) != 0)
            throw std::runtime_error("unsupported_direct_hint");
        // Check write access before installing the separate guest mapping.
        store(memory, output, 0);
        map(address, std::span<const uint8_t>(allocation.backing.get(), size));
        store(memory, output, address);
        allocation.address = address;
        allocation.cpu_only = cpu_only;
        allocation.name = label;
        allocation.backing.reset();
        cursor = address + size;
        return 0;
    }
};
}
