#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/compiled_draw.hpp"
#include "gpu/shader/graphics_users.hpp"

#include <array>
#include <cstring>

namespace ps5::gpu {
// Buffer views borrow the validated snapshots in descriptor-array order.
// Texture storage, sampler interpretation and visibility across preceding
// writes are checked separately by the owner of the ordered render pass.
struct IndexedStageResources {
    std::vector<BufferView> buffers;
    std::vector<std::array<Word, 8>> images;
    std::vector<std::array<Word, 4>> samplers;
};

// The caller verifies the compiled module against its captured program and
// reflected Metal ABI. This adapter handles direct, read-only stage users.
inline IndexedStageResources resolve_indexed_stage_resources(
        const CompiledModule& module, const IndexedDrawStep& draw, std::span<const Snapshot> snapshots) {
    const auto at = draw.indices.draw_offset;
    auto require = [at](bool valid, const char* reason) {
        if (!valid) throw Error{reason, at, 0, 0, "resource"};
    };
    const bool vertex = module.stage == CompiledStage::vertex;
    require((vertex || module.stage == CompiledStage::fragment) && module.runtime_abi == 14 &&
            !module.physical_addresses && !module.physical_address_abi && !module.runtime_image_count &&
            module.specialization.empty(), "unsupported_indexed_stage_abi");
    const Word reg = vertex ? 0x2cc8 : 0x2c08;
    const auto lo = register_value(draw.registers, reg), hi = register_value(draw.registers, reg + 1);
    require(lo && hi && module.guest_entry &&
            module.guest_entry == ((Address(*hi & 255) << 40) | (Address(*lo) << 8)),
            "indexed_stage_entry_mismatch");

    const auto users = graphics_users(draw, vertex);
    const CompiledBinding *storage = nullptr, *images = nullptr, *samplers = nullptr;
    for (const auto& b : module.bindings) {
        require(!b.descriptor_set && b.count && b.count <= users.words.size() / 4,
                "invalid_indexed_binding_count");
        if (b.role == CompiledBindingRole::guest_buffers) {
            require(!storage && b.kind == CompiledBindingKind::storage_buffer &&
                    b.binding == (vertex ? 0u : 65u) && b.guest_descriptor.size() == b.count * 4 &&
                    b.buffer_extent.size() == b.count && b.buffer_read_bound.size() == b.count &&
                    b.buffer_written.size() == b.count && b.buffer_atomic.size() == b.count &&
                    !b.image_shape && b.image_samplers.empty(), "invalid_indexed_storage_layout");
            storage = &b;
        } else {
            require(!vertex && b.buffer_extent.empty() && b.buffer_read_bound.empty() &&
                    b.buffer_written.empty() && b.buffer_atomic.empty(), "unsupported_indexed_binding");
            if (b.role == CompiledBindingRole::guest_images) {
                require(!images && b.kind == CompiledBindingKind::sampled_image && b.binding == 68 &&
                        b.image_shape == 1 && b.guest_descriptor.size() == b.count * 8 &&
                        b.image_samplers.size() == b.count, "invalid_indexed_image_layout");
                images = &b;
            } else {
                require(!samplers && b.role == CompiledBindingRole::guest_samplers &&
                        b.kind == CompiledBindingKind::sampler && b.binding == 122 &&
                        b.guest_descriptor.size() == b.count * 4 && !b.image_shape &&
                        b.image_samplers.empty(), "invalid_indexed_sampler_layout");
                samplers = &b;
            }
        }
    }
    require(bool(images) == bool(samplers), "missing_indexed_sampling_pair");

    // AnyPS5 7251c7a8 BindingAllocator and EmitMemoryOffsets: sorted active
    // user dwords followed by one byte offset per buffer, padded to a word.
    // We bind each guest base directly and cannot accept a second offset.
    const auto& slots = module.shader_data_user_words;
    const size_t tail = storage ? (storage->count + 3) / 4 : 0;
    require(!module.push_offset && slots.size() <= users.words.size() &&
            module.memory_offset_dword == slots.size() && module.shader_data_dwords == slots.size() + tail &&
            module.push_constants.size() == module.shader_data_dwords * 4 &&
            module.push_constants.size() <= (vertex ? 124u : 128u), "invalid_indexed_push_layout");
    std::array<bool, 32> available{};
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto slot = slots[i];
        require(slot < users.words.size() && (!i || slots[i-1] < slot) &&
                !std::memcmp(module.push_constants.data() + 4*i, &users.words[slot], 4),
                "indexed_push_user_mismatch");
        available[slot] = true;
    }
    for (size_t i = 4 * slots.size(); i < module.push_constants.size(); ++i)
        require(!module.push_constants[i], "unsupported_indexed_memory_offset");

    // Never search unrelated captured bytes or the other stage's bank for
    // matching descriptors. Scalar float4 loads omit the control word in
    // reflection, the same normalization used by ordered_fragment_resources.
    auto descriptor = [&]<size_t N>(const CompiledBinding& b, size_t element) {
        std::array<Word, N> value{};
        std::copy_n(b.guest_descriptor.begin() + N * element, N, value.begin());
        if (b.role == CompiledBindingRole::guest_buffers && !value[3]) {
            require(value[1] >> 16 == 16, "invalid_indexed_scalar_stride");
            value[3] = 0x4dfac;
        }
        for (size_t i = 0; i + N <= users.words.size(); i += 4) {
            if (!std::equal(value.begin(), value.end(), users.words.begin() + i) ||
                !std::all_of(available.begin() + i, available.begin() + i + N, [](bool x) { return x; })) continue;
            std::fill_n(available.begin() + i, N, false);
            return value;
        }
        throw Error{"indexed_descriptor_mismatch", at, 0, N * 4, "resource"};
    };

    IndexedStageResources result;
    if (images) {
        for (Word i = 0; i < images->count; ++i) {
            const auto mask = images->image_samplers[i];
            require(mask && !(mask >> samplers->count), "invalid_indexed_image_sampler");
            result.images.push_back(descriptor.template operator()<8>(*images, i));
        }
        for (Word i = 0; i < samplers->count; ++i)
            result.samplers.push_back(descriptor.template operator()<4>(*samplers, i));
    }
    size_t remaining = max_compiled_draw_bytes;
    for (Word i = 0; storage && i < storage->count; ++i) {
        require(!storage->buffer_written[i] && !storage->buffer_atomic[i], "indexed_storage_write");
        const auto v = descriptor.template operator()<4>(*storage, i);
        const Address base = v[0] | (Address(v[1] & 65535) << 32);
        const Word stride = v[1] >> 16, records = v[2];
        const Address bytes = Address(stride) * records;
        const auto extent = storage->buffer_extent[i], bound = storage->buffer_read_bound[i];
        require(base && !(base % 4) && stride && stride < 0x4000 && !(stride % 4) && records &&
                extent && !(extent % 4) && extent <= bytes && (!bound || bound == extent) &&
                bytes <= remaining, "invalid_indexed_storage_extent");
        // An extent without a read bound is only a minimum. Require the
        // entire V# even for dynamic indexing and expose its exact length.
        try {
            result.buffers.push_back({base, stride, records, resource_range(base, bytes, snapshots)});
        } catch (Error& error) {
            error.offset = at;
            throw;
        }
        remaining -= bytes;
    }
    return result;
}
}
