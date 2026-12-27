#pragma once
#include "scoped_history.hpp"
#include "../gpu/indexed_htile_fill.hpp"
#include "services/counter.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_stream.hpp"
#include "../gpu/capture_stream.hpp"
#include "../gpu/realtime_shader_request.hpp"
#include "scoped_offscreen_programs.hpp"
#include "scoped_offscreen_commit.hpp"
#include "scoped_shader_key.hpp"
#include "scoped_video.hpp"
#include "../gpu/indexed_display.hpp"
#include "scoped_chain_commit.hpp"

#include <cstdio>
#include <filesystem>
#include <functional>

namespace ps5::runtime::live_profile {
// A root with no explicit flip can still transfer control to a display
// segment. Only the complete plan can authorize presentation.
inline bool offscreen_indexed(std::span<const uint32_t> words) {
    bool draw = false, dispatch = false;
    while (!words.empty()) {
        const auto header = words.front();
        if (header == 0xc004105c) return false;
        // A clear and its offscreen draws can share the display command
        // buffer. Leave draw-then-dispatch compatibility batches alone.
        if (header == 0xc0021018) return words.size() >= 4 && dispatch && draw;
        if (header == 0xc0033500 || (header == 0xc0002f00 &&
            gpu::decode_queue_draw_packet(words))) draw = true;
        if (header == 0xc0031500 && !draw) dispatch = true;
        const size_t size = header == 0x80000000 ? 1 : 2 + ((header >> 16) & 0x3fff);
        if (size > words.size()) return false;
        if (header == 0xc00c3f00) {
            auto target = gpu::decode_conditional_indirect(words.first(size));
            if (target && target->words) return draw || dispatch;
        }
        words = words.subspan(size);
    }
    return draw || dispatch;
}

// Select only a direct display batch with no preceding draws or grids.
// This is a routing hint. The reducer and commit path validate every packet.
inline bool direct_indexed_display(std::span<const uint32_t> words) {
    bool wait = false, draw = false;
    while (!words.empty()) {
        const auto h = words.front();
        const size_t n = h == 0x80000000 ? 1 : 2 + ((h >> 16) & 0x3fff);
        if (n > words.size() || h == 0xc0031500 || h == 0xc00c3f00) return false;
        if (h == 0xc0021018) {
            if (wait) return false;
            wait = true;
        }
        if (h == 0xc0033500) {
            if (!wait) return false;
            draw = true;
        }
        if (h == 0xc004105c) return draw;
        words = words.subspan(n);
    }
    return false;
}

// Count compatibility calls before validation, including submissions that
// fail before producing a flip. Shared execution errors must propagate.
struct ScopedIndexedRoutes {
    uint64_t shared_flips{}, direct_flips{}, specialized_flips{};
    uint64_t no_store{}, unmatched{}, declined{};

    uint64_t attempts() const { return no_store + unmatched + declined; }
    uint64_t failures() const { return attempts() - specialized_flips; }

    ScopedSyncResult execute(const char* store, std::span<const uint32_t> words,
                             bool& presented, auto&& shared, auto&& specialized) {
        presented = false;
        if (!store) ++no_store;
        else if (!offscreen_indexed(words) && !direct_indexed_display(words)) ++unmatched;
        else if (auto result = shared(presented)) {
            if (presented) {
                ++shared_flips;
                if (direct_indexed_display(words)) ++direct_flips;
            }
            return *result;
        } else ++declined;

        // The compatibility renderer returns only after retiring its flip.
        auto result = specialized();
        presented = true;
        ++specialized_flips;
        return result;
    }
};

// A queue-history capture may contain additional resources. Preserve the
// exact standalone compiler input on a miss, outside the replay journal.
// Publish the frame last so a partial extended input cannot appear standalone.
inline void save_pack_input(const std::filesystem::path& dir, std::span<const uint8_t> identity,
                            bool extended) {
    const auto parts = gpu::indexed_identity_parts(identity,extended);
    if (mkdir(dir.c_str(),0700)) throw std::runtime_error("pack_input_create_failed");
    if (extended) gpu::save_capture((dir / "ranges.bin").c_str(),parts.ranges);
    gpu::save_capture((dir / "frame.ps5s").c_str(),parts.frame);
}

// The host controls both paths. No guest-controlled executable or path
// enters the request. An export marker wakes the normal validating loader.
struct ScopedShaderRequests {
    std::filesystem::path root;
    std::stop_token stop;
    std::chrono::steady_clock::time_point deadline;
    services::Counter& guest_counter;
    uint64_t completed{};
    using Time = services::Counter::Time;
    std::function<void(Time,Time)> defer_counter_waits{};

    void exclude_pause(Time begin, Time end) {
        guest_counter.exclude_host_pause(begin,end);
        if (defer_counter_waits) defer_counter_waits(begin,end);
    }

    void prepare(const std::filesystem::path& pack, std::span<const uint8_t> identity,
                 bool extended, size_t draws, size_t grids) {
        auto check_active = [&] {
            if (stop.stop_requested()) throw std::runtime_error("cancelled");
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("realtime_export_timeout");
        };
        check_active();
        if (!draws || draws > 4096 || grids > 4096 || (grids && !extended))
            throw std::runtime_error("invalid_indexed_export_count");
        // No guest can run during a host shader export. Keep the worker
        // deadline on the host clock, and exclude only a completed pause.
        const auto begin = services::Counter::Clock::now();
        const auto dir = root / pack.filename();
        save_pack_input(dir,identity,extended);
        const auto counts = std::to_string(draws) + " " + std::to_string(grids) + "\n";
        const auto temp = dir / "request.tmp";
        gpu::save_capture(temp.c_str(),{reinterpret_cast<const uint8_t*>(counts.data()),counts.size()});
        check_active();
        std::filesystem::rename(temp,dir / "request.ready");
        gpu::wait_for_shader_export(dir,stop,deadline);
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(pack)))
            throw std::runtime_error("missing_indexed_export");
        exclude_pause(begin, services::Counter::Clock::now());
        ++completed;
    }
};

// A requested replay runs synchronously with all guest threads stopped.
// Measure only the host replay itself, after any export and before guest
// timestamps or resource publication. A rejected replay earns no adjustment.
template<class Render, class Now = decltype(&services::Counter::Clock::now)>
auto scoped_host_replay(ScopedShaderRequests* requests, Render&& render,
                        Now now = &services::Counter::Clock::now) {
    if (!requests) return render();
    const auto begin = now();
    auto result = render();
    requests->exclude_pause(begin, now());
    return result;
}

// Only direct batches without a complete pack identity or a matching pack
// may use the compatibility renderer and its independent resource checks.
// An existing pack must pass every validation and execute successfully.
inline std::optional<ScopedSyncResult> execute_scoped_indexed_stream(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture capture, uint64_t descriptor, auto&& clock_ticks, auto&& owned,
        const services::ScopedVm& vm, ScopedRegisterHistory& history, const char* store,
        auto&& counter, bool& presented, bool* varied, gpu::IndexedPresentation* display_request,
        const char* capture_dir = nullptr, ScopedShaderRequests* requests = nullptr,
        std::optional<gpu::BufferRange> previous_fill = {}) try {
    const bool direct = direct_indexed_display(capture.commands.words);
    const auto* registration = video.registration(1);
    if (!registration) throw std::runtime_error("missing_offscreen_display_bounds");
    const auto attr = std::bit_cast<std::array<uint32_t,20>>(registration->attribute);
    gpu::OfflineDisplay display{registration->handle,attr[3],attr[4],registration->addresses,attr[1],attr[5],attr[8]};
    display.validate();
    auto exclude_display = [&](uint64_t address, size_t bytes) {
        for (auto base : display.addresses)
            if (base < address ? address-base < display.allocation_size() : base-address < bytes)
                throw std::runtime_error("offscreen_display_alias");
    };
    exclude_display(capture.commands.address,capture.commands.words.size()*4);
    exclude_display(descriptor,16);
    auto ranges = capture_resources(engine,mappings,capture,shaders,nullptr,&display);
    if (!ranges.missing.empty()) {
        if (direct) return std::nullopt;
        throw std::runtime_error("incomplete_offscreen_ranges");
    }
    auto original = gpu::encode_submission(capture);
    const bool extended = !ranges.overflow.empty();
    if (extended) original = gpu::indexed_identity(original,gpu::stream::encode_ranges(ranges.overflow,{}));
    const auto path = std::filesystem::path(store) / scoped_shader_key(original);
    if (direct && !(requests && extended) && std::filesystem::symlink_status(path).type() == std::filesystem::file_type::not_found)
        return std::nullopt;
    for (auto& r : ranges.overflow) capture.resources.push_back(std::move(r));
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const auto plan = gpu::plan_indexed_segments({capture.commands.words,memory}, capture.commands.address,
        gpu::IndexedTailPolicy::uma, extended ? gpu::indexed_context_policy() : gpu::IndexedRegisterPolicy::strict);
    if (plan.skipped_context_pairs) {
        if (plan.segments.size() != 1 || (plan.flip && !plan.existing_display))
            throw std::runtime_error("unsupported_indexed_context_recovery");
        std::fprintf(stderr, "scoped_indexed_skipped_context_pairs=%zu\n", plan.skipped_context_pairs);
    }
    if (direct && (!plan.flip || plan.segments.size() != 1))
        throw std::runtime_error("invalid_scoped_indexed_chain");
    auto require_pack = [&](bool stream) {
        if ((!stream || extended) && std::filesystem::is_directory(path)) return;
        if (requests && (extended || !stream) &&
            std::filesystem::symlink_status(path).type() == std::filesystem::file_type::not_found) {
            size_t grids = 0;
            // Direct display chains own their own validated clear steps.
            // Offscreen and existing-display passes dispatch every grid.
            if (extended && (!plan.flip || plan.existing_display || plan.repeated_wait))
                for (const auto& segment : plan.segments)
                    for (const auto& step : segment.queue.steps)
                        grids += std::holds_alternative<gpu::GridStep>(step);
            requests->prepare(path,original,extended,plan.draws,grids);
            return;
        }
        if (capture_dir && (!stream || extended)) {
            try { save_pack_input(std::filesystem::path(capture_dir)/"pack-input",original,extended); }
            catch (...) { std::fputs("scoped_pack_input_save_failed\n",stderr); }
        }
        throw std::runtime_error(stream ? "missing_indexed_stream_pack" : "missing_indexed_shader_pack");
    };
    const bool chained = plan.segments.size() > 1;
    auto verify_passes = [&] {
        if (!plan.depth_entries.empty()) history.check_depth_entry();
        std::set<gpu::Address> programs;
        for (const auto& segment : plan.segments) {
            history.check_defaults(segment.queue);
            programs.merge(verify_scoped_offscreen_programs(engine,shaders,capture,segment.queue,owned,
                segment.offset ? nullptr : &plan));
        }
        return programs;
    };
    if (plan.repeated_wait) {
        // The post-wait grid clears the selected CMASK, then a base draw
        // and optional same-target overlays produce scanout. Retire both with the preceding offscreen work.
        if (!extended || !plan.flip || plan.existing_display || !plan.wait ||
            plan.wait->offset < plan.segments.back().offset)
            throw std::runtime_error("invalid_indexed_display_pass");
        video.validate_surface(engine,mappings,plan.flip->handle,plan.flip->buffer);
        const auto address = gpu::indexed_display_address(capture,plan,display);
        const auto& queue = plan.segments.front().queue;
        const auto programs = verify_passes();
        require_pack(true);
        auto rendered = scoped_host_replay(requests, [&] {
            return gpu::replay_indexed_passes(capture,queue,original,path,true,&plan,address);
        });
        const auto surface = std::ranges::find(rendered.writes,address,&gpu::Resource::address);
        if (surface == rendered.writes.end()) throw std::runtime_error("missing_indexed_display_write");
        gpu::IndexedPresentation request{address,display.width,display.height,{}};
        std::vector<uint8_t> pixels;
        if (display_request) pixels.resize(size_t(display.width)*display.height*4);
        const bool changed = (display_request || varied) &&
            gpu::read_indexed_display(*surface,display.width,display.height,pixels);
        if (display_request) gpu::retain_indexed_scanout(request,pixels);
        const auto ticks = counter();
        const auto result = commit_scoped_offscreen(engine,mappings,vm,registers,capture,queue,
            rendered.writes,programs,descriptor,clock_ticks,&history,rendered.proofs,&display,&plan);
        video.retire_validated_flip(plan.flip->buffer,plan.flip->argument,ticks);
        if (display_request) *display_request = std::move(request);
        if (varied) *varied = changed;
        presented = true;
        return result;
    }
    if (plan.existing_display) {
        video.validate_surface(engine,mappings,plan.flip->handle,plan.flip->buffer);
        const auto address = gpu::indexed_display_address(capture,plan,display);
        const auto& queue = plan.segments.front().queue;
        // Withhold the complete scanout from every shader and grid. Restore
        // it for independent commit-time ownership and live byte checks.
        auto it = std::ranges::find(capture.resources,address,&gpu::Resource::address);
        const auto index = it - capture.resources.begin();
        auto surface = std::move(*it);
        capture.resources.erase(it);
        const auto programs = verify_passes();
        require_pack(true);
        auto rendered = scoped_host_replay(requests, [&] {
            return gpu::replay_indexed_passes(capture,queue,original,path,extended,&plan);
        });
        bool changed = false;
        gpu::IndexedPresentation request{address,display.width,display.height,{}};
        if (display_request || varied) {
            std::vector<uint8_t> pixels;
            if (display_request) pixels.resize(size_t(display.width)*display.height*4);
            changed = gpu::read_indexed_display(surface,display.width,display.height,pixels);
            if (display_request) gpu::retain_indexed_scanout(request,pixels);
        }
        capture.resources.insert(capture.resources.begin()+index,std::move(surface));
        const auto ticks = counter();
        const auto result = commit_scoped_offscreen(engine,mappings,vm,registers,capture,queue,
            rendered.writes,programs,descriptor,clock_ticks,&history,rendered.proofs,&display,chained ? &plan : nullptr);
        video.retire_validated_flip(plan.flip->buffer,plan.flip->argument,ticks);
        if (display_request) *display_request = std::move(request);
        if (varied) *varied = changed;
        presented = true;
        return result;
    }
    if (plan.flip) {
        video.validate_surface(engine,mappings,plan.flip->handle,plan.flip->buffer);
        std::set<gpu::Address> programs;
        for (const auto& segment : plan.segments) {
            exclude_display(segment.address,segment.words*4);
            history.check_defaults(segment.queue);
            programs.merge(verify_scoped_offscreen_programs(engine,shaders,capture,segment.queue,owned));
        }
        const auto address = gpu::indexed_display_address(capture,plan,display);
        require_pack(true);
        if (display_request) *display_request = {address,display.width,display.height,{}};
        const auto rendered = scoped_host_replay(requests, [&] {
            return gpu::execute_indexed_chain(capture,plan,address,[&](auto draws,auto current) {
                return gpu::replay_indexed_batch(capture,original,draws,current,path.c_str(),display_request);
            });
        });
        if (display_request && !display_request->texture)
            throw std::runtime_error("missing_indexed_display_texture");
        const auto ticks = counter();
        const auto result = commit_scoped_chain(engine,mappings,vm,registers,capture,plan,
                                                rendered.writes,programs,descriptor,clock_ticks,address);
        video.retire_validated_flip(plan.flip->buffer,plan.flip->argument,ticks);
        presented = true;
        if (varied) *varied = !rendered.distinct_rgb.empty() && rendered.distinct_rgb.back() > 1;
        return result;
    }
    for (const auto& r : capture.resources) exclude_display(r.address,r.bytes.size());
    // Only extended packs authenticate segment addresses as well as ordinals.
    if (chained && (!extended || !plan.draws || plan.before_flip))
        throw std::runtime_error("unsupported_indexed_offscreen_chain");
    const auto& queue = plan.segments.front().queue;
    const auto programs = verify_passes();
    if (!plan.draws) {
        if (!gpu::standalone_indexed_grid(queue)) throw std::runtime_error("unsupported_offscreen_compute");
    } else require_pack(chained);
    auto result = scoped_host_replay(requests, [&] {
        return gpu::replay_indexed_passes(capture,queue,original,path,extended,&plan,0,previous_fill);
    });
    const auto next_fill = !chained && extended ?
        gpu::indexed_htile_fill(capture,queue,result.writes,result.proofs) : std::nullopt;
    const auto retired = commit_scoped_offscreen(engine,mappings,vm,registers,capture,queue,result.writes,programs,descriptor,clock_ticks,
                                   &history,result.proofs,nullptr,chained ? &plan : nullptr,result.occlusion,previous_fill);
    history.depth_fill = next_fill;
    return retired;
} catch (const gpu::Error& e) {
    throw std::runtime_error(e.reason);
}
}
