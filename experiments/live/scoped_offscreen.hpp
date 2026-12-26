#pragma once
#include "scoped_history.hpp"
#include "gpu/indexed_segments.hpp"
#include "gpu/indexed_stream.hpp"
#include "../gpu/capture_stream.hpp"
#include "scoped_offscreen_programs.hpp"
#include "scoped_offscreen_commit.hpp"
#include "scoped_shader_key.hpp"
#include "scoped_video.hpp"
#include "../gpu/indexed_display.hpp"
#include "scoped_chain_commit.hpp"

#include <filesystem>

namespace ps5::runtime::live_profile {
// A root with no explicit flip can still transfer control to a display
// segment. Only the complete plan can authorize presentation.
inline bool offscreen_indexed(std::span<const uint32_t> words) {
    bool draw = false;
    while (!words.empty()) {
        const auto header = words.front();
        if (header == 0xc004105c || header == 0xc0021018) return false;
        if (header == 0xc0033500) draw = true;
        const size_t size = header == 0x80000000 ? 1 : 2 + ((header >> 16) & 0x3fff);
        if (size > words.size()) return false;
        if (header == 0xc00c3f00) {
            auto target = gpu::decode_conditional_indirect(words.first(size));
            if (target && target->words) return draw;
        }
        words = words.subspan(size);
    }
    return draw;
}

inline ScopedSyncResult execute_scoped_indexed_stream(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, ScopedVideo& video, ScopedQueueRegisters& registers,
        gpu::SubmissionCapture capture, uint64_t descriptor, auto&& clock_ticks, auto&& owned,
        const services::ScopedVm& vm, const ScopedRegisterHistory& history, const char* store,
        auto&& counter, bool& presented, bool* varied) try {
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
    if (!ranges.missing.empty()) throw std::runtime_error("incomplete_offscreen_ranges");
    auto original = gpu::encode_submission(capture);
    const bool extended = !ranges.overflow.empty();
    if (extended) original = gpu::indexed_identity(original,gpu::stream::encode_ranges(ranges.overflow,{}));
    for (auto& r : ranges.overflow) capture.resources.push_back(std::move(r));
    std::vector<gpu::Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address,r.bytes});
    const auto plan = gpu::plan_indexed_segments({capture.commands.words,memory},capture.commands.address);
    if (plan.flip) {
        video.validate_surface(engine,mappings,plan.flip->handle,plan.flip->buffer);
        for (const auto& segment : plan.segments) {
            exclude_display(segment.address,segment.words*4);
            history.check_defaults(segment.queue);
            verify_scoped_offscreen_programs(engine,shaders,capture,segment.queue,owned);
        }
        const auto address = gpu::indexed_display_address(capture,plan,display);
        const auto path = std::filesystem::path(store) / scoped_shader_key(original);
        if (!extended || !std::filesystem::is_directory(path))
            throw std::runtime_error("missing_indexed_stream_pack");
        const auto rendered = gpu::execute_indexed_chain(capture,plan,address,[&](auto draws,auto current) {
            return gpu::replay_indexed_batch(capture,original,draws,current,path.c_str());
        });
        const auto ticks = counter();
        const auto result = commit_scoped_chain(engine,mappings,vm,registers,capture,plan,
                                                rendered.writes,descriptor,clock_ticks,address);
        video.retire_validated_flip(plan.flip->buffer,plan.flip->argument,ticks);
        presented = true;
        if (varied) *varied = !rendered.distinct_rgb.empty() && rendered.distinct_rgb.back() > 1;
        return result;
    }
    for (const auto& r : capture.resources) exclude_display(r.address,r.bytes.size());
    if (plan.segments.size() != 1) throw std::runtime_error("unsupported_indexed_offscreen_chain");
    const auto& queue = plan.segments.front().queue;
    history.check_defaults(queue);
    verify_scoped_offscreen_programs(engine,shaders,capture,queue,owned);
    const auto path = std::filesystem::path(store) / scoped_shader_key(original);
    if (!std::filesystem::is_directory(path)) throw std::runtime_error("missing_indexed_shader_pack");
    auto result = gpu::execute_indexed_passes(capture,queue,[&](const gpu::IndexedDrawStep& draw,
            std::span<const gpu::Snapshot> current, size_t ordinal) {
        const auto pair = path / ("pair"+std::to_string(ordinal));
        std::optional<gpu::IndexedStreamPosition> position;
        if (extended) position = gpu::IndexedStreamPosition{capture.commands.address,ordinal};
        return gpu::replay_indexed_draw(capture,original,draw,current,pair.c_str(),position);
    });
    return commit_scoped_offscreen(engine,mappings,vm,registers,capture,queue,result.writes,descriptor,clock_ticks);
} catch (const gpu::Error& e) {
    throw std::runtime_error(e.reason);
}
}
