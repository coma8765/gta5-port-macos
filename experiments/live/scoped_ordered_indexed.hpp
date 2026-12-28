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
public:
    IndexedPassMemory(ScopedWriteSet& writes, const gpu::IndexedAttachment& attachment)
        : journal(writes), target(attachment) {}
    void read_ordered_image(uint64_t address, std::span<uint8_t> data) const {
        gpu::check_resource_range(address,data.size());
        for (auto r : {target.color,target.keys})
            if (r.bytes && address < r.address+r.bytes && r.address < address+data.size())
                throw std::runtime_error("indexed_pass_self_alias");
        journal.read_ordered_image(address,data);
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
        const VerifiedIndexedDraw& render) {
    if (passes.empty() || work.next || work.launches.size() != plan.dispatches.size())
        throw std::runtime_error("incomplete_indexed_passes");
    if (!render) reject_unbound_indexed_pass(capture,passes.front());

    // The planner validated the packets. Require a global acquire between
    // successive producers and consumers, not just a flush or a release.
    auto sync = std::span(plan.effects);
    bool first = true;
    auto boundary = [&](size_t offset) {
        bool acquired = false;
        while (!sync.empty() && sync.front().offset < offset) {
            const auto& step = sync.front();
            if (step.kind == SyncStep::acquire && (step.value == 0x103c0 || step.value == 0x103e0))
                acquired = true;
            sync = sync.subspan(1);
        }
        if (!first && !acquired) throw gpu::Error{"missing_indexed_pass_acquire",offset};
        first = false;
    };

    struct Clear {
        uint64_t address;
        uint32_t width, height;
        ScopedWriteSet::DenseProducer producer;
    };
    ScopedDccSamples samples;
    std::vector<Clear> clears;
    auto dispatch = [&](size_t offset) {
        boundary(offset);
        const auto& launch = work.launches.at(work.next);
        const auto& user = launch.state.user;
        // Only a full linear BGRA8 image store can supply this attachment.
        // stage_scoped_compute checks the program, all descriptor fields,
        // group dimensions and exact byte extent before issuing a token.
        if (launch.copy || !decode_scoped_image_store(launch.state.code) || user[3] != 0xd0000f2e)
            throw gpu::Error{"unsupported_indexed_pass_grid",offset};
        const auto producer = journal.stage_dense_compute([&] {
            work.stage(engine,mappings,capture,journal,offset);
        });
        clears.push_back({(uint64_t(user[0])<<8) | (uint64_t(user[1]&255)<<40),
                          1+(user[1]>>30)+((user[2]&4095)<<2), 1+(user[2]>>14), producer});
    };
    stage_indexed_passes(plan,journal,clock_ticks,dispatch,passes,[&](const auto& pass, size_t ordinal) {
        boundary(pass.draw);
        const auto target = resolve_indexed_attachment(pass);
        const auto [address,size] = target.color;
        if (size > (4u<<20)) throw gpu::Error{"indexed_pass_plane_limit",pass.draw};
        std::vector<uint8_t> initial(size);
        const bool linear = target.format == IndexedAttachmentFormat::bgra8_linear;
        const auto clear = std::ranges::find(clears,address,&Clear::address);
        std::vector<uint8_t> keys;
        if (linear) {
            if (clear == clears.end() || clear->width != target.width || clear->height != target.height)
                throw gpu::Error{"missing_indexed_pass_clear",pass.draw};
            journal.read_ordered_image(address,initial);
        } else {
            keys.resize(target.keys.bytes);
            journal.read_wave_range(address,initial,true);
            journal.read_wave_range(target.keys.address,keys,true);
            gpu::materialize_dcc_sample({target.color,target.keys,target.width,target.height},initial,keys);
        }
        const IndexedPassRequest request{capture,pass,ordinal,target,initial,{journal,target},
            [&](const gpu::CompiledDraw& draw) {
                return bind_indexed_dcc_sample(capture,descriptor,plan,ordinal,pass,draw,samples,journal);
            }};
        const auto pixels = render(request);
        if (pixels.size() != size) throw gpu::Error{"invalid_indexed_pass_result",pass.draw};
        if (linear) {
            journal.replace_dense_image(clear->producer,address,initial,pixels);
            clears.erase(clear);
        } else {
            journal.stage_dense_image(address,pixels);
            std::ranges::fill(keys,0xff); // Fully expanded color.
            journal.stage_wave_image(target.keys.address,keys);
        }
    });
}
}
