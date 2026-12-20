#include "realtime_launch.hpp"

#include "realtime.hpp"
#include "../gpu/realtime_shader_cache.hpp"
#include "../gpu/save.hpp"

#include <chrono>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace ps5::runtime::live_profile {
namespace {
uint64_t monotonic_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

class Renderer {
    gpu::RealtimeShaderCache shaders;
    gpu::PersistentOrderedReplay replay;

public:
    explicit Renderer(const std::filesystem::path& library) : shaders(library) {}

    RealtimeCompletion render(const RealtimeSubmission& input, std::stop_token stop) {
        if (stop.stop_requested()) throw std::runtime_error("cancelled");
        const auto& flip = input.frame.flip;
        const auto& surface = input.attachment.surface;
        const gpu::metal::ReplayRegistration registration{
            input.registration.handle, flip.buffer, surface.address,
            surface.width, surface.height, surface.width * 4};
        std::vector<gpu::OrderedReplayBacking> backings;
        backings.reserve(input.sampled_backings.size());
        for (const auto& backing : input.sampled_backings)
            backings.push_back({backing.descriptor, backing.resource.bytes});
        gpu::RealtimeShaderCache::Frame shader_frame(shaders, input.capture);
        auto frame = replay.run(input.capture,
            {registration, flip.offset, input.attachment.draw_offset, input.after_suspend, backings},
            [&](const gpu::CommandEvent& draw, size_t) { return shader_frame.bind(draw); });
        RealtimeCompletion result;
        result.queue = frame.queue;
        result.sequence = frame.sequence;
        result.flip_handle = frame.flip.handle;
        result.flip_slot = frame.flip.buffer;
        result.flip_offset = frame.flip.offset;
        result.attachment_writer_offset = frame.writer.offset;
        result.surface = frame.surface;
        result.resources.reserve(frame.resources.size());
        for (const auto& resource : frame.resources)
            result.resources.push_back({resource.address, resource.bytes, resource.writer.offset,
                                        resource.writer.version, resource.writer.writer == gpu::SurfaceWriter::draw});
        result.labels.reserve(frame.labels.size());
        for (const auto& label : frame.labels)
            result.labels.push_back({label.address, label.offset, label.bytes, label.value});
        result.rgba = frame.rgba;
        result.byte_storage = std::move(frame.byte_storage);
        result.plan_us = frame.plan_us;
        result.encode_us = frame.encode_us;
        result.wait_us = frame.wait_us;
        result.readback_us = frame.readback_us;
        result.gpu_us = frame.gpu_us;
        result.gpu_commit_ns = frame.gpu_commit_ns;
        result.gpu_complete_ns = frame.gpu_complete_ns;
        return result;
    }
};

bool sample_frame(gpu::Word sequence) {
    return sequence == 1 || sequence == 21 || sequence == 962 || sequence == 963;
}

struct RunTiming {
    std::filesystem::path sample_directory;
    uint64_t resume_ns{};
    std::optional<LiveCpuTiming> cpu;
    std::optional<RealtimeFrameTiming> frame;

    void retired(const RealtimeFrameTiming& timing, std::span<const uint8_t> rgba) {
        if (!sample_directory.empty() && sample_frame(timing.sequence)) {
            const auto path = sample_directory / (std::to_string(timing.sequence) + ".rgba");
            gpu::save_capture(path.c_str(), rgba);
        }
        frame = timing;
    }

    bool returned(gpu::Word sequence, unsigned limit) {
        const auto after_ret = monotonic_ns();
        if (!frame || frame->sequence != sequence || !cpu)
            throw std::runtime_error("realtime_telemetry_mismatch");
        const auto& t = *frame;
        const auto& c = *cpu;
        std::ostringstream out;
        out << R"(RT_FRAME {"origin":"live","backend":"metal","status":"gpu_completed","clock":"monotonic","output_reused":false)"
            << R"(,"queue":)" << t.queue << R"(,"sequence":)" << sequence
            << R"(,"ticket":)" << t.ticket << R"(,"slot":)" << t.slot
            << R"(,"flip_offset":)" << t.flip_offset
            << R"(,"resume_ns":)" << resume_ns << R"(,"submit_ns":)" << t.submit_ns
            << R"(,"retire_ns":)" << t.retire_ns << R"(,"guest_ret_ns":)" << after_ret
            << R"(,"renderer_us":)" << t.renderer_us << R"(,"gpu_us":)" << t.gpu_us
            << R"(,"guest_writes_us":)" << t.guest_writes_us << R"(,"plan_us":)" << t.plan_us
            << R"(,"encode_us":)" << t.encode_us << R"(,"wait_us":)" << t.wait_us
            << R"(,"readback_us":)" << t.readback_us
            << R"(,"unicorn_us":)" << c.unicorn_us << R"(,"dispatches":)" << c.dispatches
            << R"(,"fast_service_returns":)" << c.fast_service_returns
            << R"(,"capture_us":)" << c.capture_us << R"(,"snapshot_us":)" << c.snapshot_us
            << R"(,"provenance_us":)" << c.provenance_us << R"(,"geometry_us":)" << c.geometry_us
            << R"(,"first_draw_us":)" << c.first_draw_us << R"(,"descriptor_us":)" << c.descriptor_us
            << R"(,"sampled_backings_us":)" << c.sampled_backings_us
            << R"(,"draw_inputs_us":)" << c.draw_inputs_us << R"(,"metadata_us":)" << c.metadata_us;
        if (t.gpu_commit_ns && t.gpu_complete_ns)
            out << R"(,"gpu_commit_ns":)" << t.gpu_commit_ns
                << R"(,"gpu_complete_ns":)" << t.gpu_complete_ns;
        if (c.guest_and_services_us) out << R"(,"guest_and_services_us":)" << *c.guest_and_services_us;
        out << "}\n";
        std::clog << out.str();
        std::clog.flush();
        frame.reset();
        cpu.reset();
        resume_ns = monotonic_ns();
        return sequence == limit;
    }
};
}

void bind_realtime(Limits& limits, const RealtimeOptions& options) {
    auto renderer = std::make_shared<Renderer>(options.shader_library);
    if (!options.sample_directory.empty() && mkdir(options.sample_directory.c_str(), 0700) != 0)
        throw std::runtime_error("realtime_sample_directory_create_failed");

    auto timing = std::make_shared<RunTiming>();
    timing->sample_directory = options.sample_directory;
    auto consumer = std::make_shared<RealtimeProgression>(
        [renderer](const RealtimeSubmission& input, auto stop) { return renderer->render(input, stop); },
        [timing](const auto& frame, auto rgba) { timing->retired(frame, rgba); });
    limits.optimize_guest_cpu = true;
    limits.fast_live_service_ret = true;
    limits.optimize_live_capture = true;
    limits.profile_live_cpu = true;
    limits.continue_submission = [consumer, timing](const Result& result, auto& engine, auto stop) {
        timing->cpu = result.live_cpu_timing;
        return consumer->submit(result, engine, stop);
    };
    limits.stop_after_submission_return = [timing, limit = options.frames](gpu::Word sequence) {
        return timing->returned(sequence, limit);
    };
    timing->resume_ns = monotonic_ns();
}
}
