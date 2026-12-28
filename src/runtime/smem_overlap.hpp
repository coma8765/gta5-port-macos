#pragma once

#include "runtime/draw_timeline.hpp"
#include "runtime/smem_plan.hpp"

namespace ps5::runtime::smem {

// Session owner API. No guest pointers, memory, callbacks into the guest or
// publication authority cross the worker boundary.
class DrawPlanner final : public DirectCandidates {
    struct State;
    std::unique_ptr<State> state;
    const DirectPlan* find(std::size_t, const gpu::Resource&, uint64_t,
                           std::span<const gpu::Word>, std::size_t, std::size_t) override;

public:
    static constexpr std::size_t capacity = 8;
    explicit DrawPlanner(DirectPlan (*plan)(const DirectInput&) = plan_direct, bool diagnostic = true);
    ~DrawPlanner();
    void commit(cpu::Engine&, const services::Shader&, const DynamicAgcState&);
    void submit(uint64_t cutoff = DrawTimeline::now());
    void reset();
    bool ready() const;
    const PlanningStats& stats() const;
    void validate(const DynamicAgcState&, const gpu::SubmissionCapture&, const gpu::FrameCommands&);
    void accepted();
    void report(DrawTimeline&) const;
};
}
