#pragma once
#include "scoped_indexed_draw.hpp"
#include "gpu/indexed_resources.hpp"
#include <memory>

namespace ps5::runtime::live_profile {
enum class IndexedBindingScope { direct, independent };

// Both read paths share one immutable projection. Its backing belongs
// to the synchronous request, or to the retained inventory for a batch.
inline auto indexed_binding_reader(std::shared_ptr<const std::vector<gpu::Snapshot>> snapshots,
                                   size_t draw, auto read) {
    return [snapshots=std::move(snapshots),draw,read](gpu::Address address,std::span<uint8_t> data,auto... role) {
        const auto expected = gpu::resource_range(address,data.size(),*snapshots);
        read(address,data,role...);
        if (!std::ranges::equal(expected,data))
            throw gpu::Error{"changed_indexed_binding",draw,address,data.size(),"resource"};
    };
}

// Borrows the authenticated draw and pass request until synchronous replay.
// Standard tiles use the same ordered, snapshot-checked read as buffers.
// Only the separately guarded DCC planes can be outside the capture.
inline gpu::IndexedBindingInputs indexed_binding_inputs(const auto& request, const gpu::CompiledDraw& draw,
        IndexedBindingScope scope = IndexedBindingScope::direct) {
    const auto& capture = request.capture;
    const auto& pass = request.bindings;
    auto get = [&](gpu::Word reg) { return indexed_detail::get(pass.sh,reg); };
    auto require = [&](bool ok) {
        if (!ok) throw gpu::Error{"invalid_indexed_binding_state",pass.draw};
    };
    require(draw.queue == capture.queue_id && draw.sequence == capture.sequence &&
            draw.packet_word_offset == pass.draw && indexed_detail::get(pass.uc,0x242) == 4 &&
            (!pass.uc.contains(0x24b) || !pass.uc.at(0x24b)));
    std::optional<gpu::IndexedBindingInputs::ExtendedTable> extended;
    std::optional<gpu::IndexedLiteralSampler> literal;
    std::vector<gpu::Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address,r.bytes});
    auto stage = [&](bool vertex) {
        const auto allocation = indexed_detail::program(capture,pass.sh,vertex,pass.draw);
        const auto reg = vertex ? 0xc8 : 8;
        auto layout = gpu::indexed_capture_layout(allocation.header,reg,get(reg),get(reg+1));
        const auto start = vertex ? 0x8c : 0xc;
        const auto control = get(start-1);
        const auto count = ((control>>1)&31) | (((control>>27)&1)<<5);
        require(layout && count <= 32 && !(control>>28) &&
                allocation.entry == (vertex ? draw.vertex : draw.fragment).guest_entry);
        gpu::IndexedStageInputs result{std::move(layout->direct),{}};
        for (gpu::Word i = 0; i < count; ++i) result.users.push_back(get(start+i));
        const auto& sites = (vertex ? draw.vertex : draw.fragment).indexed_sampler_sites;
        if (sites) {
            require(!vertex && scope==IndexedBindingScope::independent);
            const auto offset=allocation.entry-allocation.code.address;
            auto bytes=std::span(allocation.code.bytes).subspan(offset);
            require(bytes.size()%4==0 && bytes.size()<=65536);
            std::vector<gpu::Word> code(bytes.size()/4);
            std::memcpy(code.data(),bytes.data(),bytes.size());
            literal=gpu::indexed_literal_sampler(code,*sites);
            require(literal && result.layout.direct_images[literal->image_slot]);
        }
        if (layout->extended_words) {
            require(!vertex && scope == IndexedBindingScope::independent);
            (void)gpu::indexed_extended_table(*layout,result.users,snapshots,pass.draw);
            extended.emplace(layout->pointer_slot,layout->extended_words,std::move(layout->extended));
        }
        return result;
    };
    gpu::IndexedBindingInputs::OrderedRg16 rg16;
    if constexpr (requires { request.memory.read_rg16(gpu::Word{},std::array<gpu::Word,8>{}); }) {
        if (scope==IndexedBindingScope::independent)
            rg16=[&request](auto slot,const auto& image) { return request.memory.read_rg16(slot,image); };
    }
    gpu::IndexedBindingInputs::StreamArray stream;
    if constexpr (requires { request.memory.stream_array(gpu::Word{},std::array<gpu::Word,8>{},
                                                        gpu::IndexedBindingInputs::Upload{}); }) {
        if (scope==IndexedBindingScope::independent)
            stream=[&request](const auto& use,const auto& upload) {
                if (use.draw!=request.bindings.draw) throw gpu::Error{"invalid_indexed_array_binding",use.draw};
                request.memory.stream_array(use.slot,use.descriptor,upload);
            };
    }
    auto vertex = stage(true);
    auto fragment = stage(false);
    auto views = std::make_shared<const std::vector<gpu::Snapshot>>(std::move(snapshots));
    gpu::IndexedBindingInputs::VertexRead read_vertex;
    if constexpr (requires {
        request.memory.read_ordered_vertex(gpu::Address{},std::span<uint8_t>{},gpu::IndexedVertexRead::buffer);
    }) {
        read_vertex = indexed_binding_reader(views,pass.draw,[&request](auto address,auto data,auto role) {
            request.memory.read_ordered_vertex(address,data,role);
        });
    }
    return {draw,pass.index,indexed_detail::get(pass.uc,0x24a),std::move(vertex),std::move(fragment),
        indexed_binding_reader(views,pass.draw,[&request](auto address,auto data) {
            request.memory.read_ordered_image(address,data);
        }),
        [&request,&draw] {
            if (!request.bind_dcc_sample) throw gpu::Error{"missing_indexed_sample",request.bindings.draw};
            const auto result = request.bind_dcc_sample(draw);
            return gpu::IndexedSampleView{result.layout,result.tiles};
        },extended,std::move(rg16),std::move(stream),literal,std::move(read_vertex)};
}
}
