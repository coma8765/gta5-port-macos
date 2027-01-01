#pragma once
#include "scoped_compute_capture.hpp"
#include "scoped_sync.hpp"
#include "scoped_wave_dispatch.hpp"

namespace ps5::runtime::live_profile {

// One paused external EQ wait. The caller serializes submissions on this
// queue. Other queues and CPU threads can produce the awaited signal.
class ScopedComputeSubmission {
    gpu::SubmissionCapture packet;
    ScopedComputeQueuePlan plan;
    uint64_t descriptor;
    uint64_t mapping_generation;
    SyncStep wait{};
    ScopedWaveProgram program{};
    std::vector<uint64_t> timestamps;
    // Retain ownership, never pre-wait input bytes. Another queue can supply
    // both the signal and fresh data through an existing view.
    std::optional<services::ScopedMap> deferred;
    // The dispatcher polls a blocked wait before and after each service.
    // Check the fixed operands once per table revision, but always read the signal.
    mutable uint64_t validated_generation{};

    void validate_owners(const services::ScopedMap& mappings) const {
        if (mappings.generation() == mapping_generation ||
            mappings.generation() == validated_generation) return;
        auto require = [&](uint64_t address, size_t bytes) {
            if (!deferred || !mappings.same_owner(*deferred,address,bytes))
                throw std::runtime_error("stale_scoped_mapping");
        };
        require(descriptor,16);
        require(packet.commands.address,packet.commands.words.size()*sizeof(uint32_t));
        for (const auto& r : packet.resources) require(r.address,r.bytes.size());
        for (const auto& step : plan.effects)
            if (step.kind==SyncStep::wait || step.kind==SyncStep::release) require(step.address,8);
        validated_generation = mappings.generation();
    }

    static bool overlap(uint64_t a, size_t n, uint64_t b, size_t m) {
        return a>=b ? a-b<m : b-a<n;
    }

    std::vector<gpu::Resource> shader(cpu::Engine& engine, const services::ScopedShader& shaders,
                                      auto&& owned) const {
        std::vector<uint8_t> header;
        auto bound=shaders.verified_program(engine.memory(),plan.pair,owned,nullptr,&header);
        if (!bound || bound->record.type || header.size()!=bound->sizes.header ||
            !bound->sizes.code || bound->sizes.code>65536 || bound->sizes.code%4)
            throw std::runtime_error("unverified_scoped_compute_program");
        std::vector<gpu::Resource> result;
        result.push_back({bound->record.header,std::move(header)});
        result.push_back({bound->record.code,std::vector<uint8_t>(bound->sizes.code)});
        for (const auto& r:result)
            if (overlap(r.address,r.bytes.size(),descriptor,16) ||
                overlap(r.address,r.bytes.size(),wait.address,8))
                throw std::runtime_error("invalid_scoped_compute_alias");
        if (engine.memory().read(result.back().address,result.back().bytes)!=cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_compute_program");
        return result;
    }

public:
    ScopedComputeSubmission(cpu::Engine& engine,const services::ScopedMap& mappings,
            const services::ScopedShader& shaders, const gpu::SubmissionCapture& capture,
            uint64_t desc, auto&& owned, auto&& ticks)
        : packet(capture),plan(plan_scoped_compute_queue(packet)),descriptor(desc),
          mapping_generation(mappings.generation()) {
        if (!packet.resources.empty() || !descriptor || descriptor%8 || descriptor>UINT64_MAX-16)
            throw std::runtime_error("invalid_scoped_compute_packet");
        for (const auto& step:plan.effects) if (step.kind==SyncStep::wait) wait=step;
        if (!wait.address || overlap(wait.address,8,descriptor,16))
            throw std::runtime_error("invalid_scoped_compute_wait");
        packet.resources=shader(engine,shaders,owned);
        gpu::validate_submission(packet);
        program={plan.pair[1],plan.pair[3],plan.dispatch.resource1};
        const auto code=program.code(packet);
        try {
            (void)ScopedWave(code);
        } catch (...) {
            // Preserve the execution decoder's rejection. Never export
            // pre-wait bytes, even when the caller is unsupported.
            capture_compute_request(engine,shaders,packet,descriptor,owned,[&] { return ready(engine,mappings); });
            throw;
        }
        std::copy_n(code.begin(),std::min(code.size(),plan.dispatch.code.size()),plan.dispatch.code.begin());
        for (const auto& step:plan.effects) if (step.kind==SyncStep::release) {
            if (overlap(step.address,8,wait.address,8) || overlap(step.address,8,descriptor,16) ||
                !mappings.gpu_writable(engine,step.address,8) || !engine.gpu_readable(step.address,8))
                throw std::runtime_error("invalid_scoped_release_target");
            if (step.offset<wait.offset) timestamps.push_back(ticks());
        }
    }

    auto queue() const { return packet.queue_id; }

    bool ready(cpu::Engine& engine,const services::ScopedMap& mappings) const {
        validate_owners(mappings);
        std::array<uint8_t,8> value{};
        if (!mappings.gpu_readable(engine,wait.address,8) ||
            engine.memory().read(wait.address,value)!=cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_compute_wait");
        return std::bit_cast<uint64_t>(value)==wait.value;
    }

    // A blocked wait is a queue boundary. Publish only the timestamp
    // releases that precede it. No dispatch or completion signal can pass.
    size_t defer(cpu::Engine& engine,const services::ScopedMap& mappings) {
        if (deferred || ready(engine,mappings))
            throw std::runtime_error("invalid_scoped_compute_defer");
        ScopedWriteSet prefix(engine,mappings,packet,descriptor);
        size_t n=0;
        for (const auto& step:plan.effects) {
            if (step.offset>=wait.offset) break;
            prefix.stage(step.address,std::bit_cast<std::array<uint8_t,8>>(timestamps.at(n++)));
        }
        // Complete the potentially allocating snapshot before publication.
        auto owners = mappings;
        prefix.commit();
        deferred.emplace(std::move(owners));
        return n;
    }

    ScopedSyncResult execute(cpu::Engine& engine,const services::ScopedMap& mappings,
            const services::ScopedShader& shaders,auto&& owned,auto&& ticks) const {
        if (!ready(engine,mappings)) throw std::runtime_error("unsatisfied_scoped_wait");
        const auto current=shader(engine,shaders,owned);
        for (size_t i=0;i<current.size();++i)
            if (current[i].address!=packet.resources[i].address || current[i].bytes!=packet.resources[i].bytes)
                throw std::runtime_error("stale_scoped_compute_program");
        const auto* prior_owners = deferred && mappings.generation()!=mapping_generation ? &*deferred : nullptr;
        auto unchanged = [&](uint64_t at,size_t size,bool code) {
            return (!prior_owners || mappings.same_owner(*prior_owners,at,size)) && owned(at,size,code);
        };
        capture_compute_request(engine,shaders,packet,descriptor,unchanged,[] { return true; });
        ScopedWriteSet journal(engine,mappings,packet,descriptor,nullptr,prior_owners);
        journal.protect_parent({wait.address,{uint32_t(wait.value),uint32_t(wait.value>>32)}});
        ScopedSyncResult result;
        size_t prior=0;
        bool dispatched=false;
        for (const auto& step:plan.effects) {
            if (deferred && step.offset<wait.offset) continue;
            if (!dispatched && step.offset>plan.dispatch.offset) {
                journal.stage_between_releases(plan.effects,[&] {
                    stage_chain_dispatch(packet,plan.dispatch,program,journal);
                });
                dispatched=true;
            }
            if (step.kind==SyncStep::release) {
                const auto value=step.offset<wait.offset ? timestamps.at(prior++) :
                                 step.timestamp ? ticks() : step.value;
                journal.stage(step.address,std::bit_cast<std::array<uint8_t,8>>(value));
                ++result.releases;
            } else if (step.kind==SyncStep::wait) ++result.waits;
            else if (step.kind==SyncStep::acquire) ++result.acquires;
        }
        if (!dispatched) throw std::runtime_error("incomplete_scoped_compute_queue");
        journal.commit();
        return result;
    }
};

// Keep the wait and its prefix publication independent of recording. Only
// an accepted prefix can transfer the rest of the job to the pending slot.
inline size_t defer_scoped_compute(ScopedComputeSubmission&& job, cpu::Engine& engine,
        const services::ScopedMap& mappings, std::optional<ScopedComputeSubmission>& pending,
        auto& stream, auto&& complete) {
    if (pending) throw std::runtime_error("unsupported_deferred_compute_queue");
    size_t releases{};
    complete([&] { releases=job.defer(engine,mappings); });
    pending.emplace(std::move(job));
    if (stream) stream->deferred_compute();
    return releases;
}
}
