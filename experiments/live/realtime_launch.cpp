#include "realtime_launch.hpp"

#include "realtime.hpp"
#include "menu_trace.hpp"
#include "window_export.hpp"
#include "window_shader_store.hpp"
#include "shader_projection.hpp"
#include "progression.hpp"
#include "../gpu/realtime_shader_cache.hpp"
#include "../gpu/realtime_shader_request.hpp"
#include "../gpu/save.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <chrono>
#include <cstdlib>
#include <map>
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
    gpu::FragmentObserver observer;
    Window* window;
    std::filesystem::path shader_requests;
    WindowExport exporter;
    using Artifact = gpu::OrderedReplayArtifact;
    WindowShaderStore store;
    bool preparing;
    std::vector<Artifact> bindings;

    // Only called by the preparation worker. The replay worker receives a
    // complete binding vector at handoff and never touches the mutable cache.
    void resolve(const RealtimeSubmission& input, std::stop_token stop) {
        const auto& capture = input.capture;
        const auto start = monotonic_ns(), hits = shaders.range_hits();
        store.drain(shaders);
        gpu::RealtimeShaderCache::Frame frame(shaders, capture);
        std::vector<const gpu::CommandEvent*> draws;
        std::vector<size_t> missing;
        bindings.clear();
        for (const auto& event : input.frame.events) {
            auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            draws.push_back(draw);
            try {
                bindings.push_back(frame.bind_for_replay(*draw));
                store.remember_alias(frame);
                continue;
            } catch (const gpu::Error& error) {
                if (std::string_view(error.reason) != "realtime_shader_cache_miss") throw;
            }
            if (store.restore(shaders, capture, *draw)) {
                bindings.push_back(frame.bind_for_replay(*draw));
            } else {
                missing.push_back(bindings.size());
                bindings.emplace_back();
            }
        }
        if (!missing.empty()) {
            if (!exporter || shader_requests.empty())
                throw std::runtime_error("realtime_shader_compiler_unavailable");
            // Export each identical compiler input once. Rebind duplicates
            // against the real draw after the selected pack has been verified.
            std::vector<gpu::Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            gpu::RealtimeShaderKeys keys(capture, memory);
            std::map<std::string, size_t> unique;
            std::vector<std::pair<size_t, size_t>> duplicates;
            std::erase_if(missing, [&](size_t index) {
                const auto [it, inserted] = unique.emplace(keys.key(*draws[index]), index);
                if (!inserted) duplicates.emplace_back(index, it->second);
                return !inserted;
            });
            const auto seq = std::to_string(capture.sequence);
            auto source = shader_requests / seq;
            std::vector<Artifact> selected;
            if (missing.size() < draws.size()) {
                auto project = [&] {
                    auto reduced = project_shaders(capture, missing);
                    auto path = shader_requests / "projected" / seq;
                    std::filesystem::create_directories(path);
                    const auto bytes = gpu::encode_submission(reduced);
                    gpu::save_capture((path / "frame.ps5s").c_str(), bytes);
                    struct Stall {
                        Window* window;
                        ~Stall() { if (window) window->shader_stall(false); }
                    } stall{window};
                    if (window) window->shader_stall(true);
                    exporter.run(path, stop, true);
                    auto result = gpu::import_realtime_shader_artifacts(reduced, bytes,
                        (path / "export/frame.json").c_str(), (path / "pack/pack.json").c_str(), nullptr);
                    if (result.size() != missing.size()) throw std::runtime_error("projection_count");
                    for (size_t i = 0; i < missing.size(); ++i)
                        gpu::validate_compiled_draw(result[i].draw, capture, *draws[missing[i]]);
                    source = path;
                    selected = std::move(result);
                };
                try { project(); }
                catch (const gpu::Error& e) { std::clog << "RT_PROJECT_FALLBACK " << seq << ' ' << e.reason << '\n'; }
                catch (const std::runtime_error& e) {
                    if (stop.stop_requested()) throw;
                    std::clog << "RT_PROJECT_FALLBACK " << seq << ' ' << e.what() << '\n';
                }
            }
            const bool projected = !selected.empty();
            if (!projected) {
                auto full = request_shaders(input, stop);
                // Full exports can contain packet-specific storage proofs.
                // Keep their exact draw associations even for duplicate keys.
                for (auto [index, original] : duplicates)
                    bindings[index] = std::move(full.at(index));
                duplicates.clear();
                for (auto ordinal : missing) selected.push_back(std::move(full.at(ordinal)));
            }
            for (size_t i = 0; i < missing.size(); ++i) {
                const auto ordinal = missing[i];
                const auto& draw = *draws[ordinal];
                gpu::validate_compiled_draw(selected[i].draw, capture, draw);
                shaders.remember(capture, draw, selected[i]);
                store.remember(source, capture, draw);
                bindings[ordinal] = std::move(selected[i]);
            }
            for (auto [index, original] : duplicates) {
                auto& bound = bindings[index] = bindings[original];
                bound.draw.packet_word_offset = draws[index]->offset;
                gpu::validate_compiled_draw(bound.draw, capture, *draws[index]);
            }
            const auto elapsed_us = (monotonic_ns() - start) / 1000;
            std::clog << "RT_SHADER_PREP " << seq << " exported=" << (projected ? missing.size() : draws.size())
                      << " total=" << draws.size() << " us=" << elapsed_us
                      << " over_16ms=" << (elapsed_us > 16000) << " over_32ms=" << (elapsed_us > 32000) << '\n';
        }
        if (shaders.range_hits() != hits)
            std::clog << "RT_SHADER_RANGES " << capture.sequence << ' ' << shaders.range_hits()-hits << '\n';
    }

    std::vector<gpu::OrderedReplayArtifact> request_shaders(const RealtimeSubmission& input, std::stop_token stop) {
        struct Stall {
            Window* window;
            ~Stall() { if (window) window->shader_stall(false); }
        } stall{window};
        if (window) window->shader_stall(true);
        const auto path = shader_requests / std::to_string(input.capture.sequence);
        record_live_submission(shader_requests, input.result);
        const std::array<uint8_t, 2> ready{'1', '\n'};
        gpu::save_capture((path / "ready").c_str(), ready);
        std::clog << "RT_SHADER_REQUEST " << input.capture.sequence << '\n' << std::flush;
        if (exporter) exporter.run(path, stop);
        else gpu::wait_for_shader_export(path, stop, std::chrono::steady_clock::now() + std::chrono::minutes(9));
        const auto bytes = gpu::encode_submission(input.capture);
        const auto proof = path / "draw70-storage-proof.json";
        auto artifacts = gpu::import_realtime_shader_artifacts(input.capture, bytes,
            (path / "export/frame.json").c_str(), (path / "pack/pack.json").c_str(),
            std::filesystem::exists(proof) ? proof.c_str() : nullptr);
        std::clog << "RT_SHADER_READY " << input.capture.sequence << '\n' << std::flush;
        return artifacts;
    }

public:
    Renderer(const RealtimeOptions& options, const std::filesystem::path& requests,
             const std::shared_ptr<MenuTrace>& trace)
        : shaders(options.shader_library, requests.empty() ? gpu::RealtimeShaderCache::Bootstrap::require_index
                                                          : gpu::RealtimeShaderCache::Bootstrap::on_demand,
                  options.worker_optimizations, (options.window || !options.shader_exporter.empty()) ? gpu::RealtimeShaderCache::Capacity::extended
                                 : gpu::RealtimeShaderCache::Capacity::standard,
                  options.window ? std::function<void(bool)>([ui = options.window](bool active) {
                      ui->shader_stall(active);
                  }) : std::function<void(bool)>{}, options.prepare_shaders),
          replay(options.worker_optimizations), async_gpu(options.async_gpu), window(options.window), shader_requests(requests),
          exporter(options.shader_exporter, options.prepare_shaders, options.shader_store),
          store(options.shader_store), preparing(options.prepare_shaders) {
        if (trace) observer = [trace](auto seq, auto ordinal, auto offset, auto bytes) {
            trace->fragment(seq, ordinal, offset, bytes);
        };
        if (preparing) store.preload();
    }

    void prepare(const RealtimeSubmission& input, std::stop_token stop) { resolve(input, stop); }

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
        std::optional<gpu::RealtimeShaderCache::Frame> shader_frame;
        if (!preparing) shader_frame.emplace(shaders, input.capture);
        std::vector<gpu::OrderedReplayArtifact> fresh;
        auto frame = replay.run(input.capture,
            {registration, flip.offset, input.attachment.draw_offset, input.after_suspend, backings,
             initial, async_gpu, input.admitted, window != nullptr,
             observer && MenuTrace::detail(input.capture.sequence) ? &observer : nullptr},
            [&](const gpu::CommandEvent& draw, size_t ordinal) {
                if (preparing) {
                    auto& artifact = bindings.at(ordinal);
                    if (artifact.draw.packet_word_offset != draw.offset)
                        throw std::runtime_error("realtime_prepared_draw_order");
                    return std::move(artifact);
                }
                try {
                    return shader_frame->bind_for_replay(draw);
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
        result.display = {std::move(frame.display_buffer), frame.display_offset, surface.width, surface.height};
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
    Window* window{};
    std::filesystem::path sample_directory;
    std::shared_ptr<MenuTrace> trace;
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
        if (trace) trace->pixels(timing.sequence, rgba);
        if (!sample_directory.empty() && sample_frame(timing.sequence)) {
            const auto path = sample_directory / (std::to_string(timing.sequence) + ".rgba");
            gpu::save_capture(path.c_str(), rgba);
        }
        if (gameplay) gameplay->retired(result, *pending_engine, pending_stop, timing, rgba);
        if (gameplay && timing.sequence >= 1804 && std::getenv("PS5_BENCHMARK_FRAME_DIGEST")) {
            unsigned char digest[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256(rgba.data(), static_cast<CC_LONG>(rgba.size()), digest);
            constexpr char hex[] = "0123456789abcdef";
            std::string line;
            for (auto b : digest) { line += hex[b >> 4]; line += hex[b & 15]; }
            std::clog << "RT_DIGEST " << timing.sequence << ' ' << line << '\n';
        }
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
        if (window) {
            window->present(t.display, sequence, c.guest_and_services_us.value_or(0), t.gpu_us);
            frame.reset();
            cpu.reset();
            resume_ns = after_ret;
            checked_return = 0;
            return;
        }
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
            << R"(,"shader_prepare_us":)" << t.shader_prepare_us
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
    std::shared_ptr<MenuTrace> trace;
    if (!options.menu_trace.empty()) {
        if (mkdir(options.menu_trace.c_str(), 0700) != 0)
            throw std::runtime_error("menu_trace_directory_create_failed");
        trace = std::make_shared<MenuTrace>(options.menu_trace);
        limits.scalar_trace = [trace](auto seq, auto caller, auto sine, auto x, auto y) {
            trace->math(seq, caller, sine, x, y);
        };
    }
    auto renderer = std::make_shared<Renderer>(options, requests, trace);
    if (!options.sample_directory.empty() && mkdir(options.sample_directory.c_str(), 0700) != 0)
        throw std::runtime_error("realtime_sample_directory_create_failed");

    auto timing = std::make_shared<RunTiming>();
    timing->trace = trace;
    timing->window = options.window;
    timing->frame_lag = options.frame_lag;
    timing->worker_optimizations = options.worker_optimizations;
    timing->sample_directory = options.sample_directory;
    if (!options.gameplay_directory.empty()) {
        timing->gameplay = std::make_unique<RealtimeGameplay>(options.gameplay_directory, options.compact_readbacks,
                                                            options.benchmark_advance, options.benchmark_record);
        limits.pad_input = [timing, neutral = options.benchmark_neutral] {
            auto pad = timing->gameplay->sample_pad();
            return neutral ? services::Pad::Input{} : pad;
        };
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
        limits.interactive_loading = options.pad_stdin || options.window;
        auto input = std::make_shared<RealtimeGameplay>(limits.pad_input, limits.cancel);
        limits.pad_input = [input] { return input->sample_pad(); };
    }
    if (!requests.empty()) gpu::create_shader_requests(requests);
    RealtimePrepare prepare;
    if (options.prepare_shaders)
        prepare = [renderer](const RealtimeSubmission& input, auto stop) { renderer->prepare(input, stop); };
    auto consumer = std::make_shared<RealtimeProgression>(
        [renderer](const RealtimeSubmission& input, auto stop) { return renderer->render(input, stop); },
        [timing](const auto& frame, auto rgba, const Result& result) { timing->retired(frame, rgba, result); }, std::move(prepare));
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
        if (timing->trace) timing->trace->submitted(sequence);
        return timing->returned(sequence, limit);
    };
    timing->resume_ns = monotonic_ns();
}
}
