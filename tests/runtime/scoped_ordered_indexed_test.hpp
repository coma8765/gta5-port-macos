#pragma once

namespace {
// The test provider consumes the first draw's expanded DCC color and the
// intervening compute clear. No guest shader or Metal provider is installed.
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

    GeneratedPairs pack;
    for (std::string_view fault : {"swap","directories","color","segment","ordinal","offset","bounds","stage","stale","program","binding","source"}) {
        pack.write(input,bindings,fault);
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
            check(reason == (fault=="swap" ? "indexed_pair_manifest_mismatch" :
                fault=="color" ? "indexed_pair_color_mismatch" :
                fault=="source" ? "indexed_pair_artifact_mismatch" :
                fault=="stage" ? "invalid_compiled_stage_entry" :
                fault=="program" ? "indexed_pair_program_mismatch" :
                fault=="stale" ? "compiled_draw_capture_mismatch" :
                fault=="binding" ? "indexed_pair_binding_mismatch" : "indexed_pair_draw_mismatch"));
        }
        pristine();
    }
    pack.write(input,bindings,{});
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
                check(check_indexed_functions(pair));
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
