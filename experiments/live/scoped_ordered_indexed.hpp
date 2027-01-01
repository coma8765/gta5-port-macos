#pragma once

#include "scoped_indexed_sample.hpp"
#include "scoped_indexed_passes.hpp"
#include "scoped_indexed_work.hpp"

#include <functional>

namespace ps5::runtime::live_profile {
// A synchronous provider gets only ordered reads. It cannot choose a write
// address, publish a label or present a surface. Sampling one's own target
// would need a separate feedback proof.
class IndexedPassMemory {
    ScopedWriteSet& journal;
    const gpu::IndexedAttachment& target;
    size_t draw;
    void check_input(uint64_t address, size_t bytes) const {
        gpu::check_resource_range(address,bytes);
        for (auto r : {target.color,target.keys})
            if (r.bytes && address < r.address+r.bytes && r.address < address+bytes)
                throw std::runtime_error("indexed_pass_self_alias");
    }
public:
    IndexedPassMemory(ScopedWriteSet& writes, const gpu::IndexedAttachment& attachment, size_t offset=0)
        : journal(writes), target(attachment), draw(offset) {}
    std::vector<uint8_t> read_rg16(gpu::Word slot, const std::array<gpu::Word,8>& descriptor) const {
        const auto image=feedback_surface(descriptor);
        for (auto r : {target.color,target.keys})
            if (r.bytes && image.address < r.address+r.bytes && r.address < image.address+image.size)
                throw std::runtime_error("indexed_pass_self_alias");
        return journal.read_rg16(draw,slot,image);
    }
    void stream_array(gpu::Word slot, const std::array<gpu::Word,8>& descriptor, auto&& upload) const {
        const auto range=gpu::indexed_standard_input(descriptor,draw).plane;
        for (auto r : {target.color,target.keys})
            if (r.bytes && range.address < r.address+r.bytes && r.address < range.address+range.bytes)
                throw std::runtime_error("indexed_pass_self_alias");
        journal.stream_array({draw,slot,descriptor},upload);
    }
    void read_ordered_image(uint64_t address, std::span<uint8_t> data) const {
        check_input(address,data.size());
        journal.read_ordered_image(address,data);
    }
    void read_ordered_vertex(uint64_t address, std::span<uint8_t> data, gpu::IndexedVertexRead role) const {
        check_input(address,data.size());
        journal.read_ordered_vertex(address,data,draw,role);
    }
};

struct IndexedPassRequest {
    const gpu::SubmissionCapture& capture;
    const IndexedPassBindings& bindings;
    size_t ordinal;
    const gpu::IndexedAttachment& target;
    std::span<const uint8_t> initial;
    IndexedPassMemory memory;
    std::function<IndexedLinearClampSample(const gpu::CompiledDraw&)> bind_dcc_sample;
};

// Only install after authenticating the shader pair and its resource
// layout. Return one complete uncompressed color plane in guest layout,
// including padding. The journal owns the metadata and publication.
using VerifiedIndexedDraw = std::function<std::vector<uint8_t>(const IndexedPassRequest&)>;

// The live executor accepts only the Metal factory's provider. Tests can
// still exercise the journal directly with a generated draw callback.
class IndexedMetalProvider {
    friend struct IndexedMetalFactory;
    VerifiedIndexedDraw render;
    explicit IndexedMetalProvider(VerifiedIndexedDraw draw) : render(std::move(draw)) {}
public:
    IndexedMetalProvider() = default;
    const VerifiedIndexedDraw& draw() const { return render; }
};

inline void stage_ordered_indexed(cpu::Engine& engine, const services::ScopedMap& mappings,
        const gpu::SubmissionCapture& capture, uint64_t descriptor, const ScopedIndexedPlan& plan,
        ScopedWriteSet& journal,
        auto&& clock_ticks, ScopedIndexedWork& work, std::span<const IndexedPassBindings> passes,
        const VerifiedIndexedDraw& render) try {
    if (passes.empty() || work.next || work.launches.size() != plan.dispatches.size())
        throw std::runtime_error("incomplete_indexed_passes");
    if (!render) reject_unbound_indexed_pass(capture,passes.front());

    // The planner validated the packets. Require a global acquire between
    // successive producers and consumers, not just a flush or a release.
    auto sync = std::span(plan.effects);
    bool first = true;
    auto boundary = [&](size_t offset, bool same_run = false) {
        bool acquired = false;
        while (!sync.empty() && sync.front().offset < offset) {
            const auto& step = sync.front();
            if (step.kind == SyncStep::acquire && (step.value == 0x103c0 || step.value == 0x103e0))
                acquired = true;
            sync = sync.subspan(1);
        }
        if (!first && !acquired && !same_run) throw gpu::Error{"missing_indexed_pass_acquire",offset};
        first = false;
    };

    struct Clear {
        uint64_t address;
        uint32_t width, height;
        ScopedWriteSet::DenseProducer producer;
    };
    ScopedDccSamples samples;
    std::vector<Clear> clears;
    bool previous_buffer = false;
    std::optional<gpu::IndexedAttachment> previous_rg;
    auto dispatch = [&](size_t offset) {
        previous_rg.reset();
        const auto& launch = work.launches.at(work.next);
        const auto kind = decode_scoped_extra(launch.state.code);
        const bool buffer = !launch.copy && (kind == ScopedExtraKernel::buffer_x ||
                                             kind == ScopedExtraKernel::buffer_xyzw);
        // Only adjacent buffer stores in one planner-proven partial-flush
        // group can share an acquire. Their scalar inputs are immutable and
        // the journal independently rejects overlapping destinations.
        boundary(offset,buffer && previous_buffer &&
                 std::ranges::binary_search(plan.buffer_continuations,offset));
        previous_buffer = false;
        if (launch.copy || launch.move || launch.volume || buffer) {
            if (launch.copy && launch.copy->dispatch_offset != offset)
                throw gpu::Error{"mismatched_indexed_copy",offset};
            work.stage(engine,mappings,capture,journal,offset);
            previous_buffer = buffer;
            return; // Only a dense compute clear can grant replacement authority.
        }
        const auto& user = launch.state.user;
        // A uniform float store is an ordered producer, but cannot authorize
        // replacement of a BGRA attachment even with identical byte bounds.
        // stage_scoped_compute checks the program, all descriptor fields,
        // group dimensions and exact byte extent before issuing a token.
        if (!decode_scoped_image_store(launch.state.code) ||
            (user[3] != 0xd0000f2e && user[3] != 0xd1b00f2e &&
             user[3] != 0xd000022c && user[3] != 0xd0000204))
            throw gpu::Error{"unsupported_indexed_pass_grid",offset};
        if (user[3]==0xd000022c || user[3]==0xd0000204) {
            work.stage(engine,mappings,capture,journal,offset);
            return;
        }
        const auto producer = journal.stage_dense_compute([&] {
            work.stage(engine,mappings,capture,journal,offset);
        });
        // A tiled producer grants no authority to replace a linear attachment,
        // even when its address, dimensions and byte length match.
        if (user[3] != 0xd0000f2e) return;
        clears.push_back({(uint64_t(user[0])<<8) | (uint64_t(user[1]&255)<<40),
                          1+(user[1]>>30)+((user[2]&4095)<<2), 1+(user[2]>>14), producer});
    };
    stage_indexed_passes(plan,journal,clock_ticks,dispatch,passes,[&](const auto& pass, size_t ordinal) {
        previous_buffer = false;
        const auto target = resolve_indexed_attachment(pass);
        const auto [address,size] = target.color;
        // Consecutive renders of the same fully bound linear plane use
        // ordered attachment loads. A grid or a view change ends the run.
        const bool rg = target.format == IndexedAttachmentFormat::rg16_float_linear;
        boundary(pass.draw,rg && previous_rg && (sync.empty() || sync.front().offset>=pass.draw) &&
                 previous_rg->color.address==address &&
                 previous_rg->width==target.width && previous_rg->height==target.height);
        previous_rg.reset();
        if (size > (4u<<20)) throw gpu::Error{"indexed_pass_plane_limit",pass.draw};
        auto draw = [&](std::span<const uint8_t> initial) {
            const IndexedPassRequest request{capture,pass,ordinal,target,initial,{journal,target,pass.draw},
                [&](const gpu::CompiledDraw& compiled) {
                    return bind_indexed_dcc_sample(capture,descriptor,plan,ordinal,pass,compiled,samples,journal);
                }};
            auto pixels = render(request);
            if (pixels.size() != size) throw gpu::Error{"invalid_indexed_pass_result",pass.draw};
            return pixels;
        };
        if (target.format == IndexedAttachmentFormat::rgb10a2_dcc) {
            journal.stage_dcc_attachment({target.color,target.keys,target.width,target.height},draw);
            return;
        }
        if (rg) {
            journal.stage_rg16_draw(target.color,target.width,target.height,draw);
            previous_rg = target;
            return;
        }
        const auto clear = std::ranges::find(clears,address,&Clear::address);
        if (clear == clears.end() && target.format == IndexedAttachmentFormat::bgra8_linear) {
            journal.stage_bgra_load(target.color,target.width,target.height,pass.draw,draw);
            return;
        }
        if (clear == clears.end() || clear->width != target.width || clear->height != target.height)
            throw gpu::Error{"missing_indexed_pass_clear",pass.draw};
        std::vector<uint8_t> initial(size);
        journal.read_ordered_image(address,initial);
        journal.replace_dense_image(clear->producer,address,initial,draw(initial));
        clears.erase(clear);
    });
} catch (...) { journal.discard(); throw; }
}
