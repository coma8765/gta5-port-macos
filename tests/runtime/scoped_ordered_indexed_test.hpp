#pragma once

#include "scoped_ordered_grid_test.hpp"
#include "scoped_indexed_projection_test.hpp"
#include "scoped_split_attachment_test.hpp"

namespace {
// The test provider consumes the first draw's expanded DCC color and the
// intervening compute clear. All shader inputs are generated here.
void ordered_indexed_test(cpu::Engine& engine, const services::ScopedMap& mappings,
        const gpu::SubmissionCapture& input, uint32_t descriptor, const ScopedIndexedPlan& plan,
        const std::vector<IndexedPassBindings>& bindings, const ScopedDispatchState& state) {
    const auto packed = resolve_indexed_attachment(bindings.front());
    const auto linear = resolve_indexed_attachment(bindings.back());
    const auto color = packed.color.address, keys = packed.keys.address, image = linear.color.address;
    const size_t tile = linear.color.bytes;
    check(tile == 65536 && packed.color.bytes == tile && packed.keys.bytes == 4096);
    auto read = [&](uint64_t address, size_t n) {
        std::vector<uint8_t> bytes(n);
        engine.read(address,bytes);
        return bytes;
    };
    const auto commands = read(input.commands.address,input.commands.words.size()*4);
    const auto label = plan.effects.back().address;
    auto pristine = [&] {
        for (auto r : {packed.color,packed.keys,linear.color,gpu::BufferRange{label,8}})
            check(read(r.address,r.bytes) == std::vector<uint8_t>(r.bytes));
        check(read(input.commands.address,commands.size()) == commands);
    };

    indexed_projection_test(input,state);
    ordered_grid_test(engine,mappings,input,descriptor,state);
    split_attachment_test(input,descriptor,plan,bindings,state);
    GeneratedPairs pack;
    for (std::string_view fault : {"missing","swap","directories","color","segment","ordinal","offset","bounds","stage","stale","program","binding","shape","abi_shape","array","source","write","atomic"}) {
        pack.write(input,bindings,fault);
        if (fault=="missing") pack.pins.pop_back();
        ScopedIndexedWork work;
        work.launches.push_back({state,{}});
        ScopedWriteSet journal(engine,mappings,input,descriptor);
        size_t rendered = 0;
        auto provider = indexed_pack_provider(pack.root,pack.pins,[&](const auto&,const auto&) {
            ++rendered;
            return std::vector<uint8_t>(tile,0x35);
        });
        try {
            stage_ordered_indexed(engine,mappings,input,descriptor,plan,journal,[]{return 0ull;},work,bindings,provider);
            throw std::runtime_error("accepted_bad_indexed_pair");
        } catch (const gpu::Error& e) {
            const std::string_view reason = e.reason;
            check(rendered == (fault=="swap" || fault=="directories" ? 0 : 1) && work.next == rendered);
            if (fault=="missing") check(e.offset==plan.draws.at(1));
            check(reason == (fault=="missing" ? "missing_indexed_pair" :
                fault=="swap" ? "indexed_pair_manifest_mismatch" :
                fault=="color" ? "indexed_pair_color_mismatch" :
                (fault=="write" || fault=="atomic") ? "indexed_pair_storage_access" :
                fault=="source" ? "indexed_pair_artifact_mismatch" :
                fault=="stage" ? "invalid_compiled_stage_entry" :
                fault=="program" ? "indexed_pair_program_mismatch" :
                fault=="stale" ? "compiled_draw_capture_mismatch" :
                (fault=="binding" || fault=="shape" || fault=="abi_shape" || fault=="array")
                    ? "indexed_pair_binding_mismatch" : "indexed_pair_draw_mismatch"));
        }
        pristine();
    }
    // Move the compute clear away from the second attachment. The clipped
    // draw must load its original nonzero pixels on the untouched half.
    for (std::string_view mode : {"stale","commit"}) {
        auto loaded = input;
        const auto other = image+3*tile;
        const auto saved = read(other,tile);
        loaded.commands.words.at(state.offset-12) = other >> 8;
        const auto& words = loaded.commands.words;
        engine.write(input.commands.address,{reinterpret_cast<const uint8_t*>(words.data()),commands.size()});
        const auto ordered = plan_scoped_indexed(loaded);
        ScopedIndexedWork work;
        work.launches.push_back({capture_indexed_compute(loaded,ordered.dispatches,
            [&](auto){return state.code;}).at(0),{}});
        pack.write(loaded,bindings,{});
        auto provider = generated_metal_provider(pack.root,pack.pins,IndexedRasterQueue::initial());
        const std::vector<uint8_t> before(tile,0x53);
        engine.write(image,before);
        ScopedWriteSet journal(engine,mappings,loaded,descriptor);
        stage_ordered_indexed(engine,mappings,loaded,descriptor,ordered,journal,[]{return 0ull;},
                              work,bindings,provider.draw());
        check(read(image,tile)==before && read(other,tile)==saved && !read(label,8).front());
        std::vector<uint8_t> result(tile);
        journal.read_ordered_image(image,result);
        for (size_t i=0; i<tile; i+=4) {
            if (i%linear.row_bytes < linear.row_bytes/2)
                check(!result[i] && result[i+1]==255 && !result[i+2] && result[i+3]==255);
            else for (size_t j=0;j<4;++j) check(result[i+j]==before[i+j]);
        }
        if (mode=="stale") {
            engine.write(image+tile-1,std::array<uint8_t,1>{1});
            try { journal.commit(); throw std::runtime_error("accepted_stale_bgra_load"); }
            catch (const std::runtime_error& e) { check(std::string_view(e.what())=="stale_scoped_write_target"); }
            check(read(image+tile-1,1).front()==1 && read(other,tile)==saved && !read(label,8).front());
        } else {
            journal.commit();
            check(read(image,tile)==result && read(other,4)==std::vector<uint8_t>({0,0,255,255}) &&
                  read(label,8).front()==31);
        }
        for (auto r : {packed.color,packed.keys,linear.color,gpu::BufferRange{label,8}})
            engine.write(r.address,std::vector<uint8_t>(r.bytes));
        engine.write(other,saved);
        engine.write(input.commands.address,commands);
        pristine();
    }
    pack.write(input,bindings,{});
    auto raster = IndexedRasterQueue::initial();
    const auto& inherited = raster.inherited(input);
    try {
        (void)indexed_pass_raster(bindings.front(),packed,{});
        throw std::runtime_error("accepted_missing_raster_state");
    } catch (const gpu::Error& e) {
        check(std::string_view(e.reason) == "missing_indexed_raster_register");
    }
    for (auto reg : {0x200,0x205,0x207,0x2f8,0x30e,0x80,0x94,0x110}) {
        auto bad = bindings.front();
        bad.cx[reg] = reg==0x30e ? 0 : UINT32_MAX;
        try {
            (void)indexed_pass_raster(bad,packed,inherited);
            throw std::runtime_error("accepted_bad_raster_state");
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason) == "unsupported_indexed_raster");
        }
    }
    auto cull = bindings.back();
    cull.cx[0x205] = 0x246;
    const auto clipped = indexed_pass_raster(cull,linear,inherited);
    check(clipped.clockwise && clipped.cull_back && clipped.raster.scissor_width == 64);
    // The first draw paints the DCC attachment green. The second samples
    // that staged image through the binder, retaining the red compute
    // clear on the right half. The final release stays private until commit.
    for (std::string_view mode : {"missing","future","stale","rollback","commit"}) {
        auto pending = raster.pending(input);
        // Passing the successor to the same submission must fail even
        // when its final controls happen to be supported.
        auto provider = generated_metal_provider(pack.root,pack.pins,
            mode=="missing" ? IndexedRasterQueue{} : mode=="future" ? pending : raster);
        if (!provider.draw()) throw std::runtime_error("indexed_metal_unavailable");
        ScopedIndexedWork work;
        work.launches.push_back({state,{}});
        InterruptedCommit interrupted(engine);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : engine;
        ScopedWriteSet journal(host,mappings,input,descriptor);
        const auto index = bindings.back().index.address;
        const auto saved = read(index,2);
        if (mode=="stale") engine.write(index,std::array<uint8_t,2>{0,0});
        try {
            stage_ordered_indexed(host,mappings,input,descriptor,plan,journal,[]{return 0ull;},work,bindings,provider.draw());
            pristine();
            std::vector<uint8_t> result(tile);
            journal.read_ordered_image(image,result);
            for (size_t i=0; i<tile; i+=4) {
                const bool green = i%linear.row_bytes < linear.row_bytes/2;
                check(!result[i] && result[i+1]==(green?255:0) && result[i+2]==(green?0:255) && result[i+3]==255);
            }
            journal.commit();
            raster = std::move(pending);
            check(mode=="commit" && read(image,tile)==result && read(label,8).front()==31);
            for (auto r : {packed.color,packed.keys,linear.color,gpu::BufferRange{label,8}})
                engine.write(r.address,std::vector<uint8_t>(r.bytes));
            engine.write(input.commands.address,commands);
        } catch (const gpu::Error& e) {
            if (mode=="stale" && std::string_view(e.reason)=="changed_indexed_binding" && work.next==1)
                engine.write(index,saved);
            else if ((mode!="missing" && mode!="future") ||
                     std::string_view(e.reason)!="unverified_indexed_raster_queue" || work.next)
                throw;
        } catch (const std::runtime_error& e) {
            if (mode!="rollback" || std::string_view(e.what())!="scoped_write_failed" || interrupted.calls()!=6)
                throw;
        }
        auto next = input;
        if (mode=="commit") ++next.sequence;
        check(raster.inherited(next).at(0x95) == (mode=="commit" ? 0x800040u : 0x40004000u));
        pristine();
    }
    // The live caller owns history across submissions. Exercise its real
    // compiler pipe, manifest validation, ordered staging and publication.
    IndexedCompilerTools tools{INDEXED_TEST_PYTHON,INDEXED_TEST_EXPORTER,pack.root,
                               "/fixture/valid","/fixture/translate"};
    auto second = input;
    ++second.sequence;
    auto blocked = [&](const IndexedLiveQueue& queue, const auto& capture) {
        try {
            (void)queue.pending(capture,true);
            throw std::runtime_error("accepted_unknown_live_raster");
        } catch (const gpu::Error& e) {
            check(std::string_view(e.reason)=="unverified_indexed_raster_queue");
        }
    };
    IndexedLiveQueue resumed(tools,true,{});
    blocked(resumed,input);
    resumed.suspend(1);
    (void)resumed.pending(second,true);
    auto compute = input;
    compute.queue_id = 2;
    resumed.retired_other(compute,true);
    (void)resumed.pending(second,true);
    resumed.retired_other(second,false);
    auto third = second;
    ++third.sequence;
    blocked(resumed,third);
    auto child = input;
    child.commands.words = {0xc0022000,0x31100,0x20000,0,0xc0023f01,0x30000,0,0x0f200003,
                            0xc0022000,0x1100,0,0};
    child.resources = {{0x20000,{1,0,0,0,0,0,0,0}}};
    IndexedLiveQueue conditional(tools,false,{});
    conditional.retired_other(child,true);
    blocked(conditional,second);

    for (std::string_view mode : {"unbound","descriptor","stale","rollback","commit"}) {
        tools.spirv_val = mode=="stale" ? "/fixture/stale" : "/fixture/valid";
        IndexedLiveQueue queue(mode=="unbound" ? std::nullopt : std::optional{tools},false,{});
        auto successor = queue.pending(input,true);
        ScopedIndexedWork work;
        work.launches.push_back({state,{}});
        InterruptedCommit interrupted(engine);
        auto& host = mode=="rollback" ? static_cast<cpu::Engine&>(interrupted) : engine;
        // The last eight bytes of the AGC descriptor overlap a dependency.
        const auto packet = mode=="descriptor" ? bindings.front().index.base-8 : descriptor;
        ScopedWriteSet journal(host,mappings,input,packet);
        try {
            queue.stage(host,mappings,input,packet,plan,journal,[]{return 0ull;},work,bindings);
            pristine();
            journal.commit();
            queue.publish(std::move(successor));
            check(mode=="commit" && work.next==1 && read(label,8).front()==31);
            auto pixels = read(image,tile);
            for (size_t i=0; i<tile; i+=4) {
                const bool green = i%linear.row_bytes < linear.row_bytes/2;
                check(!pixels[i] && pixels[i+1]==(green?255:0) && pixels[i+2]==(green?0:255) && pixels[i+3]==255);
            }
            blocked(queue,input);
            (void)queue.pending(second,true);
            for (auto r : {packed.color,packed.keys,linear.color,gpu::BufferRange{label,8}})
                engine.write(r.address,std::vector<uint8_t>(r.bytes));
            engine.write(input.commands.address,commands);
        } catch (const gpu::Error& e) {
            if (mode=="unbound") check(std::string_view(e.reason)=="unsupported_indexed_offscreen_draw" && !work.next);
            else if (mode=="descriptor") check(std::string_view(e.reason)=="agc_descriptor_alias" && !work.next);
            else if (mode=="stale") check(std::string_view(e.reason)=="indexed_pair_manifest_mismatch" && work.next==1);
            else throw;
        } catch (const std::runtime_error& e) {
            if (mode!="rollback" || std::string_view(e.what())!="scoped_write_failed" || interrupted.calls()!=6)
                throw;
        }
        if (mode!="commit" && mode!="unbound") {
            (void)queue.pending(input,true);
            blocked(queue,second);
        }
        pristine();
    }
    enum class Fault { missing, binding, alias, shape, short_plane, no_acquire, kernel, rollback, none };
    for (auto fault : {Fault::missing,Fault::binding,Fault::alias,Fault::shape,Fault::short_plane,
                       Fault::no_acquire,Fault::kernel,Fault::rollback,Fault::none}) {
        auto ordered = plan;
        if (fault == Fault::no_acquire)
            std::erase_if(ordered.effects,[&](auto step) {
                return step.kind == SyncStep::acquire && step.offset > state.offset &&
                       step.offset < plan.draws.back();
            });
        auto passes = bindings;
        // Same bytes, different pitch and extent.
        if (fault == Fault::shape) passes.back().cx[0x3b0] = (255u<<14)|63;
        ScopedIndexedWork work;
        work.launches.push_back({state,{}});
        if (fault == Fault::kernel) work.launches.front().state.code[0] ^= 1;
        InterruptedCommit interrupted(engine);
        auto& host = fault == Fault::rollback ? static_cast<cpu::Engine&>(interrupted) : engine;
        ScopedWriteSet journal(host,mappings,input,descriptor);
        size_t seen = 0;
        VerifiedIndexedDraw provider = [&](const IndexedPassRequest& request) {
            check(&request.capture == &input && request.ordinal == seen &&
                  request.bindings.draw == plan.draws.at(seen) && work.next == seen);
            ++seen;
            if (!request.ordinal) {
                check(request.target.format == IndexedAttachmentFormat::rgb10a2_dcc &&
                      std::ranges::all_of(request.initial,[](auto v){return v == 0;}));
                return std::vector<uint8_t>(tile,0x35);
            }
            check(request.target.format == IndexedAttachmentFormat::bgra8_linear);
            if (fault == Fault::binding) request.bind_dcc_sample(gpu::CompiledDraw{});
            std::vector<uint8_t> prior(tile), metadata(packed.keys.bytes);
            request.memory.read_ordered_image(fault == Fault::alias ? image : color,prior);
            request.memory.read_ordered_image(keys,metadata);
            check(std::ranges::all_of(metadata,[](auto v){return v == 255;}));
            pristine();
            auto result = prior;
            for (size_t i = 0; i < tile; i += 4) {
                check(prior[i] == 0x35 && request.initial[i] == 0 && request.initial[i+2] == 255);
                result[i+2] = request.initial[i+2];
            }
            if (fault == Fault::short_plane) result.pop_back();
            return result;
        };
        if (fault == Fault::missing) provider = {};
        else if (fault == Fault::rollback || fault == Fault::none)
            provider = indexed_pack_provider(pack.root,pack.pins,[draw=provider](const auto& request,const auto& pair) {
                check(pair.draw.packet_word_offset == request.bindings.draw && pair.draw.vertex_count == 3 &&
                      pair.draw.vertex.stage == gpu::CompiledStage::vertex &&
                      pair.draw.fragment.stage == gpu::CompiledStage::fragment &&
                      !pair.vertex.source.empty() && !pair.fragment.abi.empty());
                return draw(request);
            });
        try {
            stage_ordered_indexed(host,mappings,input,descriptor,ordered,journal,[]{return 0ull;},work,passes,provider);
            check(seen == 2 && work.next == 1);
            std::vector<uint8_t> result(tile);
            journal.read_ordered_image(image,result);
            for (size_t i = 0; i < tile; ++i) check(result[i] == (i%4 == 2 ? 255 : 0x35));
            pristine();
            journal.commit();
            check(fault == Fault::none && read(image,tile) == result &&
                  read(color,tile) == std::vector<uint8_t>(tile,0x35) &&
                  read(keys,packed.keys.bytes) == std::vector<uint8_t>(packed.keys.bytes,255) &&
                  read(label,8).front() == 31);
            for (auto r : {packed.color,packed.keys,linear.color,gpu::BufferRange{label,8}})
                engine.write(r.address,std::vector<uint8_t>(r.bytes));
            engine.write(input.commands.address,commands);
        } catch (const gpu::Error& e) {
            const std::string_view reason(e.reason);
            if (fault == Fault::missing)
                check(reason == "unsupported_indexed_offscreen_draw" && !seen && !journal.size());
            else if (fault == Fault::binding) check(reason == "invalid_indexed_sample_binding" && seen == 2);
            else if (fault == Fault::shape) check(reason == "missing_indexed_pass_clear" && seen == 1);
            else if (fault == Fault::short_plane) check(reason == "invalid_indexed_pass_result" && seen == 2);
            else if (fault == Fault::no_acquire) check(reason == "missing_indexed_pass_acquire" && seen == 1);
            else if (fault == Fault::kernel) check(reason == "unsupported_indexed_pass_grid" && seen == 1);
            else throw;
        } catch (const std::runtime_error& e) {
            if (fault == Fault::alias) check(std::string_view(e.what()) == "indexed_pass_self_alias");
            else if (fault == Fault::rollback)
                check(std::string_view(e.what()) == "scoped_write_failed" && interrupted.calls() == 6);
            else throw;
        }
        pristine();
    }
}
}
