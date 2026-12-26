#pragma once

#include "scoped_capture.hpp"
#include "scoped_offscreen_programs.hpp"
#include "scoped_video.hpp"
#include "scoped_pending_compute.hpp"
#include "scoped_write_set.hpp"
#include "../gpu/offline_display.hpp"

namespace ps5::runtime::live_profile {
// Keep the submitted packet and shader allocation alive across a queue
// wait. No borrowed host span or writable mapping survives a guest step.
class ScopedVolumeJob {
    using Range = gpu::BufferRange;
    using Step = gpu::SyncStep;
    gpu::SubmissionCapture capture;
    uint64_t descriptor;
    ScopedVolumePlan plan;
    std::array<uint32_t,10> user;
    Range table;
    const Step& wait() const { return plan.effects[2]; }

public:
    ScopedVolumeJob(cpu::Engine& engine, const services::ScopedMap& mappings,
                    const services::ScopedShader& shaders, gpu::SubmissionCapture submission,
                    uint64_t desc, auto&& owned)
        : capture(std::move(submission)), descriptor(desc), plan(plan_scoped_volume(capture)) {
        capture_scoped_state(engine,mappings,shaders,descriptor,capture,owned);
        const auto& grid = plan.grid;
        const auto code = gpu::bind_indexed_program(capture.resources,grid).instructions();
        std::vector<uint32_t> words(code.size()/4);
        std::memcpy(words.data(),code.data(),code.size());
        auto reg = [&](unsigned offset) {
            auto value = gpu::register_value(grid.registers,0x2e00+offset);
            if (!value) throw std::runtime_error("missing_scoped_compute_register");
            return *value;
        };
        for (size_t i=0; i<user.size(); ++i) user[i] = reg(0x40+i);
        // The closed launch grammar has no inherited group offsets.
        table = gpu::volume_clear_table(words,user,reg(0x12),reg(0x13),
            {reg(7),reg(8),reg(9)},std::span(capture.commands.words).subspan(grid.offset,5));
    }

    ScopedPendingCompute snapshot() const { return {descriptor,capture}; }

    void verify_checkpoint(cpu::Engine& engine, const services::ScopedMap& mappings,
                           const ScopedPendingCompute& saved) const {
        if (descriptor != saved.descriptor || capture != saved.capture)
            throw std::runtime_error("checkpoint_stale_compute_binding");
        // Empty journal checks the original command bytes without issuing any writes.
        ScopedWriteSet(engine,mappings,capture,descriptor).commit();
        (void)ready(engine,mappings);
    }

    uint32_t queue() const { return capture.queue_id-1; }

    bool ready(cpu::Engine& engine, const services::ScopedMap& mappings) const {
        const auto& gate = wait();
        std::array<uint8_t,8> bytes;
        if (!mappings.owns_virtual(gate.address,8) || !engine.gpu_readable(gate.address,8) ||
            engine.memory().read(gate.address,bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_compute_wait");
        return std::bit_cast<uint64_t>(bytes) == gate.value;
    }

    // Called only while paused. On the first visit a blocked wait publishes
    // exactly the preceding timestamps. Resume rechecks all live bindings
    // and obtains indirect descriptors only after the producer has signaled.
    bool execute(cpu::Engine& engine, const services::ScopedMap& mappings,
                 const services::ScopedVm& vm, const services::ScopedShader& shaders,
                 ScopedVideo& video, auto&& owned, auto&& clock, bool resume,
                 std::optional<Range>* depth_fill = nullptr) const {
        const bool signaled = ready(engine,mappings);
        if (resume && !signaled) throw std::runtime_error("stale_scoped_compute_wait");
        verify_scoped_offscreen_programs(engine,shaders,capture,gpu::IndexedQueue{{plan.grid}},owned);
        ScopedWriteSet journal(engine,mappings,capture,descriptor,&vm);
        journal.protect_image(wait().address,8);
        journal.protect_image(table.address,table.bytes);
        const auto* slots = video.registration(1);
        if (!slots) throw std::runtime_error("missing_offscreen_display_bounds");
        const auto a = std::bit_cast<std::array<uint32_t,20>>(slots->attribute);
        gpu::OfflineDisplay display{slots->handle,a[3],a[4],slots->addresses,a[1],a[5],a[8]};
        display.validate();
        using gpu::volume_clear_detail::disjoint;
        auto exclude = [&](Range r) {
            disjoint(r,{descriptor,16});
            disjoint(r,{capture.commands.address,capture.commands.words.size()*4});
            for (const auto& resource : capture.resources) disjoint(r,{resource.address,resource.bytes.size()});
            for (auto address : display.addresses) disjoint(r,{address,display.allocation_size()});
        };
        exclude(table);
        for (const auto& effect : plan.effects) {
            if (effect.kind != Step::release && effect.kind != Step::wait) continue;
            exclude({effect.address,8});
            disjoint(table,{effect.address,8});
            if (effect.kind == Step::release && (!mappings.owns_virtual(effect.address,8) ||
                !engine.gpu_readable(effect.address,8) || !engine.gpu_writable(effect.address,8)))
                throw std::runtime_error("invalid_scoped_compute_label");
        }
        auto exclude_target = [&](gpu::VolumeClearTarget target) {
            for (auto part : {target.color,target.keys}) {
                exclude(part);
                for (const auto& e : plan.effects)
                    if (e.kind == Step::release || e.kind == Step::wait) disjoint(part,{e.address,8});
            }
        };
        // The direct target is known even before the indirect table is ready.
        exclude_target(gpu::volume_clear_detail::target(std::span(user).first<8>()));
        auto release = [&](const Step& step) {
            const auto value = step.timestamp ? clock() : step.value;
            journal.stage(step.address,std::bit_cast<std::array<uint8_t,8>>(value));
        };
        if (!resume) {
            release(plan.effects[0]);
            release(plan.effects[1]);
        }
        if (signaled) {
            release(plan.effects[3]);
            std::array<uint8_t,96> bytes;
            if (engine.memory().read(table.address,bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_volume_clear_table");
            for (auto target : gpu::volume_clear_targets(user,bytes)) {
                exclude_target(target);
                journal.stage_volume_clear(target);
            }
            // The flush and acquire precede all three completion writes.
            for (size_t i=6; i<plan.effects.size(); ++i) release(plan.effects[i]);
        }
        journal.commit();
        // A deferred grid resolves its indirect targets only after the wait.
        // Include every committed row, metadata key and completion label.
        if (depth_fill && *depth_fill && journal.touches(**depth_fill)) depth_fill->reset();
        return signaled;
    }
};
}
