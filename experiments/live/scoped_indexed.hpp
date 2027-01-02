#pragma once
#include "scoped_indexed_shader.hpp"
#include "ordered_color.hpp"
#include "scoped_indexed_live.hpp"
#include "scoped_indexed_work.hpp"
#include "scoped_feedback.hpp"
#include "scoped_graphics.hpp"
#include "scoped_indexed_plan.hpp"
#include "scoped_resources.hpp"
#include "scoped_video.hpp"
#include "../gpu/offline_display.hpp"
#include "scoped_release.hpp"

#include <algorithm>

namespace ps5::runtime::live_profile {
namespace indexed_detail {
// Decide from the registered vertex metadata even if the entire suffix
// is missing. Check the original ordinals before staging any prefix work.
inline bool translated_display(const MixedIndexedBindings& bindings, bool compiler) {
    const auto& plan = bindings.plan;
    const auto& draws = bindings.display;
    if (draws.empty()) throw std::runtime_error("incomplete_indexed_draws");
    if (!compiler || !gpu::program_detail::read_field(draws.front().vertex.header,8,8)) {
        if (!bindings.suffix.empty()) throw std::runtime_error("invalid_indexed_display");
        return false;
    }
    size_t ordinal = plan.pre_wait_count;
    auto fail = [&](const char* reason) {
        throw gpu::Error{.reason=reason, .offset=plan.draws.at(ordinal), .draw_index=ordinal};
    };
    for (const auto& batch : bindings.suffix) {
        if (ordinal >= plan.draws.size()) throw std::runtime_error("invalid_indexed_display");
        if (batch.first_ordinal != ordinal || batch.passes.empty()) fail("invalid_indexed_batch_order");
        for (const auto& pass : batch.passes) {
            if (ordinal >= plan.draws.size()) throw gpu::Error{"invalid_indexed_batch_order",pass.draw};
            if (pass.draw != plan.draws[ordinal]) fail("invalid_indexed_batch_order");
            ++ordinal;
        }
    }
    if (ordinal < plan.draws.size()) fail("missing_indexed_pair");
    return true;
}

inline auto with_translated_display_load(ScopedWriteSet& journal, gpu::TiledSurface surface,
        std::span<const uint8_t> original, uint64_t mask, size_t mask_size, auto&& prepare) {
    return with_display_load(journal,surface,original,mask,mask_size,[&](auto initial,bool overwrite) {
        // A translated draw cannot prove full coverage. For this validated single-sample
        // BGRA8 target without DCC, both clear words are zero. Clearing and preserving
        // any CMASK tile agree if the entire journal snapshot is zero.
        if (overwrite && !std::ranges::all_of(original, [](uint8_t b) { return b == 0; }))
            throw std::runtime_error("unverified_indexed_color_load");
        return prepare(initial);
    });
}

inline ScopedGraphicsResult execute_captured(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        const gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks,
        auto&& owned, auto&& counter, bool* varied, const services::ScopedVm& vm,
        QueueCompletion& completions, IndexedDispatchAudit* audit,
        IndexedLiveQueue& indexed_queue, const IndexedLiveInventory* inventory,
        const ScopedIndexedPlan& selection, const CapturedResources* borrowed) {
    uint32_t width{}, height{};
    uint64_t target{};
    gpu::TiledSurface surface{};
    if (selection.handle) {
        target = video.validate_render_wait(engine, mappings, selection.handle, selection.index);
        const auto& group = *video.registration(selection.handle);
        const auto attr = std::bit_cast<std::array<uint32_t,20>>(group.attribute);
        width = attr[3];
        height = attr[4];
        const gpu::OfflineDisplay display{selection.handle, width, height, group.addresses, attr[1], attr[5], attr[8], group.start};
        display.validate();
        surface = gpu::rgba_tiles(target, width, height);
        if (attr[1] || attr[8] || surface.size > (64u << 20))
            throw std::runtime_error("unsupported_indexed_display");
    }
    std::optional<IndexedCompilerWindows> windows;
    const MixedIndexedBindings* mixed = nullptr;
    if (inventory && selection.handle && (selection.pre_wait_count || indexed_queue.has_compiler())) {
        windows.emplace(*inventory,target,width,height,indexed_queue.has_compiler());
        mixed = &windows->bindings();
        if (&inventory->diagnostic() != &capture || selection.handle != mixed->plan.handle ||
            selection.index != mixed->plan.index || selection.render_wait != mixed->plan.render_wait ||
            selection.draws != mixed->plan.draws || selection.dispatches != mixed->plan.dispatches)
            throw std::runtime_error("mismatched_indexed_inventory");
    }
    const auto& plan = mixed ? mixed->plan : selection;
    ScopedIndexedWork work;
    if (!plan.offscreen_draw) {
        auto verify = [&](auto pair) { return shaders.verified_program(engine.memory(),pair,owned); };
        work = inventory ? capture_indexed_work(*inventory,plan.dispatches,verify)
                         : capture_indexed_work(capture,plan.dispatches,verify);
    }
    indexed_detail::Bank final_sh;
    OffscreenBindings pass{};
    pass.draw = plan.offscreen_draw;
    pass.dispatch = plan.offscreen_dispatch;
    std::vector<IndexedPassBindings> passes;
    const bool independent = !plan.handle && !plan.draws.empty();
    const bool translated = mixed && translated_display(*mixed,indexed_queue.has_compiler());
    auto next_raster = (mixed && (translated || plan.pre_wait_count)) ||
                       (independent && inventory && inventory->chain())
        ? indexed_queue.pending(*inventory) : indexed_queue.pending(capture,independent,inventory);
    std::vector<ScopedIndexedDraw> ordinary;
    // Keep the shader owners alive through encoding. A segmented display
    // can have inputs in the logical continuation but outside every packet.
    std::optional<MixedIndexedBindings> segmented_display;
    if (inventory && !mixed && plan.handle && inventory->chain()) {
        segmented_display.emplace(inventory_draws(*inventory,target,width,height));
        if (!segmented_display->prefix.empty() || segmented_display->plan.draws != plan.draws)
            throw std::runtime_error("mismatched_indexed_inventory");
        final_sh = std::move(segmented_display->final_sh);
        ordinary = std::move(segmented_display->display);
    } else if (!mixed) ordinary = scoped_indexed_draws(capture, plan.handle, plan.index, target, width, height,
        &final_sh, plan.dispatches, plan.offscreen_draw ? &pass : nullptr,
        independent ? &passes : nullptr);
    const auto& draws = mixed ? mixed->display : ordinary;
    const size_t first_display = mixed ? plan.pre_wait_count : 0;
    if ((plan.handle && draws.empty()) || first_display + draws.size() + passes.size() != plan.draws.size())
        throw std::runtime_error("incomplete_indexed_draws");
    IndexedShaderLibrary programs;
    const auto mask = draws.empty() ? 0 : draws.front().mask_address;
    const auto mask_size = draws.empty() ? 0 : draws.front().mask_bytes;
    std::vector<gpu::ScopedIndexedDraw> inputs;
    for (size_t i=0;i<draws.size();++i) {
        const auto& draw = draws[i];
        if (draw.offset != plan.draws[first_display + i] || draw.mask_address != mask ||
            draw.mask_bytes != mask_size)
            throw std::runtime_error("inconsistent_indexed_attachment");
        if (translated) continue;
        inputs.push_back(programs.prepare(draw, [&](uint32_t slot, uint32_t low, uint32_t high) {
            const char* reason = nullptr;
            std::vector<uint8_t> header;
            const auto program = shaders.verified_program(engine.memory(), {slot,low,slot+1,high},
                                                           owned, &reason, &header);
            if (!program) throw std::runtime_error(reason);
            const auto& record = program->record;
            const auto& stage = slot == 8 ? draw.fragment : draw.vertex;
            if (record.header != stage.header.address || stage.header.bytes != header ||
                record.type != (slot == 8 ? 1 : 2) || record.code != stage.code.address ||
                program->sizes.code != stage.code.bytes.size())
                throw std::runtime_error("mismatched_indexed_shader_header");
            std::vector<uint8_t> current(program->sizes.code);
            if (engine.memory().read(record.code, current) != cpu::CopyResult::ok || current != stage.code.bytes)
                throw std::runtime_error("changed_indexed_shader_code");
            return stage;
        }));
    }
    auto pending = registers;
    // The binder folds direct and indirect writes in issue order. Only
    // persistent user-data banks survive this self-contained draw pass.
    for (const auto& [reg, value] : (mixed ? mixed->final_sh : final_sh))
        (void)pending.update(reg, std::span(&value, 1));
    auto journal = inventory ? ScopedWriteSet(engine,mappings,*inventory,descriptor,&vm,std::ref(owned))
                             : ScopedWriteSet(engine,mappings,capture,descriptor,&vm);
    auto verify_image = [&](const IndexedArrayUse& use) {
        const auto pass=std::ranges::find(passes,use.draw,&IndexedPassBindings::draw);
        if (!independent || pass==passes.end() || use.slot>24 || use.slot%4)
            throw gpu::Error{"unverified_indexed_array",use.draw};
        for (uint32_t i=0; i<8; ++i)
            if (get(pass->sh,0xc+use.slot+i)!=use.descriptor[i])
                throw gpu::Error{"stale_indexed_array_descriptor",use.draw};
    };
    if (borrowed) {
        for (const auto& use : borrowed->arrays) {
            verify_image(use);
            journal.pin_array(use,indexed_queue.cancellation());
        }
        for (const auto& use : borrowed->rg16) {
            verify_image(use);
            journal.pin_rg16(use.draw,use.slot,feedback_surface(use.descriptor));
        }
    }
    if (translated) {
        for (const auto& [address,n,role] : inventory->operands())
            if (role==IndexedOperand::Source::split_matrix)
                journal.protect_vertex_matrix(address,gpu::resource_range(address,n,inventory->memory()));
    } else {
        for (const auto& draw : draws)
            journal.protect_vertex_matrix(draw.matrix_address,draw.vertex_uniform);
    }
    MixedDenseHandoff handoff(journal,work,plan);
    FeedbackCopy feedback{};
    auto execute = [&](size_t offset) {
        if (offset == plan.offscreen_draw && plan.offscreen_draw) {
            if (audit) ++audit->feedback_dispatches;
            feedback = stage_scoped_feedback_draw(engine, mappings, shaders, capture, pass, journal, owned, audit);
        } else if (offset == plan.offscreen_dispatch && plan.offscreen_dispatch) {
            stage_scoped_feedback_copy(journal, feedback);
            if (!pass.sampled.empty()) {
                if (feedback.sampled.size > pass.sampled.size())
                    throw std::runtime_error("invalid_feedback_sample_range");
                journal.read_ordered_image(feedback.sampled.address,
                                           std::span(pass.sampled).first(feedback.sampled.size));
            }
        } else if (mixed && plan.pre_wait_count) {
            handoff.stage(engine,mappings,capture,offset);
        } else {
            work.stage(engine, mappings, capture, journal, offset);
        }
    };
    std::vector<uint8_t> linear;
    auto project = [&](size_t first, size_t local) {
        return windows->project(first,local,engine.memory(),shaders,std::ref(owned));
    };
    auto display = [&](auto original) {
        if (!translated) return prepare_indexed_display(journal,surface,original,mask,mask_size,inputs);
        return with_translated_display_load(journal,surface,original,mask,mask_size,[&](auto initial) {
            return indexed_queue.display(*inventory,*mixed,journal,surface,initial,project);
        });
    };
    if (mixed && plan.pre_wait_count) {
        bool staged = false;
        auto prefix = [&](std::span<const size_t> offsets) {
            if (staged) throw std::runtime_error("unexpected_indexed_prefix");
            indexed_queue.stage_mixed(*inventory,*mixed,work,journal,offsets,handoff,project);
            staged = true;
        };
        auto prepare = [&](auto original, std::span<const size_t> suffix) {
            if (!staged || !std::ranges::equal(suffix,draws,{},std::identity{},&ScopedIndexedDraw::offset))
                throw std::runtime_error("incomplete_indexed_display");
            return display(original);
        };
        linear = stage_ordered_color(plan,journal,surface,clock_ticks,execute,prefix,prepare,audit);
    } else if (independent) {
        // No implicit compiler, cache lookup or fallback when unbound.
        indexed_queue.stage(engine, mappings, capture, descriptor, plan, journal, clock_ticks, work, passes,
                            inventory ? inventory->chain() : nullptr);
    } else {
        linear = stage_ordered_color(plan, journal, surface, clock_ticks, execute, display, audit);
    }
    if (work.next != work.launches.size() || (plan.handle && linear.empty()))
        throw std::runtime_error("incomplete_indexed_work");
    const auto ticks = plan.handle ? counter() : 0;
    video.complete_graphics(completions, plan, ticks, [&] {
        if (inventory) indexed_queue.require_active();
        journal.commit();
        registers = pending;
        indexed_queue.publish(std::move(next_raster));
    });
    if (plan.handle && audit) {
        ++audit->shared_flips;
        if (translated) audit->translated_display_draws += draws.size();
    }
    if (plan.handle && varied) *varied = gpu::indexed_rgb_varies(linear);
    return {plan.sync, plan.handle, plan.index, plan.argument};
}
} // namespace indexed_detail

inline ScopedGraphicsResult execute_scoped_indexed(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture& capture, uint64_t descriptor, auto&& clock_ticks,
        auto&& owned, auto&& counter, bool* varied, const services::ScopedVm& vm,
        QueueCompletion& completions, IndexedDispatchAudit* audit,
        IndexedLiveQueue& indexed_queue) {
    // The preliminary scan only selects the capture mode. Re-plan with
    // all immutable inputs before accepting any pre-wait or display draw.
    auto chain = IndexedCommandChain::capture(engine,mappings,capture,descriptor);
    const auto selection = [&] {
        if (!chain) return scoped_detail::scan_indexed(capture,true);
        auto joined=capture;
        joined.commands=chain->commands();
        return scoped_detail::scan_indexed(joined,true,nullptr,&*chain);
    }();
    // Segmented display submissions use the physical inventory for all
    // command and scratch ownership, even without a retained prefix.
    if (chain && (selection.offscreen_draw || (!selection.handle && selection.draws.empty())))
        throw gpu::Error{"unsupported_indexed_segment_route",chain->root().words.size()-14};
    auto execute = [&](const auto& frame, const IndexedLiveInventory* inventory, const auto& plan,
                       const CapturedResources* borrowed = nullptr) {
        return indexed_detail::execute_captured(engine,mappings,shaders,video,registers,frame,descriptor,
            clock_ticks,owned,counter,varied,vm,completions,audit,indexed_queue,inventory,plan,borrowed);
    };
    // Retain one immutable inventory through commit for every command-only
    // independent draw/dispatch. The PS5S projection budget must not decide
    // which input owners, descriptor or exact compute operands are checked.
    const bool independent_inputs = !selection.handle && !selection.draws.empty();
    const auto draw_offset = selection.offscreen_draw;
    const auto copy_offset = selection.offscreen_dispatch;
    const bool independent_work = independent_inputs && !draw_offset && !copy_offset &&
        !selection.dispatches.empty() && capture.resources.empty() &&
        capture.vertex.words.empty() && capture.fragment.words.empty();
    if ((chain && !selection.handle) || independent_work) {
        const auto inventory = IndexedLiveInventory::capture(engine,mappings,shaders,capture,descriptor,vm,
                                                             true,0,0,std::ref(owned),std::move(chain));
        const auto& graphics=inventory.independent_graphics();
        return execute(inventory.diagnostic(),&inventory,plan_scoped_indexed(inventory),&graphics);
    }
    if (selection.handle && (selection.pre_wait_count || chain ||
                             (indexed_queue.has_compiler() && !selection.offscreen_draw))) {
        const auto inventory = IndexedLiveInventory::capture(engine,mappings,shaders,capture,descriptor,vm,
                                                             false,0,0,std::ref(owned),std::move(chain));
        if (!selection.pre_wait_count && !indexed_queue.has_compiler()) {
            const auto& frame=inventory.diagnostic();
            if (inventory.exceeds_projection_budget())
                throw gpu::Error{"indexed_dependency_overflow",0};
            const auto plan=plan_scoped_indexed(inventory);
            return execute(frame,&inventory,plan);
        }
        return execute(inventory.diagnostic(),&inventory,selection);
    }
    ScopedResourceState fresh;
    resource_detail::Snapshotter inputs_snapshot(engine,mappings,capture,shaders,fresh,nullptr,nullptr,std::ref(owned));
    auto extra = independent_inputs && !draw_offset && !copy_offset ? inputs_snapshot.independent_dependencies(vm)
               : independent_inputs ? inputs_snapshot.indexed_dependencies(draw_offset,copy_offset,&vm)
                                    : inputs_snapshot.display_dependencies(vm,draw_offset,copy_offset);
    extra.require_complete();
    if (!extra.overflow.empty()) {
        const auto& resource = extra.overflow.front();
        throw gpu::Error{"indexed_dependency_overflow", draw_offset, resource.address,
                         resource.bytes.size(), "resource"};
    }
    return execute(capture,nullptr,plan_scoped_indexed(capture),&extra);
}
}
