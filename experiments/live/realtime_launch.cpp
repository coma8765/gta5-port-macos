#include "launch_timing.hpp"
#include "realtime_launch.hpp"
#ifdef PS5_ARM_OUTER_CLOCK
#include "runtime/outer_clock.hpp"
#endif
#ifdef PS5_ARM_PC_SAMPLE
#include "arm_pc_sample.hpp"
#ifdef PS5_ARM_NATIVE_SERVICES
#include "cpu/native_threads.hpp"
#endif
#endif

#include "realtime.hpp"
#include "menu_trace.hpp"
#include "window_export.hpp"
#include "window_checkpoint.hpp"
#include "window_shader_config.hpp"
#include "window_shader_store.hpp"
#include "shader_projection.hpp"
#include "shader_queue.hpp"
#include "progression.hpp"
#include "../gpu/realtime_shader_cache.hpp"
#include "../gpu/realtime_shader_request.hpp"
#include "../gpu/save.hpp"
#include "../gpu/host_timing.hpp"
#include <string_view>

#include <CommonCrypto/CommonDigest.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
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

// Per-attempt intervals can overlap replay. Retain failed projection costs
// in the legacy PREP totals and keep them separate from the draw's wait.
struct ShaderPhase {
    const char* name;
    gpu::Word sequence;
    bool projected;
    uint64_t* total;
    uint64_t start = monotonic_ns();
    int exceptions = std::uncaught_exceptions();
    ~ShaderPhase() {
        const auto elapsed = monotonic_ns() - start;
        if (total) *total += elapsed;
        std::fprintf(stderr, "RT_SHADER_%s %u projected=%d us=%llu ok=%d\n", name, sequence,
                     projected, elapsed/1000, std::uncaught_exceptions() == exceptions);
    }
};

struct ShaderLookups {
    size_t prepared{}, memory{}, restored{}, missing{};
    void hit(const gpu::RealtimeShaderCache::Frame& frame) {
        using Source = gpu::RealtimeShaderCache::Source;
        switch (frame.last_source()) {
        case Source::prepared: ++prepared; break;
        case Source::memory: ++memory; break;
        case Source::restored: ++restored; break;
        }
    }
    void emit(gpu::Word seq, uint64_t lookup, std::optional<uint64_t> disk = {}) const {
        char restore[48]{};
        if (disk) std::snprintf(restore, sizeof restore, " restore_us=%llu", *disk/1000);
        std::fprintf(stderr, "RT_SHADER_LOOKUP %u prepared=%zu memory=%zu restored=%zu missing=%zu "
                     "lookup_us=%llu%s\n", seq, prepared, memory, restored, missing, lookup/1000, restore);
    }
};

struct ShaderStep {
    gpu::Word sequence;
    const char* stage;
    std::optional<size_t> draw{};

    void failure(const gpu::FrameCommands* frame = nullptr,
                 std::span<const gpu::CommandEvent> batch = {}) noexcept;
};

// Called from a catch handler. Don't publish offsets, keys or paths.
void ShaderStep::failure(const gpu::FrameCommands* frame, std::span<const gpu::CommandEvent> batch) noexcept {
    auto emit = [&](std::string_view reason) {
        if (reason.empty() || reason.size() > 96 ||
            reason.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != reason.npos)
            reason = "other";
        char ordinal[40]{};
        if (draw) std::snprintf(ordinal, sizeof ordinal, " draw=%zu", *draw);
        std::fprintf(stderr, "RT_SHADER_FAILURE %u stage=%s reason=%.*s%s\n",
                     sequence, stage, int(reason.size()), reason.data(), ordinal);
    };
    try { throw; }
    catch (const gpu::Error& error) {
        if (std::string_view(error.reason) == "compiled_metal_pipeline_failed") stage = "pipeline";
        // Full import can reject a specific packet later in the batch. Use
        // its live ordinal when available, otherwise the first dependent draw.
        if (error.offset) {
            for (size_t i = 0; i < batch.size(); ++i)
                if (batch[i].offset == error.offset) { draw = i; break; }
        }
        if (!draw) draw = error.draw_index;
        if (frame && !draw) {
            size_t index = 0;
            for (const auto& event : frame->events) {
                const auto* packet = std::get_if<gpu::CommandEvent>(&event);
                if (!packet || packet->kind != gpu::CommandKind::draw) continue;
                if (packet->offset == error.offset) { draw = index; break; }
                ++index;
            }
        }
        emit(error.reason);
    } catch (const std::exception& error) { emit(error.what()); }
    catch (...) { emit("other"); }
}

class Renderer {
    gpu::RealtimeShaderCache shaders;
    gpu::PersistentOrderedReplay replay;
    bool async_gpu;
    bool direct_display;
    bool host_timing{};
    std::shared_ptr<MenuTrace> menu_trace;
    gpu::FragmentObserver observer;
    Window* window;
    std::filesystem::path shader_requests;
    WindowExport exporter;
    using Artifact = gpu::OrderedReplayArtifact;
    WindowShaderStore store;
    bool preparing;
    bool has_store;
    std::string compiler_error;
    std::vector<Artifact> bindings;

    struct Pack {
        std::vector<Artifact> artifacts;
        std::vector<size_t> admissions;
        WindowShaderStore::Publication publication;
        bool projected{};
    };
    struct ShaderResult {
        std::shared_ptr<const Pack> pack;
        size_t index;
    };
    using Queue = ShaderQueue<ShaderResult>;
    using ShaderFuture = Queue::ShaderFuture;
    std::vector<ShaderFuture> pending;
    std::shared_ptr<const Pack> compiled;
    std::vector<gpu::RealtimeShaderCache::Frame::RangeHit> aliases;
    uint64_t frames{}, hits{}, restored{}, range_hits{}, lookup_ns{}, restore_ns{}, wait_ns{};
    uint64_t waits{};
    bool failed{};
    // Destroy first: all job captures must be released before the exporter.
    Queue queue;
    const Queue::Session owner = queue.session();
    std::optional<std::stop_callback<std::function<void()>>> cancel;

    void check(std::stop_token stop) const {
        if (stop.stop_requested() || owner.stop_requested()) throw std::runtime_error("cancelled");
    }

    // A worker exception also crosses the future into replay. Report the
    // original failure once, preserving what reaches the caller.
    template<class Work>
    decltype(auto) observe(ShaderStep step, Work work, const gpu::FrameCommands* frame = nullptr,
                           std::span<const gpu::CommandEvent> batch = {}) {
        try { return work(step); }
        catch (...) {
            queue.publish(owner, [&] {
                if (!failed) step.failure(frame, batch);
                failed = true;
            });
            throw;
        }
    }

    struct ColdFrame {
        std::shared_ptr<const Result> result;
        std::vector<gpu::CommandEvent> draws;
        std::vector<size_t> missing;
        uint64_t queued;
    };

    // Import against the immutable request bytes. Results stay private
    // until ordered replay and completion validation both succeed.
    std::vector<ShaderResult> compile(const ColdFrame& job, std::span<const size_t> unique,
                                      std::stop_token stop, ShaderStep& step) {
        check(stop);
        const auto start = monotonic_ns();
        const auto& capture = *job.result->submission_for_file();
        const auto seq = std::to_string(capture.sequence);
        std::fprintf(stderr, "RT_SHADER_QUEUE %u new=%zu joined=%zu us=%llu\n", capture.sequence,
                     unique.size(), job.missing.size()-unique.size(), (start-job.queued)/1000);
        std::vector<size_t> missing;
        for (auto i : unique) missing.push_back(job.missing.at(i));
        auto source = shader_requests / seq;
        auto pack = std::make_shared<Pack>();
        uint64_t export_ns{}, import_ns{};
        if (job.missing.size() < job.draws.size()) {
            step.stage = "project";
            auto reduced = project_shaders(capture, missing);
            const auto path = shader_requests / "projected" / seq;
            std::filesystem::create_directories(path);
            const auto bytes = gpu::encode_submission(reduced);
            gpu::save_capture((path / "frame.ps5s").c_str(), bytes);
            std::string pin;
            step.stage = "export";
            try {
                ShaderPhase phase{"EXPORT", capture.sequence, true, &export_ns};
                pin = exporter.run(path, stop, true);
            } catch (const std::runtime_error& e) {
                // A projection may need a full storage proof. Never retry an
                // invalid reply, failed import, timeout or cancelled request.
                check(stop);
                if (std::string_view(e.what()) != "realtime_export_refused") throw;
                std::fprintf(stderr, "RT_PROJECT_FALLBACK %s %s\n", seq.c_str(), e.what());
            }
            if (!pin.empty()) {
                check(stop);
                step.stage = "import";
                ShaderPhase importing{"IMPORT", capture.sequence, true, &import_ns};
                pack->artifacts = gpu::import_realtime_shader_artifacts(reduced, bytes,
                    (path / "export/frame.json").c_str(), (path / "pack/pack.json").c_str(),
                    nullptr, nullptr, pin.c_str());
                if (pack->artifacts.size() != missing.size()) throw std::runtime_error("projection_count");
                source = path;
                pack->projected = true;
            }
        }
        if (!pack->projected) {
            pack->artifacts = request_shaders(*job.result, stop, step, &export_ns, &import_ns, job.draws.size());
        }
        const auto publish = monotonic_ns();
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
        gpu::RealtimeShaderKeys keys(capture, memory);
        gpu::CompiledDrawBindings bindings(capture);
        // Full responses can include hits and repeated keys. Validate every
        // packet against the original, including any per-packet proof.
        for (size_t i = 0; i < pack->artifacts.size(); ++i) {
            check(stop);
            const size_t ordinal = pack->projected ? missing.at(i) : i;
            step.draw = ordinal;
            const auto& draw = job.draws.at(ordinal);
            const auto& shader = pack->artifacts[i];
            bindings.validate(shader.draw, draw);
            if (shader.imported->key != keys.key(draw))
                throw gpu::Error{"realtime_shader_input_mismatch", draw.offset};
            if (!gpu::realtime_shader_proof_matches(shader, capture, draw))
                throw gpu::Error{"compiled_storage_proof_identity_mismatch", draw.offset};
            gpu::validate_realtime_shader_inputs(shader.draw, draw, memory, shader.storage);
        }
        step.stage = "publish";
        std::vector<ShaderResult> results;
        std::vector<const gpu::CommandEvent*> admitted;
        for (size_t i = 0; i < missing.size(); ++i) {
            const auto index = pack->projected ? i : missing[i];
            admitted.push_back(&job.draws.at(missing[i]));
            pack->admissions.push_back(index);
            results.push_back({pack, index});
        }
        check(stop);
        pack->publication = store.stage(source, capture, admitted, pack->artifacts.front().imported->pack);
        check(stop);
        const auto done = monotonic_ns();
        std::fprintf(stderr, "RT_SHADER_PREP %u exported=%zu total=%zu us=%llu over_16ms=%d over_32ms=%d "
            "queue_us=%llu staging_us=%llu export_us=%llu import_us=%llu publish_us=%llu dedup=%zu projected=%d\n",
            capture.sequence, pack->artifacts.size(), job.draws.size(), (done-start)/1000,
            done-start > 16000000, done-start > 32000000, (start-job.queued)/1000,
            (publish-start-export_ns-import_ns)/1000, export_ns/1000,
            import_ns/1000, (done-publish)/1000, job.missing.size()-unique.size(), pack->projected);
        return results;
    }

    void resolve(const RealtimeSubmission& input, std::stop_token stop, ShaderStep& step) {
        check(stop);
        pending.clear();
        compiled.reset();
        aliases.clear();
        const auto& capture = input.capture;
        const auto start = monotonic_ns(), before = shaders.range_hits();
        store.drain(shaders);
        gpu::RealtimeShaderCache::Frame frame(shaders, capture);
        std::vector<const gpu::CommandEvent*> draws;
        std::vector<size_t> missing;
        bindings.clear();
        ShaderLookups lookup;
        uint64_t disk{};
        const auto before_restore = restored;
        for (const auto& event : input.frame.events) {
            auto* draw = std::get_if<gpu::CommandEvent>(&event);
            if (!draw || draw->kind != gpu::CommandKind::draw) continue;
            check(stop);
            step = {capture.sequence, "lookup", draws.size()};
            draws.push_back(draw);
            try {
                bindings.push_back(frame.bind_for_replay(*draw));
                lookup.hit(frame);
                if (has_store && !frame.last_range_hit().target.empty())
                    aliases.push_back(frame.last_range_hit());
                ++hits;
                continue;
            } catch (const gpu::Error& error) {
                if (std::string_view(error.reason) != "realtime_shader_cache_miss") throw;
            }
            step.stage = "restore";
            auto timestamp = monotonic_ns();
            std::string_view reason;
            bool found = store.restore(shaders, capture, *draw, &reason);
            check(stop);
            if (!found && has_store && reason != "shader_store_miss")
                std::fprintf(stderr, "RT_SHADER_RESTORE %u draw=%zu reason=%.*s\n",
                             capture.sequence, *step.draw, int(reason.size()), reason.data());
            disk += monotonic_ns() - timestamp;
            if (found) {
                ++restored;
                bindings.push_back(frame.bind_for_replay(*draw));
                lookup.hit(frame);
            } else {
                missing.push_back(bindings.size());
                bindings.emplace_back();
            }
        }
        ++frames;
        const auto elapsed = monotonic_ns() - start - disk;
        lookup_ns += elapsed;
        restore_ns += disk;
        lookup.missing = missing.size();
        const bool attempted = has_store && (!missing.empty() || restored != before_restore);
        lookup.emit(capture.sequence, elapsed, attempted ? std::optional{disk} : std::nullopt);
        const auto ranges = shaders.range_hits() - before;
        range_hits += ranges;
        if (ranges) std::clog << "RT_SHADER_RANGES " << capture.sequence << ' ' << ranges << '\n';
        if (missing.empty()) return;
        step = {capture.sequence, "queue", missing.front()};
        if (!compiler_error.empty()) throw std::runtime_error(compiler_error);
        if (!exporter || shader_requests.empty()) throw std::runtime_error("realtime_shader_compiler_unavailable");

        auto job = std::make_shared<ColdFrame>();
        job->result = input.snapshot ? input.snapshot : std::make_shared<Result>(input.result);
        const auto& snapshot = job->result->submission_for_file();
        if (!snapshot || (&input.capture != &*snapshot && *snapshot != capture))
            throw std::runtime_error("compiled_draw_capture_mismatch");
        for (auto draw : draws) job->draws.push_back(*draw);
        job->missing = std::move(missing);
        std::vector<gpu::Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
        gpu::RealtimeShaderKeys identify(capture, memory);
        Queue::ShaderRequest request;
        request.submission = capture.sequence;
        request.first_draw = job->missing.front();
        // The result may carry packet-specific storage proofs. Share futures
        // only within this immutable submission, cache proven code across frames.
        for (auto ordinal : job->missing) {
            step.draw = ordinal;
            request.keys.push_back(identify.key(*draws[ordinal]));
        }
        step.draw = job->missing.front();
        request.prepare = [this, job, step](auto indices, auto shutdown) {
            return observe(step, [&](auto& work) { return compile(*job, indices, shutdown, work); },
                           nullptr, job->draws);
        };
        pending.resize(draws.size());
        job->queued = monotonic_ns();
        auto futures = queue.prepare_async(owner, std::move(request));
        for (size_t i = 0; i < futures.size(); ++i) pending[job->missing[i]] = std::move(futures[i]);
    }

    // Only a blocking operation on the replay thread is a draw wait.
    struct DrawWait {
        Renderer& renderer;
        gpu::Word sequence;
        uint64_t start = monotonic_ns();
        DrawWait(Renderer& owner, gpu::Word seq) : renderer(owner), sequence(seq) {
            if (renderer.window) renderer.window->shader_stall(true);
        }
        ~DrawWait() {
            if (renderer.window) renderer.window->shader_stall(false);
            const auto elapsed = monotonic_ns() - start;
            renderer.wait_ns += elapsed;
            ++renderer.waits;
            std::fprintf(stderr, "RT_SHADER_WAIT %u us=%llu\n", sequence, elapsed/1000);
        }
    };

    Artifact bind(const ShaderFuture& future, const gpu::SubmissionCapture& capture,
                  const gpu::CommandEvent& draw, size_t ordinal) {
        std::optional<DrawWait> wait;
        if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            wait.emplace(*this, capture.sequence);
        const auto& ready = queue.wait_until(future, std::chrono::steady_clock::now() + std::chrono::minutes(11));
        wait.reset();
        compiled = ready.pack;
        // A full export retains per-packet proof associations, including
        // duplicate keys. Projected exports contain no storage proofs.
        auto result = ready.pack->artifacts.at(ready.pack->projected ? ready.index : ordinal);
        if (ready.pack->projected) result.draw.packet_word_offset = draw.offset;
        gpu::validate_compiled_draw(result.draw, capture, draw);
        return result;
    }

    std::vector<Artifact> request_shaders(const Result& result, std::stop_token stop, ShaderStep& step,
                                          uint64_t* export_ns = nullptr, uint64_t* import_ns = nullptr,
                                          std::optional<size_t> expected = {}) {
        step.stage = "export";
        const auto& capture = *result.submission_for_file();
        const auto path = shader_requests / std::to_string(capture.sequence);
        check(stop);
        std::vector<uint8_t> bytes;
        record_live_submission(shader_requests, result, &bytes);
        const std::array<uint8_t, 2> ready{'1', '\n'};
        gpu::save_capture((path / "ready").c_str(), ready);
        std::fprintf(stderr, "RT_SHADER_REQUEST %u\n", capture.sequence);
        std::string pin;
        {
            ShaderPhase phase{"EXPORT", capture.sequence, false, export_ns};
            if (exporter) pin = exporter.run(path, stop);
            else gpu::wait_for_shader_export(path, stop, std::chrono::steady_clock::now() + std::chrono::minutes(9));
        }
        check(stop);
        step.stage = "import";
        ShaderPhase importing{"IMPORT", capture.sequence, false, import_ns};
        const auto proof = path / "draw70-storage-proof.json";
        auto artifacts = gpu::import_realtime_shader_artifacts(capture, bytes,
            (path / "export/frame.json").c_str(), (path / "pack/pack.json").c_str(),
            std::filesystem::exists(proof) ? proof.c_str() : nullptr, nullptr, pin.empty() ? nullptr : pin.c_str());
        if (expected && artifacts.size() != *expected) throw std::runtime_error("shader_draw_count");
        std::fprintf(stderr, "RT_SHADER_READY %u\n", capture.sequence);
        return artifacts;
    }

public:
    Renderer(const RealtimeOptions& options, const std::filesystem::path& requests,
             const std::shared_ptr<MenuTrace>& trace, gpu::ColorWritePolicy color_writes, bool direct,
             std::stop_token stop) try
        : shaders(options.shader_library, requests.empty() && options.shader_compiler_error.empty()
                  ? gpu::RealtimeShaderCache::Bootstrap::require_index : gpu::RealtimeShaderCache::Bootstrap::on_demand,
                  options.worker_optimizations, (options.window || !options.shader_exporter.empty()) ? gpu::RealtimeShaderCache::Capacity::extended
                                 : gpu::RealtimeShaderCache::Capacity::standard,
                  options.window ? std::function<void(bool)>([ui = options.window](bool active) {
                      ui->shader_stall(active);
                  }) : std::function<void(bool)>{}, options.prepare_shaders),
          replay(options.worker_optimizations, color_writes), async_gpu(options.async_gpu),
          direct_display(direct && options.window), window(options.window),
          shader_requests(requests),
          exporter(options.shader_exporter, options.prepare_shaders, options.shader_store, {.game = options.shader_game}),
          store(options.shader_store), preparing(options.prepare_shaders), has_store(!options.shader_store.empty()),
          compiler_error(options.shader_compiler_error) {
        if (const auto* flag = std::getenv("PS5_EXPERIMENT_ARM_HOST_TIMING"))
            host_timing = !window && std::string_view(flag) == "1";
        menu_trace = trace;
        if (trace) observer = [trace](auto seq, auto ordinal, auto offset, auto bytes) {
            trace->fragment(seq, ordinal, offset, bytes);
        };
        if (preparing) store.preload(exporter.prewarm(requests, owner), owner);
        cancel.emplace(stop, [this] {
            queue.cancel(owner);
            store.cancel();
        });
    } catch (...) {
        ShaderStep{0, "setup"}.failure();
        throw;
    }

    ~Renderer() {
        cancel.reset();
        queue.shutdown();
        exporter.shutdown();
        if (preparing) {
            const auto stats = queue.statistics();
            std::fprintf(stderr, "RT_SHADER_STATS frames=%llu hits=%llu ranges=%llu restored=%llu unique=%zu "
                "dedup=%zu completed=%zu failed=%zu peak=%zu lookup_us=%llu restore_us=%llu wait_us=%llu\n",
                frames, hits, range_hits, restored, stats.submitted, stats.joined, stats.completed,
                stats.failed, stats.peak, lookup_ns/1000, restore_ns/1000, wait_ns/1000);
        }
        std::fputs("RT_SHADER_END\n", stderr);
    }

    void prepare(const RealtimeSubmission& input, std::stop_token stop) {
        observe({input.capture.sequence, "restore"}, [&](auto& step) { resolve(input, stop, step); });
    }

    RealtimeCompletion render(const RealtimeSubmission& input, std::stop_token stop,
                              const cpu::Engine* engine = nullptr, const SessionCommit& commit = {}) {
        return observe({input.capture.sequence, "replay"}, [&](auto& step) {
            return replay_frame(input, stop, step, engine, commit);
        }, &input.frame);
    }

private:
    RealtimeCompletion replay_frame(const RealtimeSubmission& input, std::stop_token stop, ShaderStep& step,
                                    const cpu::Engine* engine, const SessionCommit& commit) {
        check(stop);
        const auto& flip = input.frame.flip;
        const auto& surface = input.attachment.surface;
        const gpu::metal::ReplayRegistration registration{
            input.registration.handle, flip.buffer, surface.address,
            surface.width, surface.height, surface.width * 4};
        std::vector<gpu::OrderedReplayBacking> backings;
        backings.reserve(input.sampled_backings.size());
        for (const auto& backing : input.sampled_backings)
            backings.push_back({backing.descriptor, backing.payload(), backing.lease ? &*backing.lease : nullptr});
        std::vector<gpu::OrderedReplayAttachment> initial;
        for (const auto& backing : input.result.draw_inputs->initial_attachments)
            initial.push_back({backing.surface, backing.bytes, backing.resident});
        std::optional<gpu::RealtimeShaderCache::Frame> shader_frame;
        if (!preparing) shader_frame.emplace(shaders, input.capture);
        std::vector<gpu::OrderedReplayArtifact> fresh;
        const auto prior_wait = wait_ns, prior_waits = waits;
        size_t draws{};
        ShaderLookups lookup;
        uint64_t elapsed{};
        auto resolve_draw = [&](const gpu::CommandEvent& draw, size_t ordinal) {
            if (preparing) {
                if (!pending.empty() && pending.at(ordinal).valid())
                    return bind(pending[ordinal], input.capture, draw, ordinal);
                auto& artifact = bindings.at(ordinal);
                if (artifact.draw.packet_word_offset != draw.offset)
                    throw std::runtime_error("realtime_prepared_draw_order");
                return std::move(artifact);
            }
            step.stage = "lookup";
            const auto begin = monotonic_ns();
            try {
                auto artifact = shader_frame->bind_for_replay(draw);
                elapsed += monotonic_ns() - begin;
                lookup.hit(*shader_frame);
                return artifact;
            } catch (const gpu::Error& error) {
                if (std::string_view(error.reason) != "realtime_shader_cache_miss") throw;
                elapsed += monotonic_ns() - begin;
                ++lookup.missing;
                if (shader_requests.empty()) throw std::runtime_error("realtime_shader_compiler_unavailable");
            }
            if (fresh.empty()) {
                DrawWait wait{*this, input.capture.sequence};
                fresh = request_shaders(input.result, stop, step);
            }
            step.stage = "bind";
            const auto& artifact = fresh.at(ordinal);
            gpu::validate_compiled_draw(artifact.draw, input.capture, draw);
            return artifact;
        };
        auto spans = host_timing ? std::make_shared<gpu::HostTiming>() : nullptr;
        auto frame = replay.run(input.capture,
            {registration, flip.offset, input.attachment.draw_offset, input.after_suspend, backings,
             initial, async_gpu, input.admitted, direct_display,
             observer && menu_trace->detail(input.capture.sequence) ? &observer : nullptr, spans.get(),
             input.resident_output ? &*input.resident_output : nullptr,
             input.direct_flip ? &*input.direct_flip : nullptr},
            [&](const gpu::CommandEvent& draw, size_t ordinal) {
                check(stop);
                step = {input.capture.sequence, "bind", ordinal};
                auto artifact = resolve_draw(draw, ordinal);
                ++draws;
                step = {input.capture.sequence, "replay"};
                return artifact;
            });
        if (!preparing) lookup.emit(frame.sequence, elapsed);
        RealtimeCompletion result;
        result.shader_wait_us = (wait_ns - prior_wait) / 1000;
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
                                        resource.writer.version, resource.writer.writer == gpu::SurfaceWriter::draw, resource.resident});
        result.labels.reserve(frame.labels.size());
        for (const auto& label : frame.labels)
            result.labels.push_back({label.address, label.offset, label.bytes, label.value});
        result.rgba = frame.rgba;
        result.display = {std::move(frame.display_buffer), frame.display_offset, surface.width, surface.height};
        result.byte_storage = std::move(frame.byte_storage);
        result.direct_flip = std::move(frame.direct_flip);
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
        result.host_timing = std::move(spans);
        check(stop);
        if (preparing && draws != bindings.size()) throw std::runtime_error("shader_draw_count");
        if (engine) validate_session_completion(input, result, *engine);
        step.stage = "publish";
        // A ready future is not permission to modify shared state. Exclude
        // close while committing the validated frame and its reuse records.
        if (!queue.publish(owner, [&] {
            check(stop);
            auto remember = [&](const Artifact& artifact) {
                shaders.remember(input.capture, artifact.imported->packet, artifact);
            };
            if (compiled)
                for (auto i : compiled->admissions) remember(compiled->artifacts.at(i));
            for (const auto& artifact : fresh) remember(artifact);
            if (engine) commit(result);
            if (compiled && store.publish(compiled->publication)) exporter.publish_artifacts();
            for (const auto& alias : aliases) store.remember_alias(alias);
            std::fprintf(stderr, "RT_SHADER_FRAME %u draws=%zu wait_us=%llu blocked=%d\n",
                         frame.sequence, draws, result.shader_wait_us, waits != prior_waits);
        })) throw std::runtime_error("cancelled");
        return result;
    }
};

struct RunTiming {
    std::shared_ptr<WindowCheckpoint> checkpoint;
#ifdef PS5_ARM_PC_SAMPLE
    std::optional<ArmPcSample> pc_sample;
    ps5::cpu::Engine* sample_engine{};
#endif
    Window* window{};
    std::filesystem::path sample_directory;
    SamplingProfile::Ranges samples;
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
        launch_timing.flip();
        if (checkpoint) checkpoint->retire(timing.sequence);
        if (trace) trace->pixels(timing.sequence, rgba);
        if (!sample_directory.empty() && SamplingProfile::includes(samples, timing.sequence)) {
            const auto path = sample_directory / (std::to_string(timing.sequence) + ".rgba");
            gpu::save_capture(path.c_str(), rgba);
        }
        if (gameplay) gameplay->retired(result, *pending_engine, pending_stop, timing, rgba);
        if (gameplay && gameplay->digest_enabled(timing.sequence) && std::getenv("PS5_BENCHMARK_FRAME_DIGEST")) {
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
#ifdef PS5_ARM_PC_SAMPLE
        uint64_t owner_cpu{}, handoffs{};
        if (pc_sample->active(sequence)) {
#ifdef PS5_ARM_NATIVE_SERVICES
            owner_cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            if (!sample_engine || !ps5::cpu::arm_native_active(*sample_engine) || window)
                throw std::runtime_error("arm_pc_owner_mode");
            const auto stats = ps5::cpu::arm_native::thread_stats(*sample_engine);
            if (stats.active_workers) throw std::runtime_error("arm_pc_workers");
            handoffs = stats.handoffs;
            sample_engine = nullptr;
#else
            throw std::runtime_error("arm_pc_owner_mode");
#endif
        }
#endif
#ifdef PS5_ARM_OUTER_CLOCK
        if (!window) OuterClock::report(sequence, resume_ns, checked_return);
#endif
#ifdef PS5_ARM_PC_SAMPLE
        const auto boundary = checked_return;
#endif
        if (frame) emit(sequence);
#ifdef PS5_ARM_PC_SAMPLE
        pc_sample->returned(sequence, boundary, owner_cpu, handoffs);
#endif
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
            << R"(,"shader_wait_us":)" << t.shader_wait_us
            << R"(,"renderer_us":)" << t.renderer_us << R"(,"gpu_us":)" << t.gpu_us
            << R"(,"guest_writes_us":)" << t.guest_writes_us << R"(,"plan_us":)" << t.plan_us
            << R"(,"encode_us":)" << t.encode_us << R"(,"wait_us":)" << t.wait_us
            << R"(,"terminal_draws":)" << t.terminal_draws
            << R"(,"inline_draws":)" << t.inline_draws
            << R"(,"zero_draws":)" << t.zero_draws
            << R"(,"gpu_split":)" << (t.split ? "true" : "false")
            << R"(,"prefix_encode_us":)" << t.prefix_encode_us
            << R"(,"gpu_overlap_us":)" << t.gpu_overlap_us
            << R"(,"readback_us":)" << t.readback_us;
        if (c.unicorn_us) out << R"(,"unicorn_us":)" << *c.unicorn_us;
        else out << R"(,"cpu_timing":"upper_only")";
        out << R"(,"dispatches":)" << c.dispatches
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
        if (t.host_timing) {
            const auto& s = *t.host_timing;
            out << R"(ARM_GPU_SPANS {"sequence":)" << sequence
                << R"(,"valid":)" << (s.valid ? "true" : "false")
                << R"(,"join_ns":)" << t.join_ns
                << R"(,"last_commit_start_ns":)" << s.commit_start
                << R"(,"last_commit_end_ns":)" << s.wait_begin
                << R"(,"wait_begin_ns":)" << s.wait_begin
                << R"(,"gpu_complete_ns":)" << t.gpu_complete_ns
                << R"(,"uncertainty_ns":)" << s.uncertainty
                << R"(,"head_start_ns":)" << s.head.start << R"(,"head_end_ns":)" << s.head.end
                << R"(,"tail_start_ns":)" << s.tail.start << R"(,"tail_end_ns":)" << s.tail.end
                << R"(,"excluded_ns":)" << s.excluded_ns(t.join_ns, t.gpu_complete_ns) << "}\n";
        }
        std::clog << out.str();
        std::clog.flush();
        frame.reset();
        cpu.reset();
        resume_ns = after_ret;
        checked_return = 0;
    }
};
}

// A single scoped owner starts the compiler alongside guest execution. Keep
// explicit library-only and external-request diagnostics lazy until a draw.
SessionRender session_renderer(RealtimeOptions options, std::function<void(std::stop_token)>* prepare) {
    struct Session {
        RealtimeOptions options;
        std::filesystem::path automatic_requests;
        std::stop_token owner;
        std::optional<Renderer> renderer;
        explicit Session(RealtimeOptions options) : options(std::move(options)) {}

        void start(std::stop_token stop) {
            if (stop.stop_requested() || (renderer && stop != owner)) throw std::runtime_error("cancelled");
            if (renderer) return;
            owner = stop;
            if (!options.shader_requests.empty()) gpu::create_shader_requests(options.shader_requests);
            else if (!options.shader_exporter.empty())
                automatic_requests = create_window_shader_requests(LIVE_BUILD);
            const auto& requests = automatic_requests.empty() ? options.shader_requests : automatic_requests;
            renderer.emplace(options, requests, nullptr, gpu::ColorWritePolicy::guest, false, stop);
        }
        ~Session() {
            renderer.reset();
            // Cold packs can still be referenced by the store after shutdown.
            if (!automatic_requests.empty()) ::rmdir(automatic_requests.c_str());
        }
    };
    auto session = std::make_shared<Session>(std::move(options));
    if (prepare && !session->options.shader_exporter.empty())
        *prepare = [session](std::stop_token stop) { session->start(stop); };
    return [session](const RealtimeSubmission& input, const cpu::Engine& engine, std::stop_token stop,
                     const SessionCommit& commit) {
        session->start(stop);
        if (session->options.prepare_shaders) session->renderer->prepare(input, stop);
        return session->renderer->render(input, stop, &engine, commit);
    };
}

void bind_realtime(Limits& limits, const RealtimeOptions& options) {
    auto requests = options.shader_requests;
    if (requests.empty() && !options.gameplay_directory.empty())
        requests = options.gameplay_directory / "shader-requests";
    std::shared_ptr<MenuTrace> trace;
    SamplingProfile sampling{};
    if (!options.menu_trace.empty() || !options.sample_directory.empty())
        sampling = SamplingProfile::parse(read_validation_profile("sampling.profile"));
    if (!options.menu_trace.empty()) {
        if (mkdir(options.menu_trace.c_str(), 0700) != 0)
            throw std::runtime_error("menu_trace_directory_create_failed");
        trace = std::make_shared<MenuTrace>(options.menu_trace, sampling);
        limits.scalar_trace = [trace](auto seq, auto caller, auto sine, auto x, auto y) {
            trace->math(seq, caller, sine, x, y);
        };
    }
    if (!options.sample_directory.empty() && mkdir(options.sample_directory.c_str(), 0700) != 0)
        throw std::runtime_error("realtime_sample_directory_create_failed");

    auto timing = std::make_shared<RunTiming>();
#ifdef PS5_ARM_PC_SAMPLE
    timing->pc_sample.emplace(options.frames, limits.backend == Backend::fex && cpu::generated_arm_available(true));
#endif
    timing->trace = trace;
    timing->window = options.window;
    timing->frame_lag = options.frame_lag;
    timing->worker_optimizations = options.worker_optimizations;
    timing->sample_directory = options.sample_directory;
    timing->samples = std::move(sampling.samples);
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
    if (options.window && limits.pad_input && !requests.empty()) {
        auto journal = timing->checkpoint = std::make_shared<WindowCheckpoint>(
            requests / "window.pad", std::getenv("PS5_WINDOW_REPLAY"));
        limits.pad_input = [journal, input = limits.pad_input] { return journal->sample(input()); };
    }
    auto renderer = std::make_shared<Renderer>(options, requests, trace,
                                               gpu::ColorWritePolicy::legacy_lighting, true, limits.cancel);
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
    const auto* inputs = std::getenv("PS5_UMA_INPUTS");
    limits.lease_linear_inputs = inputs && std::string_view(inputs) == "1";
    limits.continue_submission = [consumer, timing, cross = options.frame_lag, limit = options.frames,
                                  startup = options.prepare_shaders && !options.shader_exporter.empty()](const Result& result, auto& engine, auto stop) {
        timing->cpu = result.live_cpu_timing;
        timing->pending_engine = &engine;
        timing->pending_stop = stop;
        try {
            if (!result.submission_for_file()) throw std::runtime_error("realtime_missing_submission");
            const auto seq = result.submission_for_file()->sequence;
#ifdef PS5_ARM_PC_SAMPLE
            // A deferred or synchronous retirement may clear pending_engine
            // before the checked return. Retain just this owner for sampling.
            if (timing->pc_sample->active(seq)) timing->sample_engine = &engine;
#endif
            if (timing->checkpoint) timing->checkpoint->submit(seq);
            // The menu controls input for the next guest slice. Interactive
            // decisions and the frame limit must be resolved synchronously.
            // The initial export can require a full storage proof. Finish
            // startup before starting the second guest slice's deadline.
            const bool defer = cross && !(startup && seq == 1) && seq < limit &&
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
