#pragma once
#include "services/scoped_map.hpp"
#include "services/scoped_shader.hpp"
#include "services/scoped_vm.hpp"

namespace ps5::services {
// Session-owned program storage. Charge both direct and mapped memory.
// Each call can stage one allocation. Successful registrations place
// their header last, so no separate allocator cursor survives a checkpoint.
struct ScopedFusionStorage {
    cpu::Engine& engine;
    ScopedVm& vm;
    ScopedDirect& direct;
    ScopedMap& maps;
    const ScopedShader& shaders;
    uint64_t pending{}, requested{}, fresh{};

    static constexpr uint64_t slab = 4u << 20, page = ScopedDirect::page;
    static constexpr auto rollback_error = "shader_storage_rollback_failed";

    static void validate(cpu::Engine& engine, const ScopedVm& vm, const ScopedDirect& direct,
                         const ScopedMap& maps, const ScopedShader& shaders) {
        for (const auto& m : maps.mappings) {
            if (m.flags != ScopedMap::shader_flag) continue;
            if (m.protection != 0x12 || m.type_override != UINT32_MAX ||
                (m.address | m.size) % page || !vm.contains(m.address, m.size) ||
                !direct.contains(m.physical, m.size) || !engine.gpu_readable(m.address, m.size) ||
                engine.gpu_writable(m.address, m.size))
                throw std::runtime_error("checkpoint_shader_storage");
            shaders.last_header_end(m.address, m.size);
        }
    }

    // Private result slot for the same placement algorithms as guest calls.
    struct Slot final : cpu::GuestMemory {
        uint64_t value{};
        cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
            if (at != 8 || out.size() != 8) return cpu::CopyResult::unmapped;
            std::memcpy(out.data(), &value, 8);
            return cpu::CopyResult::ok;
        }
        cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
            if (at != 8 || in.size() != 8) return cpu::CopyResult::unmapped;
            std::memcpy(&value, in.data(), 8);
            return cpu::CopyResult::ok;
        }
    };

    uint64_t allocate(uint64_t bytes) {
        if (pending || !bytes || bytes > (8u << 20) + (64u << 10)) return 0;
        requested = bytes;
        for (const auto& m : maps.mappings) {
            if (m.flags != ScopedMap::shader_flag) continue;
            const auto at = (shaders.last_header_end(m.address, m.size) + 255) & ~uint64_t{255};
            if (bytes <= m.size && at - m.address <= m.size - bytes)
                return pending = at;
        }
        const auto length = std::max(slab, (bytes + page - 1) & ~(page - 1));
        if (maps.used > maps.active_budget || length > maps.active_budget - maps.used) return 0;
        maps.mappings.reserve(maps.mappings.size() + 1);
        auto staged = vm;
        Slot slot;
        if (staged.reserve(slot, 8, length, 0, page)) return 0;
        const auto at = slot.value;
        if (maps.overlaps_virtual(at, length) || shaders.last_header_end(at, length) != at) return 0;
        if (direct.dispatch(scoped_direct_nids[1], slot, {.rdi=length, .rsi=page, .rdx=3, .rcx=8})) return 0;
        const auto physical = slot.value;
        try {
            engine.map(at, length, 6);
            try {
                engine.protect_gpu_readonly(at, length);
            } catch (...) {
                engine.unmap_data(at, length);
                throw;
            }
        } catch (...) {
            if (direct.dispatch(scoped_direct_nids[2], slot, {.rdi=physical, .rsi=length}))
                throw std::runtime_error(rollback_error);
            throw;
        }
        maps.mappings.push_back({at, physical, length, 0x12, ScopedMap::shader_flag});
        maps.used += length;
        vm = staged;
        fresh = at;
        return pending = at;
    }

    void release(uint64_t at, uint64_t bytes) {
        if (!pending || at != pending || bytes != requested) throw std::runtime_error(rollback_error);
        if (fresh) {
            if (maps.mappings.empty() || maps.mappings.back().address != fresh ||
                maps.mappings.back().flags != ScopedMap::shader_flag)
                throw std::runtime_error(rollback_error);
            const auto m = maps.mappings.back();
            engine.unmap_data(m.address, m.size);
            Slot slot;
            if (direct.dispatch(scoped_direct_nids[2], slot, {.rdi=m.physical, .rsi=m.size}) ||
                vm.munmap(m.address, m.size)) throw std::runtime_error(rollback_error);
            maps.mappings.pop_back();
            maps.used -= m.size;
        }
        fresh = pending = requested = 0;
    }
};
}
