#include "offline_render.hpp"
#include "compiled_artifact.hpp"
#include "gpu/bridge.hpp"
#include "mixed.hpp"
#include "observed_batch.hpp"
#include "offline_compute.hpp"
#include "pixel_replay.hpp"
#include "rdna_replay.hpp"

#include <cstdio>
#include <cstring>
#include <map>
#include <zlib.h>

namespace ps5::gpu {
namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

void check_metal(int rc) {
    if (rc) throw Error{rc == 77 ? "metal_unavailable" : "render_failed", 0, 0, 0, "renderer"};
}

void write_png(const fs::path& path, const OfflineReadback& image) {
    const auto [w,h] = std::pair{image.width, image.height};
    if (!w || !h || w > 16384 || h > 16384 || size_t(w)*h*4 != image.rgba.size())
        throw Error{"invalid_readback_size", 0};
    Bytes raw(image.rgba.size() + h);
    for (size_t row = 0; row < h; ++row)
        std::memcpy(raw.data()+row*(4*w+1)+1, image.rgba.data()+row*4*w, 4*w);
    uLongf size = compressBound(raw.size());
    Bytes compressed(size);
    if (compress2(compressed.data(), &size, raw.data(), raw.size(), Z_BEST_SPEED) != Z_OK)
        throw Error{"png_compression_failed", 0};
    compressed.resize(size);
    Bytes png{137,80,78,71,13,10,26,10};
    auto big = [](Bytes& into, Word value) {
        for (int i = 24; i >= 0; i -= 8) into.push_back(uint8_t(value >> i));
    };
    auto chunk = [&](const char* tag, const Bytes& data) {
        big(png, data.size());
        const auto at = png.size();
        png.insert(png.end(), tag, tag + 4);
        png.insert(png.end(), data.begin(), data.end());
        big(png, crc32(0, png.data() + at, png.size() - at));
    };
    Bytes header;
    big(header, w);
    big(header, h);
    header.insert(header.end(), {8,6,0,0,0});
    chunk("IHDR", header);
    chunk("IDAT", compressed);
    chunk("IEND", {});
    auto* file = std::fopen(path.c_str(), "wbx");
    if (!file) throw Error{"frame_create_failed", 0};
    const auto written = std::fwrite(png.data(), 1, png.size(), file);
    if (std::fclose(file) || written != png.size()) {
        std::remove(path.c_str());
        throw Error{"frame_write_failed", 0};
    }
}

bool overlaps(Address a, size_t n, Address b, size_t m) {
    return n && m && (a < b ? b - a < n : a - b < m);
}

OfflineReadback registered_batch(const SubmissionCapture& capture, const OfflineDisplay& display,
                                 BatchRenderer& renderer) {
    display.validate();
    if (display.mode)
        throw Error{"unsupported_display_format", 0, 0, 0, "registration"};
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto frame = CommandReducer{}.reduce_frame({capture.commands.words, memory},
                                                      capture.commands.address, FramePolicy::generic);
    const auto slot = frame.flip.buffer;
    if (!display.contains(slot) || !frame.matches_flip_registration(display.handle, slot) ||
        (frame.rendering_wait && !display.contains(frame.rendering_wait->index)))
        throw Error{"ordered_flip_registration_mismatch", frame.flip.offset, 0, 0, "registration"};

    // Use the same attachment history and final-writer proof as ordered
    // artifact replay. A sample, a clear or an arbitrary last draw is insufficient.
    const metal::ReplayRegistration registration{display.handle, slot, display.address(slot),
                                                  display.width, display.height, display.width * 4};
    const metal::OrderedFrameReplay plan(capture, registration,
        [&](const CommandEvent& draw, size_t, const FillBatch&, const metal::ReplayWrites&) {
            const auto fragment = resolve_draw_fragment(capture, draw, draw.require(0xa1b6));
            metal::SampledSurfaces samples{};
            std::ranges::copy(draw_surfaces(draw, fragment.profile), samples.begin());
            return samples;
        });
    const ObservedBatch batch(capture);
    if (!plan.complete || batch.draw_count() != plan.draws.size())
        throw Error{"ordered_profile_draw_count_mismatch", frame.flip.offset};
    for (size_t i = 0; i < plan.draws.size(); ++i) {
        const auto& expected = plan.draws[i].versions;
        const auto& actual = batch.dependencies(i);
        if (expected.before != actual.before || expected.after != actual.after ||
            !std::ranges::equal(std::span(expected.sampled).first(actual.sampled.size()), actual.sampled) ||
            std::ranges::any_of(std::span(expected.sampled).subspan(actual.sampled.size()),
                                [](const auto& sample) { return sample.has_value(); }))
            throw Error{"ordered_profile_surface_version_mismatch", plan.draws[i].packet.offset};
    }
    OfflineReadback image{plan.flip_target.width, plan.flip_target.height, {}};
    check_metal(batch.run_target(renderer, plan.flip_target.address, image.rgba));
    // AnyPS5 7251c7a8 DisplayBuffer.cpp, decodeUnorm8Texel. The validated
    // batch attachment has RGBA8 byte order. VideoOut can interpret its
    // bytes as BGRA8. Export RGBA PNGs without changing GPU memory.
    if (display.format == 0) {
        if (image.rgba.size() != size_t(display.width) * display.height * 4)
            throw Error{"invalid_readback_size", 0};
        for (size_t i = 0; i < image.rgba.size(); i += 4)
            std::swap(image.rgba[i], image.rgba[i+2]);
    }
    return image;
}

OfflineReadback ordered(const SubmissionCapture& capture, const fs::path& directory) {
    const auto manifest = directory / "export/frame.json";
    const auto registration = directory / "registration.json";
    const auto pack = directory / "pack/pack.json";
    const auto proof = directory / "draw70-storage-proof.json";
    if (!fs::is_regular_file(manifest) || !fs::is_regular_file(registration))
        throw Error{"missing_ordered_frame_artifacts", 0, 0, 0, "registration"};
    OfflineReadback image;
    check_metal(replay_ordered_frame(capture, encode_submission(capture),
        manifest.c_str(), registration.c_str(), false, 0, fs::is_regular_file(pack) ? pack.c_str() : nullptr,
        fs::is_regular_file(proof) ? proof.c_str() : nullptr, false, nullptr, &image));
    return image;
}
}

struct OfflineRenderer::State {
    fs::path output;
    size_t count{}, blanks{};
    bool diagnostic_only{}, failed{}, seen_graphics{}, known_graphics{};
    struct ComputeBindings {
        CommandReducer registers{};
        std::optional<Word> instances;
    };
    std::map<Word, ComputeBindings> bindings;
    std::optional<DisplayUse> active;
    std::optional<MetalRenderer> triangles;
    std::optional<BatchRenderer> batches;
    std::map<Word, FrameQueue> queues;
    std::vector<Resource> writes;
    std::vector<Write> completed;
    std::optional<ImageReport> report;

    // Only completed GPU outputs can supply a range absent from a subsequent
    // snapshot. A fresh CPU observation supersedes any intersecting version.
    void invalidate(Address base, size_t size) {
        std::erase_if(writes, [&](const auto& r) { return overlaps(base, size, r.address, r.bytes.size()); });
    }
    void publish(Address base, Bytes bytes) {
        if (active) active->check_write(base, bytes.size(), 0);
        invalidate(base, bytes.size());
        size_t total = bytes.size();
        for (const auto& r : writes) total += r.bytes.size();
        if (total > 128u << 20 || writes.size() >= 4096)
            throw Error{"offline_write_limit", 0, base, bytes.size(), "resource"};
        completed.push_back({base, bytes.size(), uint32_t(crc32(0, bytes.data(), bytes.size()))});
        writes.push_back({base, std::move(bytes)});
    }

    void sync(const SubmissionCapture& capture, std::span<const uint64_t> ticks) {
        // As in AnyPS5 7251c7a8 Pm4.cpp DecodeLabelWrite/ReleaseMemValue,
        // a null destination has no effect. Use only the recorded guest tick.
        std::vector<offline::SyncStep> steps;
        const auto& commands = capture.commands;
        try { steps = offline::decode_scoped_sync(commands.words, commands.address); }
        catch (const offline::SyncDecodeError& e) {
            const auto header = e.offset < commands.words.size() ? commands.words[e.offset] : 0;
            throw Error{"unsupported_sync_packet", e.offset, 0, 0, "packet", header};
        }
        std::vector<Snapshot> memory;
        for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
        size_t sample = 0, blank = 0;
        Address scratch = 0, end = 0;
        Word value = 0;
        for (const auto& step : steps) {
            using enum offline::SyncStep::Kind;
            switch (step.kind) {
            case blank_flip:
                // Signed index -1 has no surface and cannot emit an image.
                if (capture.queue_id != 1) throw Error{"invalid_blank_queue", step.offset, 0, 0, "sync"};
                if (active && step.value != active->registration.handle)
                    throw Error{"unmatched_blank_handle", step.offset, 0, 0, "registration"};
                ++blank;
                break;
            case nop:
                scratch = commands.address + (step.offset + 1)*4;
                end = commands.address + (step.offset + step.length)*4;
                break;
            case dma:
                if (step.address < scratch || step.address >= end)
                    throw Error{"invalid_scratch_target", step.offset, step.address, 4, "resource"};
                value = 0;
                break;
            case release:
                if (step.mask == UINT32_MAX) {
                    value = Word(step.value);
                    Bytes bytes(sizeof(value));
                    std::memcpy(bytes.data(), &value, sizeof(value));
                    publish(step.address, std::move(bytes));
                } else if (step.address) {
                    resource_range(step.address, 8, memory);
                    if (step.timestamp && sample >= ticks.size())
                        throw Error{"missing_release_timestamp", step.offset, step.address, 8, "sync"};
                    const auto data = step.timestamp ? ticks[sample++] : step.value;
                    Bytes bytes(8);
                    std::memcpy(bytes.data(), &data, 8);
                    publish(step.address, std::move(bytes));
                }
                break;
            case wait:
                if ((value & step.mask) != step.value)
                    throw Error{"unsatisfied_wait", step.offset, step.address, 4, "sync"};
                break;
            case event:
            case acquire:
                break; // Serial owner waits for all work before accepting the next submit.
            }
        }
        if (sample != ticks.size()) throw Error{"extra_release_timestamp", 0, 0, 0, "sync"};
        if (blank) active.reset();
        blanks += blank;
    }

    size_t run(const SubmissionCapture& original, const fs::path& source, std::span<const uint64_t> ticks,
               const OfflineDisplay* display, bool fresh_graphics) {
        completed.clear();
        report.reset();
        if (original.commands.words.empty()) throw Error{"empty_submission_buffer", 0};
        auto emit = [&](const OfflineReadback& image, bool registered = false) {
            if (!diagnostic_only) write_png(output / ("frame-" + std::to_string(count + 1) + ".png"), image);
            size_t nonblack = 0;
            for (size_t i = 0; i < image.rgba.size(); i += 4)
                nonblack += (image.rgba[i] | image.rgba[i + 1] | image.rgba[i + 2]) != 0;
            report = ImageReport{image.width, image.height, nonblack,
                                 uint32_t(crc32(0, image.rgba.data(), image.rgba.size())), registered};
            ++count;
            return size_t{1};
        };
        for (const auto* b : {&original.commands, &original.vertex, &original.fragment})
            invalidate(b->address, b->words.size()*4);
        for (const auto& r : original.resources) invalidate(r.address, r.bytes.size());
        if (original.queue_id == 1 && !seen_graphics) {
            seen_graphics = true;
            known_graphics = original.sequence == 1 || fresh_graphics;
        }
        const bool clean = original.queue_id == 1 && known_graphics;
        if (active && display && active->registration != *display)
            throw Error{"changed_display_registration", 0, 0, 0, "registration"};
        auto forget_bindings = [&] {
            if (active) throw Error{"unproven_display_transition", 0, 0, 0, "registration"};
            bindings.erase(original.queue_id);
            if (original.queue_id == 1) known_graphics = false;
        };
        const auto root = source.parent_path();
        const bool artifacts = !source.empty() && source.filename() == "frame.ps5s" &&
            (fs::exists(root / "registration.json") || fs::exists(root / "export/frame.json"));
        if (artifacts) {
            forget_bindings();
            if (!ticks.empty()) throw Error{"extra_release_timestamp", 0};
            if (display) throw Error{"ambiguous_display_registration", 0, 0, 0, "registration"};
            // Only the full live artifact path requires a matched registration receipt.
            return emit(ordered(original, root), original.origin == Origin::live);
        }
        std::optional<SubmissionCapture> extended;
        if (!writes.empty()) {
            extended.emplace(original);
            for (const auto& r : writes) extended->resources.push_back(r);
        }
        const auto& capture = extended ? *extended : original;
        const auto& words = capture.commands.words;
        if (capture.vertex.words.empty() && capture.fragment.words.empty() && offline::compute_stream(words)) {
            offline::ComputeStream stream{capture, ticks, clean, display};
            // Register files are immutable snapshots. Share only the last
            // successful reduction on this queue, never its resource views.
            auto prior = bindings.find(capture.queue_id);
            if (prior != bindings.end()) {
                stream.registers = prior->second.registers;
                stream.instances = prior->second.instances;
            } else if (bindings.size() >= 4096) throw Error{"offline_queue_limit", 0};
            stream.active = active ? &*active : nullptr;
            stream.run(false);
            for (auto& r : stream.writes) publish(r.address, std::move(r.bytes));
            bindings[capture.queue_id] = {std::move(stream.registers), stream.instances};
            if (stream.flip) {
                active = DisplayUse{*display, *stream.flip};
                const auto result = emit({display->width, display->height, std::move(stream.display_pixels)}, true);
                report->display_memory = true;
                return result;
            }
            return 0;
        }
        if (words.front() == 0xc0064900 || words.front() == 0xc0081000 || words.front() == 0xc0004600) {
            sync(capture, ticks);
            return 0;
        }
        // Legacy decoders do not expose the resulting SH, UC and CX state.
        forget_bindings();
        if (!ticks.empty()) throw Error{"extra_release_timestamp", 0};
        OfflineReadback image;
        if (words.front() == 0xc0001200 && capture.fragment.words.empty()) {
            if (!batches) batches.emplace();
            if (display) return emit(registered_batch(capture, *display, *batches), true);
            const ObservedBatch batch(capture);
            check_metal(batch.run(*batches, image.rgba));
            const auto dims = batch.final_dimensions();
            image.width = dims[0];
            image.height = dims[1];
        } else if (capture.fragment.words.empty() && capture.vertex.words.empty()) {
            std::vector<Snapshot> memory;
            for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
            const auto dispatch = indexed_dispatch({words, memory}, capture.commands.address);
            Address destination{};
            Bytes result;
            check_metal(execute_indexed_dispatch(dispatch, memory, destination, result));
            publish(destination, std::move(result));
            return 0;
        } else if (words.front() == 0xc0067600 && words.size() > 1 && words[1] == 14) {
            Readback rgba;
            check_metal(render_mixed(capture, rgba));
            image = {readback_side, readback_side, Bytes(rgba.begin(), rgba.end())};
        } else if (capture.fragment.words.size() == 3 && std::ranges::equal(capture.vertex.words, triangle_vertex)) {
            auto& queue = queues[capture.queue_id];
            const auto& frame = submit_snapshot(queue, capture);
            if (!triangles) triangles.emplace();
            Readback clear, rgba;
            check_metal(triangles->render(frame.draw, frame.shaders, clear, rgba));
            queue.complete(frame.draw.fence);
            queue.flip(frame.draw.fence);
            queue.discard(frame.draw.fence);
            image = {readback_side, readback_side, Bytes(rgba.begin(), rgba.end())};
        } else {
            ImageView target{};
            Bytes rows;
            check_metal(replay_pixel(capture, rows, &target, [&](Address address, Bytes bytes) {
                publish(address, std::move(bytes));
            }));
            image.width = target.width;
            image.height = target.height;
            for (size_t y = 0; y < target.height; ++y) {
                auto first = rows.begin() + y*target.row_bytes;
                image.rgba.insert(image.rgba.end(), first, first + target.width*4);
            }
        }
        return emit(image);
    }
};

OfflineRenderer::OfflineRenderer(const fs::path& output) : state(std::make_unique<State>()) {
    state->output = output;
}
OfflineRenderer::~OfflineRenderer() = default;
size_t OfflineRenderer::blank_flips() const { return state->blanks; }
std::span<const OfflineRenderer::Write> OfflineRenderer::completed_writes() const {
    if (state->failed) throw Error{"offline_stream_failed", 0};
    return state->completed;
}
std::optional<OfflineRenderer::ImageReport> OfflineRenderer::last_image() const {
    if (state->failed) throw Error{"offline_stream_failed", 0};
    return state->report;
}
size_t OfflineRenderer::frames() const { return state->count; }
void OfflineRenderer::replay_rejected(const SubmissionCapture& capture, std::span<const uint64_t> ticks,
                                      const OfflineDisplay* display, bool fresh) && {
    auto terminal = std::move(state);
    if (!terminal || terminal->failed) throw Error{"offline_stream_failed", 0};
    terminal->diagnostic_only = true;
    terminal->run(capture, {}, ticks, display, fresh);
}

size_t OfflineRenderer::submit(const SubmissionCapture& capture, const fs::path& source,
                               std::span<const uint64_t> ticks, const OfflineDisplay* display,
                               bool fresh_graphics) {
    if (state->failed) throw Error{"offline_stream_failed", 0};
    state->failed = true;
    const auto emitted = state->run(capture, source, ticks, display, fresh_graphics);
    state->failed = false;
    return emitted;
}
}
