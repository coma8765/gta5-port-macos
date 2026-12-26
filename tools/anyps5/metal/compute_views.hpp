#pragma once
#include "spirv_msl.hpp"
#include <bitset>
#include <map>
#include <set>
#include <stdexcept>

namespace bridge {
// SPIRV-Cross represents duplicate discrete bindings as one void pointer.
// That loses the array dimension for different element views of a buffer
// table. Give each view its own Metal array, keeping one logical binding
// for the caller to populate with the same buffers at both slot ranges.
inline std::string compile_compute_views(spirv_cross::CompilerMSL& compiler) {
    const auto active = compiler.get_active_interface_variables();
    const auto resources = compiler.get_shader_resources(active);
    using Key = std::pair<uint32_t,uint32_t>;
    std::set<Key> used;
    for (auto id : active) {
        if (compiler.has_decoration(id,spv::DecorationBinding))
            used.emplace(compiler.get_decoration(id,spv::DecorationDescriptorSet),
                         compiler.get_decoration(id,spv::DecorationBinding));
    }
    std::map<Key,uint32_t> counts;
    std::map<uint32_t,uint32_t> restore;
    for (const auto& r : resources.storage_buffers) {
        if (!compiler.has_decoration(r.id,spv::DecorationDescriptorSet) ||
            !compiler.has_decoration(r.id,spv::DecorationBinding))
            throw std::runtime_error("missing_spirv_descriptor_location");
        const auto set = compiler.get_decoration(r.id,spv::DecorationDescriptorSet);
        const auto binding = compiler.get_decoration(r.id,spv::DecorationBinding);
        const auto& t = compiler.get_type(r.type_id);
        if (!t.array.empty() && (t.array.size()!=1 || !t.array_size_literal[0] || !t.array[0]))
            throw std::runtime_error("unsupported_descriptor_array_shape");
        const uint32_t count = t.array.empty() ? 1 : t.array[0];
        if (count > 31) throw std::runtime_error("compute_buffer_slot_overflow");
        const auto [it,first] = counts.emplace(Key{set,binding},count);
        if (first) continue;
        if (it->second != count || count == 1)
            throw std::runtime_error("unsupported_compute_buffer_alias");
        uint32_t available = 0;
        while (used.contains({set,available})) ++available;
        used.emplace(set,available);
        restore.emplace(r.id,binding);
        compiler.set_decoration(r.id,spv::DecorationBinding,available);
    }
    auto source = compiler.compile();
    for (auto [id,binding] : restore)
        compiler.set_decoration(id,spv::DecorationBinding,binding);
    std::bitset<31> slots;
    const auto reserve = [&](uint32_t first, uint32_t count) {
        if (first >= slots.size() || count > slots.size() - first)
            throw std::runtime_error("compute_buffer_slot_overflow");
        for (uint32_t i = first; i < first + count; ++i) {
            if (slots.test(i)) throw std::runtime_error("compute_buffer_slot_collision");
            slots.set(i);
        }
    };
    if (compiler.needs_buffer_size_buffer())
        reserve(compiler.get_msl_options().buffer_size_buffer_index,1);
    const auto buffers = [&](const auto& list) {
        for (const auto& r : list) {
            const auto& t = compiler.get_type(r.type_id);
            if (!t.array.empty() && (t.array.size()!=1 || !t.array_size_literal[0] || !t.array[0]))
                throw std::runtime_error("unsupported_descriptor_array_shape");
            reserve(compiler.get_automatic_msl_resource_binding(r.id),t.array.empty() ? 1 : t.array[0]);
        }
    };
    buffers(resources.storage_buffers);
    buffers(resources.uniform_buffers);
    buffers(resources.push_constant_buffers);
    return source;
}
}
