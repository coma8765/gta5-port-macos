#pragma once

#include "scoped_capture.hpp"
#include "gpu/capture_draw_inputs.hpp"
#include "gpu/metal/replay_writes.hpp"
#include "gpu/raster.hpp"
#include "gpu/tiled.hpp"
#include "runtime/agc_attachment_capture.hpp"
#include "runtime/smem_plan.hpp"

namespace ps5::runtime::live_profile {
struct AutomaticInputs {
    gpu::FrameCommands frame;
    std::vector<LinearSampledBacking> sampled;
};

inline AutomaticInputs plan_automatic_inputs(gpu::SubmissionCapture& capture, uint64_t descriptor,
                                              auto&& copy_input) {
    using namespace gpu;
    std::optional<FrameCommands> reduced;
    std::vector<draw_detail::FillWrite> fills;
    const auto geometry = draw_detail::plan_geometry_capture(capture, fills, true, &reduced, true);
    AutomaticInputs input{std::move(*reduced), {}};

    // Fill data is inline. Ordered replay versions the destinations and
    // draw attachments, so none of these belong in the paused inputs.
    std::map<Address, size_t> outputs;
    metal::ReplayWrites writes;
    for (const auto& event : input.frame.events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            writes.observe(*sync);
            continue;
        }
        const auto& cmd = std::get<CommandEvent>(event);
        if (cmd.kind != CommandKind::draw) continue;
        // Reject incomplete lists before following any vertex pointers.
        validate_primitive_list(static_cast<PrimitiveTopology>(cmd.require(0xc242)), cmd.count,
                                cmd.first_vertex(), cmd.offset, FramePolicy::generic);
        const auto target = tiled_target(cmd, TiledFormatPolicy::compiled);
        outputs[target.address] = std::max(outputs[target.address], target.size);
    }
    auto protect = [&](Address address, size_t bytes) {
        check_resource_range(address, bytes);
        exclude_agc_descriptor(descriptor, address, bytes);
        writes.require_unchanged(address, bytes, capture.commands.words.size());
        for (const auto& [output, size] : outputs)
            if (fill_overlaps({output, 0, 0, size}, address, bytes))
                throw Error{"automatic_attachment_alias", 0, address, bytes, "resource"};
        for (const auto& fill : fills)
            check_fill_input(fill.extent, address, bytes, fill.offset);
    };
    for (const auto& resource : capture.resources) protect(resource.address, resource.bytes.size());
    auto read = [&](Address address, size_t bytes) {
        protect(address, bytes);
        Resource resource{address, std::vector<uint8_t>(bytes)};
        copy_input(address, resource.bytes);
        return resource;
    };
    for (const auto& fill : fills)
        check_fill_input(fill.extent, capture.commands.address, capture.commands.words.size()*4, fill.offset);
    std::vector<BufferRange> layout;
    for (const auto& r : capture.resources) layout.push_back({r.address, r.bytes.size()});
    auto append = [&](Address address, size_t bytes) -> const Resource& {
        layout.push_back({address, bytes});
        validate_ranges({capture.commands.address, capture.commands.words.size()*4}, {}, {}, layout);
        capture.resources.push_back(read(address, bytes));
        return capture.resources.back();
    };

    // Preserve descriptor boundaries. Overlapping vertex slices can
    // share one snapshot without widening them to the V# capacity.
    std::map<Address, std::array<Word, 8>> descriptors;
    smem::Plan vertices;
    for (const auto& draw : geometry.draws) {
        const auto& vertex = *draw.vertex;
        auto [it, inserted] = descriptors.try_emplace(vertex.descriptor);
        if (inserted) {
            const auto& bytes = append(vertex.descriptor, sizeof(it->second)).bytes;
            std::memcpy(it->second.data(), bytes.data(), bytes.size());
        }
        const auto range = plan_vertex_range(it->second, vertex.count, vertex.first,
                                             FramePolicy::generic, vertex.descriptor);
        vertices.push_back({range.selected_address, range.selected_bytes, range.base});
    }
    auto materialize = [&](smem::Plan ranges) {
        std::ranges::sort(ranges, {}, &smem::Range::address);
        smem::Plan groups;
        for (const auto& range : ranges) {
            check_resource_range(range.address, range.bytes);
            if (!groups.empty()) {
                auto& prev = groups.back();
                const auto distance = range.address - prev.address;
                if (distance < prev.bytes || (distance == prev.bytes && range.root && range.root == prev.root)) {
                    if (range.root != prev.root)
                        throw Error{"automatic_root_alias", 0, range.address, range.bytes, "resource"};
                    prev.bytes = std::max<size_t>(prev.bytes, distance + range.bytes);
                    continue;
                }
            }
            groups.push_back(range);
        }
        for (const auto& range : groups) append(range.address, range.bytes);
    };
    materialize(std::move(vertices));

    // First resolve registered fragment programs' scalar descriptor
    // loads, then follow only buffer accesses proved by that same program.
    smem::ProgramCopies copies;
    const auto roots = smem::plan_borrowed(capture, input.frame, true, copies);
    // An existing small geometry or program snapshot at an SRT address
    // does not establish the descriptor table used for shader binding.
    for (const auto& event : input.frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd || cmd->kind != CommandKind::draw) continue;
        const auto config = cmd->require(0x2c0b);
        if ((((config >> 1) & 31) | ((config >> 22) & 32)) != 30) continue;
        const Address root = cmd->require(0x2c28) | (Address(cmd->require(0x2c29)) << 32);
        if (!root || root % 16 || std::ranges::none_of(roots, [root](const auto& r) {
                return r.root == root && r.address == root;
            }))
            throw Error{"invalid_realtime_shader_srt", cmd->offset, root, 0, "resource"};
    }
    materialize(roots);
    auto ranges = smem::plan_borrowed(capture, input.frame, false, copies);
    size_t next = 0;
    for (const auto& range : ranges)
        if (range.root && (next == roots.size() || roots[next++] != range))
            throw Error{"smem_root_plan_changed", 0};
    if (next != roots.size()) throw Error{"smem_root_plan_changed", 0};
    std::erase_if(ranges, [](const auto& range) { return range.root != 0; });
    // Geometry and fragment stages may share the same constant buffer.
    // Merge their overlapping reads before taking a single paused copy.
    for (const auto& r : geometry.ranges) ranges.push_back({r.address, r.size});
    materialize(std::move(ranges));

    // Linear texture backings have their own budget and do not consume
    // PS5S slots. The renderer verifies usage and all backing aliases.
    size_t remaining = 32u << 20;
    for (const auto& event : input.frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd || cmd->kind != CommandKind::draw || cmd->get(0x2c0f) != 0xd0000fac) continue;
        std::array<Word, 8> image{};
        for (Word i = 0; i < image.size(); ++i) image[i] = cmd->require(0x2c0c+i);
        if (std::ranges::find(input.sampled, image, &LinearSampledBacking::descriptor) != input.sampled.end())
            continue;
        if ((image[1] & ~0xc00000ffu) != (56u << 20) || (image[2] & ~0x0fffcfffu) ||
            image[4] || image[5] != 0x700000 || image[6] || image[7])
            throw Error{"unsupported_linear_sampled_image", cmd->offset};
        const Address address = (Address(image[0]) << 8) | (Address(image[1] & 255) << 40);
        const Word width = 1 + (image[1] >> 30) + ((image[2] & 4095) << 2);
        const size_t bytes = size_t((width * 4 + 255) & ~255u) * (1 + (image[2] >> 14));
        if (input.sampled.size() == 8 || bytes > remaining)
            throw Error{"linear_sampled_backing_budget", cmd->offset, address, bytes, "resource"};
        remaining -= bytes;
        input.sampled.push_back({image, read(address, bytes)});
    }
    return input;
}

inline AutomaticInputs capture_automatic_inputs(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, gpu::SubmissionCapture& capture, auto&& owned,
        uint64_t descriptor = 0) try {
    using namespace gpu;
    const auto generation = mappings.generation();
    capture_scoped_state(engine, mappings, shaders, descriptor, capture, owned,
                         nullptr, nullptr, ScopedTableLayout::packed);
    auto input = plan_automatic_inputs(capture, descriptor, [&](Address address, std::span<uint8_t> data) {
        if (!mappings.gpu_readable(engine, address, data.size()))
            throw Error{"unowned_automatic_input", 0, address, data.size(), "resource"};
        if (engine.memory().read(address, data) != cpu::CopyResult::ok)
            throw Error{"unreadable_automatic_input", 0, address, data.size(), "resource"};
    });
    if (generation != mappings.generation()) throw std::runtime_error("changed_automatic_mapping");
    validate_agc_submission(engine, capture, descriptor);
    return input;
} catch (gpu::Error& error) {
    // State capture publishes its resource vector only on success.
    if (!error.stage && std::string_view(error.reason) == "invalid_submission_resource_count")
        error.stage = capture.resources.empty() ? "automatic_state" : "automatic_draw_inputs";
    throw;
}
}
