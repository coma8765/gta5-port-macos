#include "cpu/arm_capture_refresh.hpp"
#include "runtime/smem_contract.hpp"
#include "runtime/uma_capture.hpp"

#include "gpu/metal/replay_writes.hpp"
#include "runtime/agc_first_draw_inputs.hpp"

#include <algorithm>
#include <limits>
#include <string_view>

namespace ps5::runtime::smem {
namespace {
constexpr std::size_t max_requests = 4096;
constexpr std::size_t max_root_bytes = 128;
constexpr uint64_t address_limit = uint64_t{1} << 48;

[[noreturn]] void fail(const char* reason, Range range = {}) {
    throw gpu::Error{reason, 0, range.address, range.bytes, "resource"};
}

bool intersects(Range a, Range b) {
    return a.bytes && b.bytes && (a.address <= b.address
        ? b.address - a.address < a.bytes : a.address - b.address < b.bytes);
}

struct Protection {
    Plan forbidden;
    gpu::metal::ReplayWrites writes;
    std::vector<uint64_t> roots;

    void check(Range range) const {
        for (const auto& other : forbidden)
            if (intersects(range, other)) fail("smem_protected_overlap", range);
        // A descriptor consumer looks up its own exact root. A partial
        // overlap with an older snapshot cannot relocate or widen it.
        for (const auto root : roots)
            if (intersects(range, {root, 1}) && (range.address != root || range.bytes > max_root_bytes))
                fail("smem_protected_overlap", range);
        writes.require_unchanged(range.address, range.bytes, std::numeric_limits<std::size_t>::max());
    }
};

// The caller supplies the validated reduction from this same paused submission.
// A single immutable snapshot cannot represent a changing shader input.
Protection protect(cpu::Engine& engine, const services::DirectMemory& direct,
                   const gpu::SubmissionCapture& capture, const DynamicVertexAuthority& authority,
                   std::size_t prefix, const gpu::FrameCommands& frame) {
    Protection result;
    result.forbidden.push_back({authority.dcb, 7 * sizeof(uint64_t)});
    result.forbidden.push_back({authority.bottom, authority.down - authority.bottom});
    for (const auto* buffer : {&capture.vertex, &capture.fragment})
        result.forbidden.push_back({buffer->address, buffer->words.size() * sizeof(gpu::Word)});
    for (std::size_t i = 0; i < prefix; ++i) {
        const auto& r = capture.resources[i];
        result.forbidden.push_back({r.address, r.bytes.size()});
    }
    std::vector<gpu::BufferExtent> outputs;
    for (const auto& event : frame.events) {
        if (const auto* sync = std::get_if<gpu::SyncEvent>(&event)) {
            result.writes.observe(*sync);
            continue;
        }
        const auto& cmd = std::get<gpu::CommandEvent>(event);
        if (cmd.kind == gpu::CommandKind::draw) {
            const auto surface = gpu::tiled_target(cmd, gpu::TiledFormatPolicy::compiled);
            result.forbidden.push_back({surface.address, surface.size});
            // Keep the same indirect table boundary as captured_descriptor.
            const auto count = cmd.get(0x2c0b).value_or(0);
            if ((((count >> 1) & 31) | ((count >> 22) & 32)) == 30) {
                const auto lo = cmd.require(0x2c0c + 28);
                const auto hi = cmd.require(0x2c0c + 29);
                const auto root = lo | (uint64_t(hi) << 32);
                if (root && root % 16 == 0) result.roots.push_back(root);
            }
            continue;
        }
        if (outputs.size() == gpu::max_fill_steps) throw gpu::Error{"fill_batch_limit", cmd.offset};
        const auto fill = gpu::decode_fill_footprint(cmd);
        gpu::draw_detail::validate_fill_program(capture, fill, cmd.offset);
        const auto& dst = fill.output;
        validate_dynamic_fill_output(direct, engine, authority.bottom, authority.top, dst, cmd.offset);
        for (const auto& prior : outputs)
            if ((prior.address != dst.address || prior.size != dst.size) &&
                gpu::fill_overlaps(dst, prior.address, prior.size))
                throw gpu::Error{"partial_fill_alias", cmd.offset};
        for (const auto& r : capture.resources)
            gpu::check_fill_input(dst, r.address, r.bytes.size(), cmd.offset);
        outputs.push_back(dst);
        result.forbidden.push_back({dst.address, dst.size});
    }
    return result;
}

struct Group {
    Range span;
    bool requested;
    std::vector<std::size_t> snapshots;
};

// Union overlaps first. Adjacency alone must never pull in a previously
// captured allocation or bridge two independent DirectMemory mappings.
std::vector<Group> group_ranges(const gpu::SubmissionCapture& capture, std::size_t prefix,
                                const Plan& ranges, const services::DirectMemory& direct,
                                const Protection& protection) {
    std::vector<Group> inputs;
    inputs.reserve(ranges.size() + capture.resources.size());
    for (const auto& r : ranges) {
        if (!r.address || !r.bytes || (r.address | r.bytes) % sizeof(gpu::Word) ||
            r.address >= address_limit || r.bytes > address_limit - r.address)
            fail("smem_invalid_range", r);
        if (r.bytes > gpu::max_submission_bytes) fail("smem_budget", r);
        if (r.root && (r.root > r.address || r.root % sizeof(gpu::Word)))
            fail("smem_invalid_range", r);
        inputs.push_back({r, true, {}});
    }
    for (auto i = prefix; i < capture.resources.size(); ++i) {
        const auto& r = capture.resources[i];
        if (r.address >= address_limit || r.bytes.size() > address_limit - r.address)
            fail("smem_invalid_range", {r.address, r.bytes.size()});
        inputs.push_back({{r.address, r.bytes.size()}, false, {i}});
    }
    std::ranges::sort(inputs, {}, [](const Group& g) { return g.span.address; });
    std::vector<Group> groups;
    for (auto& item : inputs) {
        if (groups.empty() || !intersects(groups.back().span, item.span)) {
            groups.push_back(std::move(item));
            continue;
        }
        auto& prior = groups.back();
        if (prior.requested && item.requested && prior.span.root != item.span.root)
            fail("smem_protected_overlap", item.span);
        if (item.requested) prior.span.root = item.span.root;
        prior.span.bytes = std::max<std::size_t>(prior.span.bytes, item.span.address - prior.span.address + item.span.bytes);
        prior.requested |= item.requested;
        prior.snapshots.insert(prior.snapshots.end(), item.snapshots.begin(), item.snapshots.end());
    }
    std::vector<Group> merged;
    for (auto& item : groups) {
        if (!merged.empty() && item.requested && merged.back().requested) {
            auto& prior = merged.back();
            const auto size = prior.span.bytes + item.span.bytes;
            if (prior.span.root == item.span.root &&
                (prior.span.root || (prior.snapshots.empty() && item.snapshots.empty())) &&
                prior.span.address + prior.span.bytes == item.span.address &&
                size <= max_root_bytes &&
                std::ranges::find(protection.roots, item.span.address) == protection.roots.end() &&
                direct.gpu_contains(prior.span.address, size)) {
                prior.span.bytes = size;
                prior.snapshots.insert(prior.snapshots.end(), item.snapshots.begin(), item.snapshots.end());
                continue;
            }
        }
        merged.push_back(std::move(item));
    }
    return merged;
}
}

gpu::SubmissionCapture materialize(cpu::Engine& engine, const services::DirectMemory& direct,
        const gpu::SubmissionCapture& capture, const DynamicAgcState& state,
        const DynamicVertexAuthority& authority, std::size_t prefix, const gpu::FrameCommands& frame, const Plan& ranges) {
    gpu::validate_submission(capture, gpu::Layout::disjoint);
    first_draw_capture_detail::validate_authority(engine, direct, capture, state, authority);
    if (!prefix || prefix > capture.resources.size()) fail("smem_invalid_authority");
    if (ranges.size() > max_requests) fail("smem_budget");

    const auto protection = protect(engine, direct, capture, authority, prefix, frame);
    auto groups = group_ranges(capture, prefix, ranges, direct, protection);
    // The renderer can match an indirect binding against any small snapshot
    // at the final user pair. Never let unrelated geometry or registration
    // bytes become an implicit table, even with an empty direct-read plan.
    for (auto root : protection.roots) {
        const auto old = std::ranges::find(capture.resources, root, &gpu::Resource::address);
        if (old == capture.resources.end() || old->bytes.size() > max_root_bytes) continue;
        if (std::ranges::none_of(groups, [root](const Group& group) {
                return group.requested && group.span.address == root && group.span.root == root;
            }))
            fail("smem_protected_overlap", {root, old->bytes.size()});
    }
    if (groups.size() > gpu::max_submission_resources - prefix) fail("smem_budget");
    // An old snapshot must not widen a descriptor table or bridge a gap
    // between unrelated loads. Prove every byte from the same pointer.
    auto ordered = ranges;
    std::ranges::sort(ordered, {}, &Range::address);
    std::vector<gpu::BufferRange> layout;
    for (std::size_t i = 0; i < prefix; ++i)
        layout.push_back({capture.resources[i].address, capture.resources[i].bytes.size()});
    for (const auto& g : groups) {
        const auto [address, bytes, root] = g.span;
        if (root) {
            auto end = address;
            for (const auto& read : ordered) {
                if (read.address > end) break;
                if (read.root == root && read.address >= address)
                    end = std::max<uint64_t>(end, read.address + read.bytes);
            }
            if (end < address + bytes) fail("smem_protected_overlap", g.span);
        }
        if (g.requested) {
            protection.check(g.span);
            if (std::ranges::find(protection.roots, address) != protection.roots.end() && root != address)
                fail("smem_protected_overlap", g.span);
            if (!direct.gpu_readable(engine, address, bytes))
                fail("smem_range_not_visible", g.span);
        }
        layout.push_back({address, bytes});
    }
    // Include PS5S descriptors, commands and checksum before any payload read.
    auto words = [](const gpu::WordBuffer& b) {
        return gpu::BufferRange{b.address, b.words.size() * sizeof(gpu::Word)};
    };
    try {
        gpu::validate_ranges(words(capture.commands), words(capture.vertex), words(capture.fragment), layout);
    } catch (const gpu::Error& error) {
        if (std::string_view(error.reason) == "submission_too_large") fail("smem_budget");
        throw;
    }

    // Preserve the pre-existing snapshot order, then append descriptor
    // tables before new storage views, as in the two-pass discovery order.
    std::stable_partition(groups.begin(), groups.end(), [](const Group& g) { return g.span.root != 0; });
    auto staged = capture;
    std::vector<bool> retired(capture.resources.size());
    for (const auto& g : groups) {
        if (!g.requested) continue;
        gpu::Resource live{g.span.address, PS5_CAPTURE_STORAGE(std::vector<uint8_t>(g.span.bytes))};
        if (engine.memory().read(live.address, live.bytes) != cpu::CopyResult::ok)
            fail("smem_range_unreadable", g.span);
        uma::read(direct, capture, g.span.root ? "smem_root" : "smem_buffer", live.address, live.bytes);
        for (const auto index : g.snapshots) {
            const auto& old = capture.resources[index];
            const auto view = std::span(live.bytes).subspan(old.address - live.address, old.bytes.size());
            if (!std::ranges::equal(view, old.bytes)) fail("smem_stale_resource", g.span);
            retired[index] = true;
        }
        if (g.snapshots.empty()) staged.resources.push_back(std::move(live));
        else {
            const auto first = std::ranges::min(g.snapshots);
            staged.resources[first] = std::move(live);
            retired[first] = false;
        }
    }
    for (std::size_t i = retired.size(); i > prefix; --i)
        if (retired[i - 1]) staged.resources.erase(staged.resources.begin() + (i - 1));
    gpu::validate_submission(staged, gpu::Layout::disjoint);
    return staged;
}
}
