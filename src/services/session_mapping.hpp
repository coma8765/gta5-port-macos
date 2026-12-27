#pragma once

#include "ps5/cpu.hpp"

#include <atomic>
#include <optional>

namespace ps5::services {
// A reservation or physical offset alone never grants access. Both allocators
// expose only committed, single-owner views in guest coordinates.
struct DirectView {
    uint64_t address, length;
    uint32_t protection;
    bool ordinary = true;

    bool contains(uint64_t at, uint64_t bytes) const {
        return address && bytes && at >= address && bytes <= length && at - address <= length - bytes;
    }
    bool device_only() const { return protection == 0x30; }
    bool cpu_storage() const { return ordinary && (protection == 2 || protection == 3 || protection == 0xc2); }
    uint64_t size() const { return length; }

    // CPU writes imply reads. A GPU read grant need not include writes.
    void protect_shared(cpu::Engine& engine) const {
        if ((protection & 2) && !(protection & 0x20)) engine.protect_gpu_readonly(address, length);
        else engine.protect_data(address, length, (protection & 2) ? 6 : 4);
    }

    // The engine owns fresh zeroed storage. Never stage a second host buffer
    // or create a CPU alias for device-only memory.
    void install(cpu::Engine& engine) const {
        if (device_only()) return engine.map_gpu_only(address, length);
        engine.map(address, length, (protection & 2) ? 6 : 4);
        if (!(protection & 0x10)) return;
        try {
            protect_shared(engine);
        } catch (...) {
            engine.unmap_data(address, length);
            throw;
        }
    }
};

// Host-only identity. Never restore a pending submission's generation from
// a checkpoint or reuse one when a staged copy replaces the live table.
inline uint64_t next_mapping_generation() {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

template<class Owner>
class SessionMapping {
    auto view(uint64_t at, uint64_t bytes) const {
        return static_cast<const Owner&>(*this).direct_view(at, bytes);
    }
public:
    bool owns_virtual(uint64_t at, uint64_t bytes) const {
        return view(at, bytes).has_value();
    }
    // Audio storage must be CPU-only, ordinary and unretyped.
    bool cpu_contains(uint64_t at, uint64_t bytes) const {
        const auto v = view(at, bytes);
        return v && v->cpu_storage();
    }
    bool device_only(uint64_t at, uint64_t bytes) const {
        const auto v = view(at, bytes);
        return v && v->device_only();
    }
    bool gpu_contains(uint64_t at, uint64_t bytes) const {
        const auto v = view(at, bytes);
        return v && (v->protection & 0x10);
    }
    bool gpu_readable(const cpu::Engine& engine, uint64_t at, uint64_t bytes) const {
        return gpu_contains(at, bytes) && engine.gpu_readable(at, bytes);
    }
    bool gpu_writable(const cpu::Engine& engine, uint64_t at, uint64_t bytes) const {
        const auto v = view(at, bytes);
        return v && (v->protection & 0x20) && engine.gpu_writable(at, bytes);
    }
};
}
