#pragma once

#include "cpu/arm_capture_refresh.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "runtime/agc_first_draw_inputs.hpp"

#include <array>

namespace ps5::runtime {
namespace fragment_storage_capture_detail {
// The prefetch and M0 move precede a fixed-offset, two-DWORD S_BUFFER_LOAD
// from the unchanged SGPR 16:19 descriptor. Subsequent code is irrelevant to
// this particular read. The compiled replay independently validates all ABI
// bindings, including any additional reads made by the rest of the program.
inline std::optional<gpu::BufferRange> parameter_pair(
        const gpu::fragment_resource::RegisteredEntry& program, const gpu::CommandEvent& draw) {
    const auto start = program.binding.entry() - program.resource.address;
    if (program.resource.bytes.size() - start < 4 * sizeof(gpu::Word)) return {};
    const auto prefetch = program.word(0);
    if (prefetch < 0xbfa00001 || prefetch > 0xbfa00003 ||
        program.word(1) != 0xbefc0314 || !gpu::ProceduralProgram::pair_load(program.word(2)) ||
        program.word(3) != 0xfa000000)
        return {};
    const auto pgm = draw.require(0x2c0b);
    const auto user_count = ((pgm >> 1) & 31) | ((pgm >> 27) & 1) << 5;
    if (user_count < 20) throw gpu::Error{"fragment_pair_user_count", draw.offset};
    return gpu::BufferRange{gpu::parameter_buffer(draw).load_address<2>(0), 2 * sizeof(gpu::Word)};
}

// For the same entry prefix, the first load writes SGPRs at or above
// 16. The second scalar load thus still sees the original SGPR 12:15
// phase descriptor. The compiled ABI can bind its full bounded 91-record
// view, including reads by other draws sharing that descriptor.
inline std::optional<gpu::BufferRange> phase_prefix(
        const gpu::fragment_resource::RegisteredEntry& program, const gpu::CommandEvent& draw) {
    const auto start = program.binding.entry() - program.resource.address;
    if (program.resource.bytes.size() - start < 6 * sizeof(gpu::Word) ||
        program.word(4) != 0xf4201a86 || program.word(5) != 0xfa000570)
        return {};
    const auto phase = gpu::phase_buffer(draw);
    (void)phase.load_address<1>(0x570);
    return gpu::BufferRange{phase.address(), phase.size_bytes()};
}

inline gpu::DrawRequirements missing_storage_prefixes(const gpu::SubmissionCapture& capture,
                                                      const gpu::FrameCommands& frame,
                                                      std::span<const gpu::Snapshot> snapshots,
                                                      bool reuse = false, bool prefilter = false) {
    using namespace gpu::fragment_resource;
    gpu::DrawRequirements plan;
    bool validated = false;
    // Cache only successful exact pixel registrations in this immutable capture.
    // An index never escapes the scan. A full table falls back to normal lookup.
    struct Checked { gpu::Word lo, hi; std::size_t index; };
    std::array<Checked, 16> checked;
    std::size_t count = 0;
    auto resolve = [&](const gpu::CommandEvent& draw) -> RegisteredEntry {
        if (!reuse) return bound_entry(capture, draw, false);
        if (!validated) validate_capture(capture);
        validated = true;
        const auto binding = reduced_draw_binding(capture, draw, false);
        for (std::size_t i = 0; i < count; ++i)
            if (checked[i].lo == binding.lo && checked[i].hi == binding.hi)
                return {binding, capture.resources[checked[i].index], false};
        const auto program = lookup(capture, binding, false, prefilter);
        if (prefilter && count < checked.size())
            checked[count++] = {binding.lo, binding.hi,
                                static_cast<std::size_t>(&program.resource - capture.resources.data())};
        return program;
    };
    for (const auto& event : frame.events) {
        const auto* draw = std::get_if<gpu::CommandEvent>(&event);
        if (!draw || draw->kind != gpu::CommandKind::draw) continue;
        // Recheck the current packet, user count and descriptors even on a hit.
        const auto program = resolve(*draw);
        const auto pair = parameter_pair(program, *draw);
        if (!pair) continue;
        for (const auto& range : {pair, phase_prefix(program, *draw)}) {
            if (!range) continue;
            if (reuse) {
                if (!gpu::find_resource_range(range->address, range->bytes, snapshots).empty()) continue;
            } else {
                try {
                    gpu::resource_range(range->address, range->bytes, snapshots);
                    continue;
                } catch (const gpu::Error& error) {
                    if (std::string_view(error.reason) != "missing_range") throw;
                }
            }
            const auto duplicate = std::ranges::any_of(plan.ranges, [&](const gpu::DrawRange& row) {
                return row.address == range->address && row.size == range->bytes;
            });
            if (!duplicate) plan.ranges.push_back({range->address, range->bytes, false});
        }
    }
    return plan;
}
}

inline std::optional<gpu::SubmissionCapture> capture_fragment_storage_prefixes(
        cpu::Engine& engine, const services::DirectMemory& direct, const gpu::SubmissionCapture& capture,
        const DynamicAgcState& state, const DynamicVertexAuthority& authority,
        std::optional<gpu::FrameCommands>* paused_frame = nullptr) {
    using namespace gpu;
    first_draw_capture_detail::validate_authority(engine, direct, capture, state, authority);
    std::vector<Snapshot> snapshots;
    snapshots.reserve(capture.resources.size());
    for (const auto& resource : capture.resources) snapshots.push_back({resource.address, resource.bytes});
    // Only borrow the reduction of this same paused DCB and indirect tables.
    // Resource snapshots and all ownership checks remain local to this call.
    std::optional<FrameCommands> local;
    if (!paused_frame || !*paused_frame) {
        paused_frame = nullptr;
        local = CommandReducer{}.reduce_frame({capture.commands.words, snapshots},
                                               capture.commands.address, FramePolicy::generic);
    }
    const auto& frame = paused_frame ? **paused_frame : *local;
    const bool prefilter = cpu::arm_native_active(engine);
    const auto plan = fragment_storage_capture_detail::missing_storage_prefixes(
        capture, frame, snapshots, paused_frame != nullptr, prefilter);
    if (plan.ranges.empty()) return {};

    gpu::metal::ReplayWrites writes;
    std::vector<TiledSurface> targets;
    for (const auto& event : frame.events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) writes.observe(*sync);
        else if (const auto& draw = std::get<CommandEvent>(event); draw.kind == CommandKind::draw)
            targets.push_back(tiled_target(draw, TiledFormatPolicy::compiled));
    }
    for (const auto& range : plan.ranges) {
        const auto address = range.address;
        const auto bytes = range.size;
        if (first_draw_capture_detail::overlaps(address, bytes, authority.bottom, authority.top - authority.bottom) ||
            std::ranges::any_of(targets, [&](const TiledSurface& target) {
                return first_draw_capture_detail::overlaps(address, bytes, target.address, target.size);
            }))
            throw Error{"fragment_storage_write_alias", 0, address, bytes, "resource"};
        writes.require_unchanged(address, bytes, capture.commands.words.size());
        if (!direct.gpu_readable(engine, address, bytes))
            throw Error{"unowned_fragment_storage", 0, address, bytes, "resource"};
    }
    if (plan.ranges.size() > max_submission_resources - capture.resources.size())
        throw Error{"fragment_storage_resource_limit", 0};
    const auto fill_writes = draw_detail::collect_geometry_fill_writes(capture, true, paused_frame, prefilter);
    auto staged = draw_detail::stage_draw_inputs(capture, plan, fill_writes,
        [&](Address address, std::size_t bytes) {
            Resource resource{address, PS5_CAPTURE_STORAGE(std::vector<uint8_t>(bytes))};
            if (engine.memory().read(address, resource.bytes) != cpu::CopyResult::ok)
                throw Error{"unreadable_fragment_storage", 0, address, bytes, "resource"};
            uma::read(direct, capture, "scalar", address, resource.bytes);
            return resource;
        }, [&](const BufferExtent& output, std::size_t offset) {
            validate_dynamic_fill_output(direct, engine, authority.bottom, authority.top, output, offset);
        });
    validate_submission(staged, runtime_layout(staged.origin));
    return staged;
}
}
