#pragma once

#include "gpu/buffer_view.hpp"
#include "gpu/compiled_draw.hpp"
#include "gpu/dcc.hpp"
#include "gpu/indexed_data_image.hpp"
#include "gpu/indexed_mesh.hpp"
#include "gpu/indexed_mip.hpp"
#include "gpu/indexed_sampled_volume.hpp"
#include "gpu/indexed_user_data.hpp"
#include "gpu/shader/graphics_users.hpp"

#include <array>
#include <cstring>
#include <utility>

namespace ps5::gpu {
// Metal permits sixteen sampler slots per stage, including EUD and shader constants.
inline constexpr size_t indexed_sampler_limit = 16;
// Bound each extended image group to a full table of eight-dword T#s.
// Active entries still consume distinct declared direct or EUD slots.
inline constexpr size_t indexed_image_limit = indexed_pixel_eud_words / 8;

// Buffer views borrow the validated snapshots in descriptor-array order.
// Texture storage, sampler interpretation and visibility across preceding
// writes are checked separately by the owner of the ordered render pass.
struct IndexedStageResources {
    std::vector<BufferView> buffers;
    std::vector<std::array<Word, 8>> images;
    std::vector<std::array<Word, 4>> samplers;
    // Borrowed from the authenticated module, in shader read order.
    // Empty unless the stage has an explicit FlattenedSrt binding.
    std::span<const uint8_t> eud{};
};

// The caller verifies the compiled module against its captured program and
// reflected Metal ABI. Optional descriptor metadata must belong to that registered
// program. Derived samplers require separate proof from the bound shader.
inline IndexedStageResources resolve_indexed_stage_resources(
        const CompiledModule& module, const IndexedDrawStep& draw, std::span<const Snapshot> snapshots,
        const IndexedDescriptorLayout* layout = nullptr,
        std::span<const std::array<Word,4>> derived_samplers = {},
        const std::vector<bool>& image_active = {}, const std::vector<bool>& sampler_active = {},
        const std::vector<bool>& buffer_active = {}) {
    const auto at = draw.indices.draw_offset;
    auto require = [at](bool valid, const char* reason) {
        if (!valid) throw Error{reason, at, 0, 0, "resource"};
    };
    const bool vertex = module.stage == CompiledStage::vertex;
    // AnyPS5 PipelineSpecialization::MeshLayerBase. Only the zero-based
    // layer view is modeled here. The caller also validates attachment state.
    const bool mesh_pixel = module.stage == CompiledStage::fragment &&
        indexed_mesh_route(draw) &&
        ((!draw.indices.automatic && module.specialization.empty()) ||
         (module.specialization.size() == 1 && module.specialization.front().id == 8237 &&
          module.specialization.front().value == 0));
    require((vertex || module.stage == CompiledStage::fragment) && module.runtime_abi == 14 &&
            !module.physical_addresses && !module.physical_address_abi && !module.runtime_image_count &&
            (module.specialization.empty() || mesh_pixel), "unsupported_indexed_stage_abi");
    if (mesh_pixel) (void)indexed_mesh_plan(draw);
    const Word reg = vertex ? 0x2cc8 : 0x2c08;
    const auto lo = register_value(draw.registers, reg), hi = register_value(draw.registers, reg + 1);
    require(lo && hi && module.guest_entry &&
            module.guest_entry == ((Address(*hi & 255) << 40) | (Address(*lo) << 8)),
            "indexed_stage_entry_mismatch");

    const auto users = graphics_users(draw, vertex);
    // RuntimeAbi::BindingNumber: Main starts at 0, Fragment at 65.
    // Only a caller-verified vertex header can authorize extended resources.
    const Word group = vertex ? 0 : 65;
    const bool vertex_eud = vertex && layout;
    const bool procedural = layout && layout->procedural;
    const bool direct_fetch = layout && layout->direct_fetch;
    if (direct_fetch) {
        const auto& b = layout->direct_buffers;
        require(vertex && !procedural && !draw.indices.automatic && module.vertex_attributes.size()==2 &&
                !layout->words && layout->pointer==0xffff && layout->buffers.empty() &&
                layout->images.empty() && layout->samplers.empty() && layout->direct_samplers.empty() &&
                layout->direct_images==std::vector<Word>{0} && derived_samplers.empty() &&
                (b==std::vector<Word>{8} || b==std::vector<Word>{8,12}) &&
                users.words.size()==12+4*b.size() && (users.words[1]&~255u)==(77u<<20) &&
                !users.words[2] && users.words[3]==0x91b00fac && !users.words[4] &&
                users.words[5]==0x700000 && !users.words[6] && !users.words[7],
                "invalid_indexed_vertex_layout");
        for (auto slot : b)
            require(users.words[slot+1]>>16==16 && users.words[slot+3]==0x4dfac,
                    "invalid_indexed_vertex_layout");
    }
    if (procedural) {
        require(vertex && !draw.indices.automatic && module.vertex_attributes.empty() &&
                !layout->words && layout->pointer == 0xffff && layout->buffers.empty() &&
                layout->images.empty() && layout->samplers.empty() && layout->direct_samplers.empty() &&
                layout->direct_buffers == std::vector<Word>{8} && layout->direct_images == std::vector<Word>{0} &&
                users.words.size() >= 12 && (users.words[3] == 0x90900fac || users.words[3] == 0x90500fac) &&
                ((users.words[1]>>20)&511) == 71 && users.words[11] == 0x4dfac &&
                users.words[9]>>16 == 16 && derived_samplers.empty(), "invalid_indexed_vertex_layout");
        if (users.words[3] == 0x90500fac)
            (void)indexed_mip_layout(std::span<const Word>(users.words).first<8>());
    }
    require(!vertex || vertex_eud || derived_samplers.empty(), "unsupported_indexed_stage_abi");
    if (vertex_eud)
        require(users.first_sgpr == 8 && (direct_fetch || procedural || !(layout->pointer % 2)) &&
                layout->rw_buffers.empty() && layout->direct_rw_buffers.empty() &&
                layout->rw_images.empty() && layout->direct_rw_images.empty(), "invalid_indexed_vertex_layout");
    const CompiledBinding* flat = nullptr;
    const CompiledBinding *storage = nullptr, *images = nullptr, *array_image = nullptr, *samplers = nullptr;
    const CompiledBinding *volume_images = nullptr, *uint_images = nullptr, *shader_data = nullptr;
    for (const auto& b : module.bindings) {
        size_t limit = layout ? 8 : users.words.size() / 4;
        // Slot zero is the push block. Slot 25 is the Metal size table.
        if (mesh_pixel && b.count >= 25 && !buffer_active.empty() &&
            b.role == CompiledBindingRole::guest_buffers)
            limit = 29;
        if (vertex_eud && b.role == CompiledBindingRole::guest_buffers)
            limit = std::min<size_t>(24, layout->buffers.size() + layout->direct_buffers.size());
        if (layout && b.role == CompiledBindingRole::guest_images) limit = indexed_image_limit;
        if (layout && b.role == CompiledBindingRole::guest_samplers) limit = indexed_sampler_limit;
        require(!b.descriptor_set && b.count && b.count <= limit,
                "invalid_indexed_binding_count");
        if (b.role == CompiledBindingRole::guest_buffers) {
            require(!storage && b.kind == CompiledBindingKind::storage_buffer &&
                    b.binding == group && b.guest_descriptor.size() == b.count * 4 &&
                    b.buffer_extent.size() == b.count && b.buffer_read_bound.size() == b.count &&
                    b.buffer_written.size() == b.count && b.buffer_atomic.size() == b.count &&
                    !b.image_shape && b.image_samplers.empty(), "invalid_indexed_storage_layout");
            storage = &b;
        } else {
            require((!vertex || vertex_eud) && b.buffer_extent.empty() && b.buffer_read_bound.empty() &&
                    b.buffer_written.empty() && b.buffer_atomic.empty(), "unsupported_indexed_binding");
            if (b.role == CompiledBindingRole::flattened_srt) {
                require(layout && !mesh_pixel && !flat && b.binding == group + 61 && b.count == 1 &&
                        b.kind == CompiledBindingKind::storage_buffer && !b.image_shape &&
                        b.image_samplers.empty() && b.guest_descriptor.size() == layout->words,
                        "invalid_indexed_flattened_srt");
                flat = &b;
            } else if (b.role == CompiledBindingRole::shader_data) {
                require(!vertex && (mesh_pixel || module.shader_data_dwords > 32) && !shader_data &&
                        b.binding == 127 && b.count == 1 &&
                        b.kind == CompiledBindingKind::storage_buffer && !b.image_shape &&
                        b.image_samplers.empty(), "invalid_indexed_shader_data");
                shader_data = &b;
            } else if (b.role == CompiledBindingRole::guest_images) {
                const bool array = b.binding == group + 4;
                const bool volume = !vertex && b.binding == 72;
                // AnyPS5 7251c7a8 RuntimeAbi::BindingNumber + DescriptorBindingForImage:
                // stage base + sampled uint 8 + 2D dimension 2.
                const bool unsigned_2d = !vertex && b.binding == 75;
                auto& binding = unsigned_2d ? uint_images : volume ? volume_images : array ? array_image : images;
                require(!binding && b.kind == CompiledBindingKind::sampled_image &&
                        (volume ? b.image_shape == 4 : array ? (layout || b.count == 1) && b.image_shape == 2 :
                         (b.binding == group + 3 || unsigned_2d) && b.image_shape == 1) &&
                        b.guest_descriptor.size() == b.count * 8 &&
                        b.image_samplers.size() == b.count, "invalid_indexed_image_layout");
                binding = &b;
            } else {
                require(!samplers && b.role == CompiledBindingRole::guest_samplers &&
                        b.kind == CompiledBindingKind::sampler && b.binding == group + 57 &&
                        b.guest_descriptor.size() == b.count * 4 && !b.image_shape &&
                        b.image_samplers.empty(), "invalid_indexed_sampler_layout");
                samplers = &b;
            }
        }
    }
    if (direct_fetch)
        require(module.bindings.size()==2 && storage && storage->count==layout->direct_buffers.size() &&
                images && images->count==1 && !images->image_samplers.front(), "invalid_indexed_vertex_layout");
    if (procedural)
        require(module.bindings.size()==2 && storage && storage->count==1 && images && images->count==1 &&
                !images->image_samplers.front() && !storage->guest_descriptor[3],
                "invalid_indexed_vertex_layout");
    require(!flat || !vertex || !storage || storage->count < 24, "invalid_indexed_binding_count");
    require(!samplers || images || array_image || volume_images, "missing_indexed_sampling_pair");
    // The caller authenticates both fragment activity arrays. Absent proof
    // keeps every slot active. Image indices follow stage-relative binding order 3,4,7,10.
    const std::array image_bindings{images, array_image, volume_images, uint_images};
    const bool activity = !image_active.empty() || !sampler_active.empty();
    uint64_t inactive_samplers = 0;
    if (activity) {
        size_t image_count = 0;
        for (const auto* binding : image_bindings)
            if (binding) image_count += binding->count;
        require(!vertex && image_active.size() == image_count &&
                sampler_active.size() == (samplers ? samplers->count : 0),
                "invalid_indexed_stage_activity");
        for (size_t i = 0; i < sampler_active.size(); ++i)
            if (!sampler_active[i]) inactive_samplers |= uint64_t{1} << i;
    }
    // ResourceTracker::AddSampler reuses a source across sample sites.
    // Equal constants prove one reflected sampler, even if used repeatedly.
    std::array<std::array<Word,4>,indexed_sampler_limit> derived{};
    size_t derived_count = 0;
    for (const auto& value : derived_samplers) {
        const auto end = derived.begin() + derived_count;
        if (std::find(derived.begin(),end,value) != end) continue;
        require(samplers && derived_count < samplers->count && derived_count < derived.size(),
                "invalid_indexed_sampler_layout");
        derived[derived_count++] = value;
    }

    // AnyPS5 7251c7a8 BindingAllocator and EmitMemoryOffsets: sorted active
    // user dwords followed by one byte offset per buffer, padded to a word.
    // We bind each guest base directly and cannot accept a second offset.
    const auto& slots = module.shader_data_user_words;
    const size_t tail = storage ? (storage->count + 3) / 4 : 0;
    // The mesh draw push reserves bytes 104..127. A spilled fragment
    // constant block carries the same user dwords and packed offsets.
    if (shader_data)
        require(module.push_constants.empty() && shader_data->guest_descriptor.size() == module.shader_data_dwords,
                "invalid_indexed_shader_data");
    const auto payload = shader_data ? std::as_bytes(std::span(shader_data->guest_descriptor)) :
                                       std::as_bytes(std::span(module.push_constants));
    require(!module.push_offset && slots.size() <= users.words.size() &&
            module.memory_offset_dword == slots.size() && module.shader_data_dwords == slots.size() + tail &&
            payload.size() == module.shader_data_dwords * 4 &&
            module.push_constants.size() <= (mesh_pixel ? 104u : vertex ? 124u : 128u), "invalid_indexed_push_layout");
    std::array<bool, 32+indexed_pixel_eud_words> available{};
    for (size_t i = 0; i < slots.size(); ++i) {
        const auto slot = slots[i];
        require(slot < users.words.size() && (!i || slots[i-1] < slot) &&
                !std::memcmp(payload.data() + 4*i, &users.words[slot], 4),
                "indexed_push_user_mismatch");
        available[slot] = true;
    }
    for (size_t i = 4 * slots.size(); i < payload.size(); ++i)
        require(payload[i] == std::byte{}, "unsupported_indexed_memory_offset");

    // Direct shader words and the relocated extended table occupy separate
    // banks. An extended descriptor may only start at a declared Sharp slot.
    using Role = CompiledBindingRole;
    std::array<Word,32+indexed_pixel_eud_words> words{};
    std::ranges::copy(users.words,words.begin());
    std::array<std::optional<Role>,32+indexed_pixel_eud_words> declared{};
    if (procedural || direct_fetch) {
        declared[0] = Role::guest_images;
        for (auto i : layout->direct_buffers) declared[i] = Role::guest_buffers;
    } else if (layout) {
        // DescriptorBindingBuilder subtracts userDataBase from reflected
        // registers. Sharp offsets and the pointer already index words[0].
        const char* invalid = vertex ? "invalid_indexed_vertex_layout" : "invalid_indexed_pixel_layout";
        const auto p = layout->pointer;
        const bool direct_pixel = !vertex && !layout->words && p == 0xffff &&
                                  !layout->direct_images.empty();
        require(direct_pixel || (p < 31 && p+2 <= users.words.size() && available[p] && available[p+1] &&
                layout->words && layout->words <= indexed_pixel_eud_words), invalid);
        std::array<bool,32+indexed_pixel_eud_words> occupied{};
        if (!direct_pixel) occupied[p] = occupied[p+1] = true;
        auto mark = [&](const auto& offsets, Role role, bool extended) {
            const size_t count = extended ? layout->words : users.words.size();
            const size_t width = role == Role::guest_images ? 8 : 4;
            for (Word offset : offsets) {
                require(offset <= count && width <= count-offset, invalid);
                const size_t first = (extended ? 32 : 0) + offset;
                for (size_t i = first; i < first+width; ++i)
                    require(!std::exchange(occupied[i],true), invalid);
                declared[first] = role;
            }
        };
        mark(layout->direct_images,Role::guest_images,false);
        mark(layout->direct_buffers,Role::guest_buffers,false);
        mark(layout->direct_samplers,Role::guest_samplers,false);
        mark(layout->images,Role::guest_images,true);
        mark(layout->buffers,Role::guest_buffers,true);
        mark(layout->samplers,Role::guest_samplers,true);
        if (!direct_pixel) {
            const Address address = words[p] | (Address(words[p+1]) << 32);
            require(address && !(address % 4),
                    vertex ? "invalid_indexed_vertex_pointer" : "invalid_indexed_pixel_pointer");
            try {
                const auto bytes = resource_range(address, layout->words*4, snapshots);
                std::memcpy(words.data()+32, bytes.data(), bytes.size());
            } catch (Error& error) {
                error.offset = at;
                throw;
            }
            std::fill_n(available.begin()+32,layout->words,true);
        }
    }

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
        const size_t end = layout ? 32 + layout->words : users.words.size();
        for (size_t i = 0; i + N <= end; i += layout ? 1 : 4) {
            if (layout && declared[i] != b.role) continue;
            if (!std::equal(value.begin(), value.end(), words.begin() + i) ||
                !std::all_of(available.begin() + i, available.begin() + i + N, [](bool x) { return x; })) continue;
            std::fill_n(available.begin() + i, N, false);
            return value;
        }
        if constexpr (N == 4) {
            if (b.role == Role::guest_samplers)
                for (size_t i = 0; i < derived_count; ++i)
                    if (derived[i] == value) {
                        derived[i] = derived[--derived_count];
                        return value;
                    }
        }
        throw Error{"indexed_descriptor_mismatch", at, 0, N * 4, "resource"};
    };

    IndexedStageResources result;
    if (flat) {
        // AnyPS5 SrtWalker::EvaluateRuntimeSources and DescriptorBindingBuilder
        // emit the table in program read order. The authenticated module fixes
        // that order. Prove every byte comes from a whole declared EUD Sharp,
        // consumed exactly once. No direct SGPRs, holes or split T#s.
        auto pending = declared;
        const auto data = std::span(flat->guest_descriptor);
        for (size_t pos = 0; pos < data.size();) {
            size_t match = 0, width = 0;
            for (size_t i = 32; i < 32 + data.size(); ++i) {
                if (!pending[i]) continue;
                const size_t n = *pending[i] == Role::guest_images ? 8 : 4;
                if (n > data.size() - pos || !std::equal(data.begin()+pos, data.begin()+pos+n, words.begin()+i))
                    continue;
                require(!match || width == n, "ambiguous_indexed_flattened_srt");
                match = i;
                width = n;
            }
            require(match, "indexed_flattened_srt_mismatch");
            pending[match].reset();
            pos += width;
        }
        result.eud = {reinterpret_cast<const uint8_t*>(data.data()), data.size_bytes()};
    }
    // AnyPS5 DescriptorBindingBuilder::Prepare emits one sampler mask for
    // each image. Fetch-only array loads consume no sampler.
    for (const auto* binding : image_bindings) {
        if (!binding) continue;
        for (Word i = 0; i < binding->count; ++i) {
            const auto mask = binding->image_samplers[i];
            require(samplers || !mask, "missing_indexed_sampling_pair");
            require(mask ? binding != uint_images && !(mask >> samplers->count) :
                    (layout && (binding == images || binding == array_image)) || binding == uint_images,
                    "invalid_indexed_image_sampler");
            if (activity && !image_active[result.images.size()]) {
                const auto first = binding->guest_descriptor.begin() + 8*i;
                require((binding == images || binding == array_image) &&
                        std::all_of(first, first+8, [](Word x) { return !x; }),
                        "invalid_indexed_stage_activity");
                result.images.emplace_back();
                continue;
            }
            require(!(mask & inactive_samplers), "invalid_indexed_image_sampler");
            const auto image = descriptor.template operator()<8>(*binding, i);
            const Word dimension = binding == volume_images ? 10u : binding == array_image ? 13u : 9u;
            if (!vertex && binding == array_image && image[3]==0xb0100f2e)
                (void)indexed_unit_bgra_cube(image);
            else if (!vertex && binding == array_image && image[3]==0xb1b803ac) {
                try {
                    (void)packed_cube_view(image);
                } catch (Error& error) {
                    error.offset = at;
                    throw;
                }
            }
            else require((image[3] >> 28) == dimension, "invalid_indexed_image_layout");
            require((((image[1] >> 20) & 0x1ffu) == 5) == (binding == uint_images),
                    "invalid_indexed_image_layout");
            if (binding == uint_images) {
                try {
                    require(indexed_data_image(image).format == IndexedDataFormat::r8_uint,
                            "invalid_indexed_image_layout");
                } catch (Error& error) {
                    error.offset = at;
                    throw;
                }
            }
            result.images.push_back(image);
        }
    }
    if (samplers) {
        for (Word i = 0; i < samplers->count; ++i) {
            if (activity && !sampler_active[i]) {
                const auto first = samplers->guest_descriptor.begin() + 4*i;
                require(std::all_of(first, first+4, [](Word x) { return !x; }),
                        "invalid_indexed_stage_activity");
                result.samplers.emplace_back();
            } else {
                const auto sampler = descriptor.template operator()<4>(*samplers, i);
                require(!vertex || sampler != std::array<Word,4>{}, "invalid_indexed_sampler_layout");
                result.samplers.push_back(sampler);
            }
        }
    }
    require(buffer_active.empty() || (storage && buffer_active.size()==storage->count),
            "invalid_indexed_stage_activity");
    size_t remaining = max_compiled_draw_bytes;
    for (Word i = 0; storage && i < storage->count; ++i) {
        require(!storage->buffer_written[i] && !storage->buffer_atomic[i], "indexed_storage_write");
        // ResourceMaterializer zeroes disabled descriptors. Only authenticated
        // activity can authorize an inert argument with no guest byte view.
        if (!buffer_active.empty() && !buffer_active[i]) {
            const auto first = storage->guest_descriptor.begin()+4*i;
            require(!storage->buffer_read_bound[i] &&
                    std::all_of(first,first+4,[](Word word){ return !word; }),
                    "invalid_indexed_stage_activity");
            result.buffers.emplace_back();
            continue;
        }
        const auto v = descriptor.template operator()<4>(*storage, i);
        const Address base = v[0] | (Address(v[1] & 65535) << 32);
        const Word stride = v[1] >> 16, records = v[2];
        const Address bytes = Address(stride) * records;
        const auto extent = storage->buffer_extent[i], bound = storage->buffer_read_bound[i];
        // Typed halfword vertex reads use a uint array (SpirvRuntimeBuffer
        // directAccess). Preserve the exact byte count for the Metal size
        // table. OpArrayLength counts only complete words.
        const bool half = vertex_eud && stride == 2 && (v[3] == 0xb204 || v[3] == 0xd204) &&
                          bytes % 4 == 2 && extent == 4 && !bound;
        require(base && !(base % 4) && stride && stride < 0x4000 && (half || !(stride % 4)) && records &&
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
