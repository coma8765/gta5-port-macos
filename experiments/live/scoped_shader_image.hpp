#pragma once

#include "ps5/loader.hpp"
#include "services/heap.hpp"
#include "services/scoped_map.hpp"

namespace ps5::runtime::live_profile {
// Registration may consume CPU-only metadata, but the program itself must
// be visible to the GPU. Never combine adjacent owners to cover a range.
inline bool owns_shader_range(cpu::Engine& engine, const services::ScopedMap& mappings,
                              const services::Heap& heap, const loader::Plan& plan,
                              uint64_t address, uint64_t length, bool code) {
    if (!length || !address || address > UINT64_MAX - length) return false;
    if (code && !engine.gpu_readable(address, length)) return false;
    if (mappings.owns_virtual(address, length)) return true;
    if (!code && heap.contains(address, length)) return true;
    if (plan.modules.empty()) return false;
    const auto& image = plan.modules.front();
    if (address < image.bias) return false;
    const auto offset = address - image.bias;
    return std::ranges::any_of(image.module.segments, [&](const auto& segment) {
        return (segment.flags == 6 || (code && segment.flags == 4)) &&
               offset >= segment.vaddr && length <= segment.memsz &&
               offset - segment.vaddr <= segment.memsz - length;
    });
}
}
