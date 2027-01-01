#pragma once
#include "offline_commands.hpp"
#include "../../experiments/live/scoped_indexed_draw.hpp"
#include "../../experiments/live/scoped_image_store.hpp"
#include "../../experiments/live/scoped_texel.hpp"

namespace shader_steps::indexed_images {
using namespace ps5;
using namespace ps5::runtime::live_profile;
using indexed_detail::require;
constexpr gpu::Word sh = 0x2c00;

inline bool disjoint(gpu::BufferRange a, gpu::BufferRange b) {
    if (!a.bytes || !b.bytes) return true;
    return a.address < b.address ? b.address - a.address >= a.bytes : a.address - b.address >= b.bytes;
}

// Match a unique compute registration at the allocation start. Only the
// straight-line store through S_ENDPGM is decoded, but protect both entire
// allocations, including any trailing metadata.
inline auto kernel(const gpu::SubmissionCapture& capture, const gpu::CommandEvent& launch, auto stable) {
    using namespace gpu::program_detail;
    const auto low = launch.require(sh + 0x20c);
    const auto high = launch.require(sh + 0x20d);
    const auto entry = (uint64_t(high) << 40) | (uint64_t(low) << 8);
    require(high <= 255 && entry);
    std::array<uint32_t, 15> prefix{};
    bool found = false;
    for (const auto& r : capture.resources) {
        const auto size = r.bytes.size();
        if (size < 96 || r.bytes[90] || read_field(r, 0, 4) != 0x34333231 ||
            read_field(r, 4, 4) != 24) continue;
        const auto base = read_field(r, 16, 8);
        const auto length = read_field(r, 68, 4);
        if (entry < base || (entry > base && entry - base >= length)) continue;
        require(!found && entry == base && r.address && !(r.address % 8) && !(size % 8) &&
                size <= 65536 && read_field(r, 64, 4) == size && !(length % 16) &&
                length >= sizeof(prefix) && length <= (512u << 10) &&
                relocated_program(r, 0x20c, low, high, Sections::indexed));
        gpu::check_resource_range(r.address, size);
        gpu::check_resource_range(base, length);
        const auto program = gpu::shader_allocation(capture, r, base, length, entry, launch.offset, "invalid_compute_code");
        require(stable(r.address, size) && stable(base, length));
        std::memcpy(prefix.data(), program.code.bytes.data(), sizeof(prefix));
        found = true;
    }
    require(found);
    return prefix;
}

// Accept only fresh compute tables immediately followed by a complete
// user bank, direct launch and the planner's checked partial flush/acquire.
// Never use an earlier launch's inherited controls to fill a missing field.
inline void verify(const gpu::SubmissionCapture& capture, const ScopedIndexedPlan& plan,
                   std::span<const gpu::Packet> packets, const OfflineCommands& input, auto stable) {
    const auto& commands = capture.commands;
    const auto& words = commands.words;
    const auto start = input.start;
    require(commands.address && start < plan.render_wait);
    const gpu::BufferRange stream{commands.address, words.size() * sizeof(gpu::Word)};
    gpu::check_resource_range(stream.address, stream.bytes);
    // The shared sync decoder confines DMA and its paired dword release
    // to NOP scratch. A standalone release cannot rewrite commands.
    for (const auto& e : plan.effects) {
        if (e.offset >= plan.draws.back() || e.kind != SyncStep::release || e.mask == UINT32_MAX) continue;
        gpu::check_resource_range(e.address, 8);
        require(disjoint(stream, {e.address, 8}));
    }

    // Reuse the generic direct-launch grammar for fresh SH tables, register
    // controls and barriers. Reduce only the prefix in a private register file.
    // The display wait remains unsupported by the full generic reduction.
    const gpu::Submission prefix{input.body.words.first(plan.render_wait - start), input.body.snapshots};
    gpu::CommandReducer reducer;
    size_t next = 0;
    std::vector<gpu::BufferRange> outputs;
    for (const auto& event : reducer.reduce_generic_ordered(prefix, input.address)) {
        const auto* launch = std::get_if<gpu::CommandEvent>(&event);
        if (!launch) continue;
        const auto at = start + launch->offset;
        require(launch->kind == gpu::CommandKind::dispatch && next < plan.dispatches.size() &&
                at == plan.dispatches[next] && !launch->thread_dimensions && launch->dispatch_y > 1);
        ++next;
        const auto it = std::ranges::lower_bound(packets, at - start, {}, &gpu::Packet::offset);
        require(it != packets.end() && it - packets.begin() >= 2 && it->offset + start == at &&
                at + 15 <= plan.render_wait && words[at + 5] == 0xc0004600 && words[at + 6] == 0x407 &&
                words[at + 7] == 0xc0065800 && words[at + 14] == 0x103c0 &&
                words[start + it[-1].offset] == 0xc00c7600 && it[-1].payload[0] == 0x240 &&
                it[-2].opcode == 0x63);
        const auto& table = it[-2];
        const auto bytes = table.pairs.size() * sizeof(gpu::Word);
        const auto owner = std::ranges::find(capture.resources, table.address, &gpu::Resource::address);
        require(owner != capture.resources.end() && owner->bytes.size() == bytes);
        // Read the frozen SH bank for this launch, never the final bank.
        require(launch->require(sh + 0x213) == 0xb98 && launch->require(sh + 0x207) == 8 &&
                launch->require(sh + 0x208) == 8 && launch->require(sh + 0x209) == 1);
        std::array<uint32_t, 12> user{};
        for (size_t i = 0; i < user.size(); ++i) user[i] = launch->require(sh + 0x240 + i);
        const auto scalar = scoped_image_store_input(kernel(capture, *launch, stable), user);
        require(scalar && stable(scalar->address, scalar->bytes));
        const auto cb = std::ranges::find(capture.resources, scalar->address, &gpu::Resource::address);
        std::array<uint32_t, 4> constants{};
        require(cb != capture.resources.end() && cb->bytes.size() == sizeof(constants));
        std::memcpy(constants.data(), cb->bytes.data(), sizeof(constants));
        const auto [base, data] = encode_dense_image(std::span(user).first(8), constants,
                                                    launch->count, launch->dispatch_y, launch->dispatch_z);
        // No forwarding. A destination must be independent of all frozen
        // resources (including later inputs), commands and prior outputs.
        const gpu::BufferRange output{base, data.size()};
        require(stable(base, data.size()) && disjoint(output, stream));
        for (const auto* buffer : {&capture.vertex, &capture.fragment})
            require(disjoint(output, {buffer->address, buffer->words.size() * sizeof(gpu::Word)}));
        for (const auto& r : capture.resources) require(disjoint(output, {r.address, r.bytes.size()}));
        for (const auto& r : outputs) require(disjoint(output, r));
        outputs.push_back(output);
    }
    require(next == plan.dispatches.size());
}
}
