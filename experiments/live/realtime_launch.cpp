#include "realtime_launch.hpp"

#include "realtime.hpp"
#include "progression.hpp"
#include "../gpu/realtime_shader_cache.hpp"
#include "../gpu/realtime_shader_request.hpp"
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
    bool async_gpu;
    std::filesystem::path shader_requests;

    std::vector<gpu::OrderedReplayArtifact> request_shaders(const RealtimeSubmission& input, std::stop_token stop) {
        const auto path = shader_requests / std::to_string(input.capture.sequence);
        record_live_submission(shader_requests, input.result);
        const std::array<uint8_t, 2> ready{'1', '\n'};
        gpu::save_capture((path / "ready").c_str(), ready);
        std::clog << "RT_SHADER_REQUEST " << input.capture.sequence << '\n' << std::flush;
        gpu::wait_for_shader_export(path, stop, std::chrono::steady_clock::now() + std::chrono::minutes(9));
        const auto bytes = gpu::encode_submission(input.capture);
        const auto proof = path / "draw70-storage-proof.json";
        auto artifacts = gpu::import_realtime_shader_artifacts(input.capture, bytes,
            (path / "export/frame.json").c_str(), (path / "pack/pack.json").c_str(),
            std::filesystem::exists(proof) ? proof.c_str() : nullptr);
        std::clog << "RT_SHADER_READY " << input.capture.sequence << '\n' << std::flush;
        return artifacts;
    }

public:
    Renderer(const RealtimeOptions& options, const std::filesystem::path& requests)
        : shaders(options.shader_library, requests.empty() ? gpu::RealtimeShaderCache::Bootstrap::require_index
                                                          : gpu::RealtimeShaderCache::Bootstrap::on_demand,
                  options.worker_optimizations),
          replay(options.worker_optimizations),
          async_gpu(options.async_gpu), shader_requests(requests) {}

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
        std::vector<gpu::OrderedReplayAttachment> initial;
        for (const auto& backing : input.result.draw_inputs->initial_attachments)
            initial.push_back({backing.surface, backing.bytes});
        gpu::RealtimeShaderCache::Frame shader_frame(shaders, input.capture);
        std::vector<gpu::OrderedReplayArtifact> fresh;
        auto frame = replay.run(input.capture,
            {registration, flip.offset, input.attachment.draw_offset, input.after_suspend, backings,
             initial, async_gpu, input.admitted},
            [&](const gpu::CommandEvent& draw, size_t ordinal) {
                try {
                    return shader_frame.bind_for_replay(draw);
                } catch (const gpu::Error& error) {
                    if (std::string_view(error.reason) != "realtime_shader_cache_miss") throw;
                    if (shader_requests.empty()) throw std::runtime_error("realtime_shader_compiler_unavailable");
                }
                if (fresh.empty()) fresh = request_shaders(input, stop);
                const auto& artifact = fresh.at(ordinal);
                gpu::validate_compiled_draw(artifact.draw, input.capture, draw);
                shaders.remember(input.capture, draw, artifact);
                return artifact;
            });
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
        result.split = frame.split;
        result.terminal_draws = frame.terminal_draws;
        result.inline_draws = frame.inline_draws;
        result.zero_draws = frame.zero_draws;
        result.prefix_encode_us = frame.prefix_encode_us;
        result.gpu_overlap_us = frame.gpu_overlap_us;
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
    std::unique_ptr<RealtimeGameplay> gameplay;
    bool frame_lag{};
    bool worker_optimizations{};
    uint64_t checked_return{};
    ps5::cpu::Engine* pending_engine{};
    std::stop_token pending_stop;

    void retired(const RealtimeFrameTiming& timing, std::span<const uint8_t> rgba, const Result& result) {
        if (!sample_directory.empty() && sample_frame(timing.sequence)) {
            const auto path = sample_directory / (std::to_string(timing.sequence) + ".rgba");
            gpu::save_capture(path.c_str(), rgba);
        }
        if (gameplay) gameplay->retired(result, *pending_engine, pending_stop, timing, rgba);
        frame = timing;
        pending_engine = nullptr;
        if (checked_return) emit(timing.sequence);
    }

    bool returned(gpu::Word sequence, unsigned limit) {
        checked_return = monotonic_ns();
        if (frame) emit(sequence);
        return sequence == limit || (gameplay && gameplay->finish);
    }

    void emit(gpu::Word sequence) {
        const auto after_ret = checked_return;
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
            << R"(,"worker_optimizations":)" << (worker_optimizations ? "true" : "false")
            << R"(,"frame_lag":)" << unsigned(frame_lag)
            << R"(,"join_ns":)" << t.join_ns
            << R"(,"cross_frame":)" << (after_ret < t.join_ns ? "true" : "false")
            << R"(,"renderer_us":)" << t.renderer_us << R"(,"gpu_us":)" << t.gpu_us
            << R"(,"guest_writes_us":)" << t.guest_writes_us << R"(,"plan_us":)" << t.plan_us
            << R"(,"encode_us":)" << t.encode_us << R"(,"wait_us":)" << t.wait_us
            << R"(,"terminal_draws":)" << t.terminal_draws
            << R"(,"inline_draws":)" << t.inline_draws
            << R"(,"zero_draws":)" << t.zero_draws
            << R"(,"gpu_split":)" << (t.split ? "true" : "false")
            << R"(,"prefix_encode_us":)" << t.prefix_encode_us
            << R"(,"gpu_overlap_us":)" << t.gpu_overlap_us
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
        if (gameplay)
            out << R"(,"display_ticket":)" << t.display_ticket << R"(,"render_wait_ticket":)" << t.render_wait_ticket
                << R"(,"nonblack_pixels":)" << gameplay->nonblack_pixels;
        out << "}\n";
        std::clog << out.str();
        std::clog.flush();
        frame.reset();
        cpu.reset();
        resume_ns = after_ret;
        checked_return = 0;
    }
};
}

void bind_realtime(Limits& limits, const RealtimeOptions& options) {
    auto requests = options.shader_requests;
    if (requests.empty() && !options.gameplay_directory.empty())
        requests = options.gameplay_directory / "shader-requests";
    auto renderer = std::make_shared<Renderer>(options, requests);
    if (!options.sample_directory.empty() && mkdir(options.sample_directory.c_str(), 0700) != 0)
        throw std::runtime_error("realtime_sample_directory_create_failed");

    auto timing = std::make_shared<RunTiming>();
    timing->frame_lag = options.frame_lag;
    timing->worker_optimizations = options.worker_optimizations;
    timing->sample_directory = options.sample_directory;
    if (!options.gameplay_directory.empty()) {
        timing->gameplay = std::make_unique<RealtimeGameplay>(options.gameplay_directory, options.compact_readbacks,
                                                            options.benchmark_advance, options.benchmark_record);
        limits.pad_input = [timing] { return timing->gameplay->sample_pad(); };
        limits.record_submission_attempt = [directory = options.gameplay_directory](const Result& result) {
            const auto& frame = result.dynamic_frame;
            if (!frame || !frame->decoded || frame->frame_descriptor_reason || frame->first_draw_scalar_reason ||
                frame->fragment_phase_prefix_reason || !result.submission_registration) {
                const auto rejected = directory / "rejected";
                if (mkdir(rejected.c_str(), 0700) != 0)
                    throw std::runtime_error("realtime_rejected_directory_create_failed");
                record_live_submission(rejected, result);
            }
        };
    } else if (limits.pad_input) {
        // Interactive input is session-local and never opts into the benchmark.
        auto input = std::make_shared<RealtimeGameplay>(limits.pad_input, limits.cancel);
        limits.pad_input = [input] { return input->sample_pad(); };
    }
    if (!requests.empty()) gpu::create_shader_requests(requests);
    auto consumer = std::make_shared<RealtimeProgression>(
        [renderer](const RealtimeSubmission& input, auto stop) { return renderer->render(input, stop); },
        [timing](const auto& frame, auto rgba, const Result& result) { timing->retired(frame, rgba, result); });
    limits.optimize_guest_cpu = true;
    limits.fast_live_service_ret = true;
    limits.optimize_live_capture = true;
    limits.profile_live_cpu = true;
    limits.continue_submission = [consumer, timing, cross = options.frame_lag, limit = options.frames](const Result& result, auto& engine, auto stop) {
        timing->cpu = result.live_cpu_timing;
        timing->pending_engine = &engine;
        timing->pending_stop = stop;
        try {
            if (!result.submission_for_file()) throw std::runtime_error("realtime_missing_submission");
            const auto seq = result.submission_for_file()->sequence;
            // The menu controls input for the next guest slice. Interactive
            // decisions and the frame limit must be resolved synchronously.
            const bool defer = cross && seq < limit &&
                (!timing->gameplay || timing->gameplay->can_defer(seq));
            return consumer->submit(result, engine, stop, defer);
        } catch (const std::runtime_error& error) {
            timing->pending_engine = nullptr;
            if (timing->gameplay) timing->gameplay->failed(result, error.what());
            throw;
        }
    };
    limits.stop_after_submission_return = [timing, limit = options.frames](gpu::Word sequence) {
        return timing->returned(sequence, limit);
    };
    timing->resume_ns = monotonic_ns();
}
}
