#pragma once

#include "scoped_dcc_sample.hpp"
#include "scoped_indexed_attachment.hpp"
#include "scoped_indexed_plan.hpp"
#include "gpu/compiled_draw.hpp"
#include "gpu/indexed_fetch.hpp"

namespace ps5::runtime::live_profile {
// A single-level R64KBX RGB10A2_UNORM view with normalized linear XY,
// clamp-to-edge and zero bias. The bytes borrow the submission's sample owner.
struct IndexedLinearClampSample {
    gpu::DccSampleLayout layout;
    std::span<const uint8_t> tiles;
};

// For the independent pass executor only, after authenticating the compiler
// output for this request. This checks the sampled pair, not the shader ISA
// or buffer bindings. It grants no exemption from immutable capture checks.
inline IndexedLinearClampSample bind_indexed_dcc_sample(
        const gpu::SubmissionCapture& capture, uint64_t descriptor,
        const ScopedIndexedPlan& plan, size_t ordinal,
        const IndexedPassBindings& pass, const gpu::CompiledDraw& draw,
        ScopedDccSamples& samples, ScopedWriteSet& journal) {
    using Kind = gpu::CompiledBindingKind;
    using Role = gpu::CompiledBindingRole;
    auto require = [&](bool ok) {
        if (!ok) throw gpu::Error{"invalid_indexed_sample_binding",pass.draw};
    };
    const auto& ps = draw.fragment;
    require(descriptor && !(descriptor % 8) && capture.origin == gpu::Origin::live &&
            !plan.handle && !plan.offscreen_draw && !plan.offscreen_dispatch &&
            ordinal < plan.draws.size() && plan.draws[ordinal] == pass.draw &&
            draw.queue == capture.queue_id && draw.sequence == capture.sequence &&
            draw.packet_word_offset == pass.draw && pass.index.count &&
            pass.uc.contains(0x24a) && draw.first_vertex == pass.uc.at(0x24a) &&
            draw.vertex_count == pass.index.count && ps.stage == gpu::CompiledStage::fragment);
    const auto shader = indexed_detail::program(capture,pass.sh,false,pass.draw);
    auto get = [&](uint32_t reg) { return indexed_detail::get(pass.sh,reg); };
    const auto layout = gpu::indexed_fetch_layout(shader.header,8,get(8),get(9));
    require(shader.entry == ps.guest_entry && layout && layout->direct_images.count() == 1 &&
            layout->direct_samplers.count() == 1);
    const auto control = get(11);
    const auto users = ((control >> 1) & 31) | ((control >> 27 & 1) << 5);
    require(!(control >> 28) && users <= 32);
    std::array<uint32_t,8> image{};
    std::array<uint32_t,4> sampler{};
    auto read = [&](auto& words, uint32_t slot) {
        require(slot + words.size() <= users);
        for (size_t i = 0; i < words.size(); ++i) words[i] = get(12+slot+i);
    };
    for (unsigned i = 0; i < 32; ++i) {
        if (layout->direct_images[i]) read(image,i);
        if (layout->direct_samplers[i]) read(sampler,i);
    }
    // AnyPS5 7251c7a8 GuestSamplerResource.cpp. No comparison, border,
    // anisotropy, alternate addressing, bias or min/mag mismatch.
    require(sampler == std::array<uint32_t,4>{0x92,0xfff000,0x06500000,0});
    bool texture = false, sampling = false, buffers = false, data = false;
    for (const auto& b : ps.bindings) {
        if (b.kind == Kind::storage_buffer &&
            (b.role == Role::guest_buffers || b.role == Role::shader_data)) {
            require(!b.descriptor_set && !b.image_shape && b.image_samplers.empty());
            if (b.role == Role::guest_buffers) {
                require(!buffers && b.binding == 65 && b.count && b.count <= 8 &&
                        b.buffer_written.size() == b.count && b.buffer_atomic.size() == b.count &&
                        std::ranges::find(b.buffer_written,true) == b.buffer_written.end() &&
                        std::ranges::find(b.buffer_atomic,true) == b.buffer_atomic.end());
                buffers = true;
            } else {
                require(!data && b.binding == 127 && b.count == 1 &&
                        b.buffer_written.empty() && b.buffer_atomic.empty());
                data = true;
            }
            continue; // Independently bound and checked by the buffer consumer.
        }
        require(!b.descriptor_set && b.count == 1 && b.buffer_extent.empty() &&
                b.buffer_read_bound.empty() && b.buffer_written.empty() && b.buffer_atomic.empty());
        if (b.kind == Kind::sampled_image) {
            require(!texture && b.binding == 68 && b.role == Role::guest_images &&
                    b.image_shape == 1 && b.image_samplers.size() == 1 && b.image_samplers[0] == 1 &&
                    std::ranges::equal(image,b.guest_descriptor));
            texture = true;
        } else {
            require(!sampling && b.kind == Kind::sampler && b.binding == 122 &&
                    b.role == Role::guest_samplers && !b.image_shape && b.image_samplers.empty() &&
                    std::ranges::equal(sampler,b.guest_descriptor));
            sampling = true;
        }
    }
    require(texture && sampling);
    const auto input = scoped_dcc_sample_layout(image);
    const auto output = resolve_indexed_attachment(pass);
    for (const auto& plane : {input.color,input.keys}) {
        auto disjoint = [&](gpu::BufferRange r) {
            if (!r.bytes) return;
            gpu::check_resource_range(r.address,r.bytes);
            if (plane.address < r.address+r.bytes && r.address < plane.address+plane.bytes)
                throw gpu::Error{"indexed_sample_alias",pass.draw};
        };
        disjoint({descriptor,16});
        disjoint(output.color);
        disjoint(output.keys);
        for (auto* words : {&capture.commands,&capture.vertex,&capture.fragment})
            disjoint({words->address,words->words.size()*4});
        for (const auto& r : capture.resources) disjoint({r.address,r.bytes.size()});
    }
    return {input,samples.load(image,journal)};
}
}
