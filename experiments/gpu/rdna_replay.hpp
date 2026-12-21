#pragma once
#include "compute.hpp"
#include "gpu/buffer_view.hpp"
#include "gpu/indexed_compute.hpp"
#include "gpu/submission.hpp"

#include <bit>
#include <cstring>

// The dispatch and views have already passed either standalone PS5S
// validation or ordered stream validation (including sidecar disjointness).
inline int execute_indexed_dispatch(const ps5::gpu::IndexedDispatch& dispatch,
                                    std::span<const ps5::gpu::Snapshot> resources,
                                    ps5::gpu::Address& destination, std::vector<uint8_t>& output) {
    using namespace ps5::gpu;
    static_assert(std::endian::native == std::endian::little);
    const auto lanes = dispatch.lanes();
    const auto entry = dispatch.entry();
    // The remainder of one capture range must be the complete program.
    std::span<const uint8_t> program;
    for (auto [base, bytes] : resources) {
        if (entry >= base && entry - base < bytes.size()) {
            program = bytes.subspan(entry - base);
            break;
        }
    }
    const auto code = dispatch.program(program);
    const auto src = resolve_buffer(dispatch.descriptor(0x2e40), resources, lanes);
    const auto dst = resolve_buffer(dispatch.descriptor(0x2e44), resources, lanes);
    auto overlaps_output = [&](Address address, std::size_t size) {
        return address < dst.address + dst.bytes.size() && dst.address < address + size;
    };
    if (overlaps_output(entry, program.size()) || overlaps_output(src.address, src.bytes.size()))
        throw Error{"compute_alias", dispatch.command.offset, dst.address, dst.bytes.size()};

    SyncState sync;
    for (const auto& event : dispatch.before) sync.apply(event, true);
    sync.finish();
    // The supported indexed operations touch exactly offset zero. Keep the
    // untouched bytes of each record and every inactive record in the result.
    std::vector<Word> packed_in(lanes), packed_out(lanes);
    for (Word i = 0; i < lanes; ++i)
        std::memcpy(&packed_in[i], src.bytes.data() + i * src.stride, sizeof(Word));
    if (int rc = ComputeRenderer{}.run_rdna(code, packed_in, packed_out)) return rc;
    // run_rdna returns success only after Metal command buffer completion.
    for (const auto& event : dispatch.after) sync.apply(event, true);
    sync.finish();
    std::vector<uint8_t> result(dst.bytes.begin(), dst.bytes.end());
    for (Word i = 0; i < lanes; ++i)
        std::memcpy(result.data() + i * dst.stride, &packed_out[i], sizeof(Word));
    destination = dst.address;
    output.swap(result);
    return 0;
}

// Offline, self-contained PS5S. Each capture begins with unknown SH state.
// The capture origin is metadata and grants no live queue or memory access.
inline int replay_rdna(const ps5::gpu::SubmissionCapture& capture, std::vector<uint8_t>& output) {
    using namespace ps5::gpu;
    validate_submission(capture);
    std::vector<Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const auto dispatch = indexed_dispatch({capture.commands.words, resources}, capture.commands.address);
    Address destination{};
    return execute_indexed_dispatch(dispatch, resources, destination, output);
}
