#include "runtime/smem_overlap.hpp"
#include "runtime/smem_prefix.hpp"
#include "gpu/draw_requirements.hpp"
#include <atomic>
#include <semaphore>
#include <thread>

namespace ps5::runtime::smem {
namespace {
struct Job {
    DirectInput input;
    uint64_t header{}, queued{};
    gpu::Word high{};
    std::size_t offset{};
    std::atomic<bool> canceled{};
    // The worker publishes once. Only an acquire of finished permits
    // reading started or result, even when a previous frame finishes late.
    uint64_t started{};
    std::optional<DirectPlan> result;
    std::atomic<uint64_t> finished{};
    bool eligible{}, used{}; // Owner only.
};
}

// Single producer, single consumer. A slot can be reused as soon as the
// worker owns a reference. Reset never has to wait for a shader walk.
struct DrawPlanner::State {
    DrawPrefix prefix;
    std::vector<std::shared_ptr<Job>> jobs;
    PlanningStats stats;
    std::size_t next{};
    uint64_t cutoff{};
    bool invalid{}, active{};

    std::array<std::shared_ptr<Job>, capacity> slots;
    std::size_t tail{}, staged{};
    std::atomic<std::size_t> head{};
    std::counting_semaphore<capacity + 1> pending{0};
    std::atomic<bool> stop{};
    const bool diagnostic;
    std::thread worker;

    State(DirectPlan (*plan)(const DirectInput&), bool trace) : diagnostic(trace), worker([this, plan] {
        for (std::size_t i = 0;; ++i) {
            pending.acquire();
            if (stop.load()) return;
            auto job = std::move(slots[i % capacity]);
            head.store(i+1, std::memory_order_release);
            if (job->canceled.load()) continue;
            if (diagnostic) job->started = DrawTimeline::now();
            try {
                job->result = plan(job->input);
            } catch (...) {
                // Speculation cannot determine the guest-visible error.
            }
            job->finished.store(DrawTimeline::now(), std::memory_order_release);
        }
    }) {}

    ~State() {
        stop.store(true);
        pending.release();
        worker.join();
    }

    // The worker has no permits for this suffix. Roll it back without
    // touching the published prefix, even if earlier jobs finish late.
    void discard_staged() {
        while (staged) {
            slots[--tail % capacity].reset();
            jobs.pop_back();
            --staged;
        }
    }

    bool enqueue(cpu::Engine& engine, const services::Shader& shaders, const DynamicAgcState& agc) {
        if (invalid || cutoff || jobs.size() == gpu::max_generic_audit_draws) return false;
        if (!prefix.append(engine, agc)) {
            invalid = true;
            return false;
        }
        ++stats.prefixes;
        if (tail - head.load(std::memory_order_acquire) == capacity) {
            ++stats.full;
            return false;
        }
        auto job = std::make_shared<Job>();
        if (!prefix.snapshot(engine, shaders, job->input, job->header, job->high)) return false;
        job->offset = prefix.words.size() - 3;
        jobs.push_back(job);
        if (diagnostic) job->queued = DrawTimeline::now();
        slots[tail++ % capacity] = std::move(job);
        ++staged;
        if (jobs.size() == 1 || staged == capacity / 2) {
            pending.release(staged);
            staged = 0;
        }
        return true;
    }
};

DrawPlanner::DrawPlanner(DirectPlan (*plan)(const DirectInput&), bool diagnostic)
    : state(std::make_unique<State>(plan, diagnostic)) {}
DrawPlanner::~DrawPlanner() { reset(); }

void DrawPlanner::commit(cpu::Engine& engine, const services::Shader& shaders, const DynamicAgcState& agc) {
    auto& s = *state;
    const auto start = s.diagnostic ? DrawTimeline::now() : 0;
    if (!s.active) {
        s.stats = {};
        s.active = true;
    }
    try {
        if (!s.enqueue(engine, shaders, agc)) ++s.stats.dropped;
    } catch (const std::bad_alloc&) {
        s.invalid = true;
        ++s.stats.dropped;
    }
    if (s.diagnostic) s.stats.snapshot_ns += DrawTimeline::now() - start;
}

bool DrawPlanner::ready() const {
    return !state->jobs.empty() && std::ranges::all_of(state->jobs, [](const auto& j) {
        return j->finished.load(std::memory_order_acquire) != 0;
    });
}

void DrawPlanner::submit(uint64_t cutoff) {
    auto& s = *state;
    if (s.cutoff) { s.invalid = true; return; }
    s.cutoff = cutoff;
    s.stats.dropped += s.staged;
    s.discard_staged();
    s.stats.rejected = s.jobs.size();
    if (s.diagnostic && !s.jobs.empty() && s.jobs.front()->queued < cutoff)
        s.stats.eligible_ns = cutoff - s.jobs.front()->queued;
    for (auto& j : s.jobs) {
        const auto end = j->finished.load(std::memory_order_acquire);
        if (!end || end > cutoff) {
            j->canceled.store(true);
            ++s.stats.late;
            continue;
        }
        if (s.diagnostic) {
            s.stats.worker_ns += end - j->started;
            s.stats.queue_ns += j->started - j->queued;
        }
        j->eligible = j->result.has_value();
    }
}

void DrawPlanner::reset() {
    auto& s = *state;
    if (!s.cutoff && !s.jobs.empty()) {
        for (auto& j : s.jobs) j->canceled.store(true);
        s.stats.canceled = s.jobs.size();
        if (s.diagnostic) std::fprintf(stderr, "DRAW_CANCEL canceled=%zu dropped=%zu\n",
                                       s.stats.canceled, s.stats.dropped);
    }
    s.discard_staged();
    s.jobs.clear();
    s.prefix = {};
    s.next = s.cutoff = 0;
    s.active = s.invalid = false;
}

const PlanningStats& DrawPlanner::stats() const { return state->stats; }

void DrawPlanner::validate(const DynamicAgcState& agc, const gpu::SubmissionCapture& capture,
                           const gpu::FrameCommands& frame) {
    auto& s = *state;
    const auto& prefix = s.prefix;
    if (s.invalid || !s.cutoff || !agc.baseline() || agc.generation() != prefix.generation ||
        agc.baseline()->dcb != prefix.dcb || capture.commands.address != prefix.bottom ||
        capture.commands.words.size() < prefix.words.size() ||
        !std::equal(prefix.words.begin(), prefix.words.end(), capture.commands.words.begin())) {
        s.invalid = true;
        s.stats.mutations += s.jobs.size();
        return;
    }
    // Current reduction may differ even with identical packet bytes (e.g.
    // changed indirect SH tables). Require the full HI flags and original
    // header as well as the fresh unambiguous lookup in frame_plan.
    std::size_t i = 0;
    for (const auto& event : frame.events) {
        if (i == s.jobs.size()) break;
        const auto* cmd = std::get_if<gpu::CommandEvent>(&event);
        if (!cmd || cmd->kind != gpu::CommandKind::draw) continue;
        auto& j = *s.jobs[i];
        if (cmd->offset < j.offset) continue;
        ++i;
        if (cmd->offset != j.offset || cmd->get(0x2c09) != j.high ||
            std::ranges::find(capture.resources, j.header, &gpu::Resource::address) == capture.resources.end()) {
            j.eligible = false;
            ++s.stats.mutations;
        }
    }
    if (i != s.jobs.size()) s.invalid = true;
}

const DirectPlan* DrawPlanner::find(std::size_t offset, const gpu::Resource& code, uint64_t entry,
                                    std::span<const gpu::Word> users, std::size_t work, std::size_t reads) {
    auto& s = *state;
    if (s.invalid || s.next == s.jobs.size() || s.jobs[s.next]->offset != offset) return nullptr;
    auto& j = *s.jobs[s.next++];
    if (!j.eligible) return nullptr;
    if (j.input.entry != entry || users.size() != j.input.count ||
        !std::equal(users.begin(), users.end(), j.input.users.begin()) || j.input.code != code) {
        ++s.stats.mutations;
        return nullptr;
    }
    if (j.result->work > work || j.result->reads.size() > reads) return nullptr;
    j.used = true;
    return &*j.result;
}

// Credit a hit only after both ordinary materializations and final checks.
void DrawPlanner::accepted() {
    auto& s = *state;
    if (s.stats.consumed) return;
    for (const auto& j : s.jobs) {
        if (!j->used) continue;
        ++s.stats.consumed;
        --s.stats.rejected;
    }
}

void DrawPlanner::report(DrawTimeline& trace) const {
    trace.planning = state->stats;
    if (trace.planning.consumed) {
        for (const auto& j : state->jobs)
            if (j->used) trace.overlap(j->started, j->finished.load());
    }
}
}
