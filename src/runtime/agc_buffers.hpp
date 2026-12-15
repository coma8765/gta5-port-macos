#pragma once
#include "gpu/buffer_view.hpp"
#include "runtime/agc_shaders.hpp"
#include "runtime/agc_tables.hpp"

namespace ps5::runtime {
namespace agc_detail {
// Optional data stage, only after verified shader capture.
inline void capture_indexed_buffers(cpu::Engine& engine, const services::Shader& shaders,
                                    gpu::SubmissionCapture& capture, uint64_t top) try {
    using namespace gpu;
    const auto& commands = capture.commands;
    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    const auto dispatch = indexed_dispatch({commands.words, snapshots}, commands.address);
    const auto lanes = dispatch.lanes();
    const auto entry = dispatch.entry();
    const auto registered = shaders.verified_program(engine.memory(),
        {0x20c, dispatch.command.require(0x2e0c), 0x20d, dispatch.command.require(0x2e0d)});
    if (!registered || registered->record.type != 0) return;
    const auto code = registered->record.code;
    const auto it = std::ranges::find(snapshots, code, &Snapshot::address);
    if (it == snapshots.end() || it->data.size() != registered->sizes.code ||
        entry < code || entry - code >= it->data.size()) return;

    // Only this decoder proves the two indexed accesses using s[0:3] and
    // s[4:7]. Unrecognized code does not authorize any user-data reads.
    dispatch.program(it->data.subspan(entry - code));
    std::vector<BufferRange> ranges;
    for (auto slot : {0x2e40u, 0x2e44u}) {
        const auto view = describe_buffer(dispatch.descriptor(slot), lanes);
        // The entire active DCB allocation is reserved, including padding,
        // unsubmitted commands and inactive portions of the register slots.
        if (!view.address || (view.address < top && view.address + view.size > commands.address)) return;
        ranges.push_back({view.address, view.size});
    }
    append_agc_resources(engine, capture, ranges);
} catch (const gpu::Error&) {
    // Unsupported layouts are retained for diagnosis, never marked executed.
}
}

// Called with the guest paused and the active DCB checked. The command,
// table, program and data stages commit separately so an unsupported shader
// or inaccessible buffer never discards earlier diagnostic evidence.
// Return only whether the registered shader snapshots committed.
inline bool capture_agc_resources(cpu::Engine& engine, const services::Shader& shaders,
                                  gpu::SubmissionCapture& capture, uint64_t down, uint64_t top) try {
    using namespace gpu;
    const auto& commands = capture.commands;
    const auto size = commands.words.size() * sizeof(Word);
    if (!capture.resources.empty() || !commands.address || commands.address > down || down >= top ||
        ((down | top) & 3) || size > down - commands.address ||
        !engine.gpu_readable(commands.address, size)) return false;
    std::vector<BufferRange> sh;
    const bool tables = capture_agc_tables(engine, capture, down, top, &sh);
    // Table-free capture still requires a verified direct program. A malformed
    // indirect packet cannot pass the direct decoder with empty snapshots.
    if (tables && sh.empty()) return false;
    if (!capture_agc_shaders(engine, shaders, capture, sh)) return false;

    agc_detail::capture_indexed_buffers(engine, shaders, capture, top);
    return true;
} catch (const gpu::Error&) {
    return false;
}
}
