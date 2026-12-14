#pragma once
#include "compute.hpp"
#include "gpu/buffer_view.hpp"
#include "gpu/shader/rdna.hpp"
#include "gpu/submission.hpp"

#include <bit>
#include <cstring>

// Offline, self-contained PS5S. Each capture begins with unknown SH state.
// The capture origin is metadata and grants no live queue or memory access.
inline int replay_rdna(const ps5::gpu::SubmissionCapture& capture, std::vector<uint8_t>& output) {
    using namespace ps5::gpu;
    static_assert(std::endian::native == std::endian::little);
    validate_submission(capture);
    std::vector<Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    CommandReducer reducer([](Word reg) {
        return (reg >= 0x2e07 && reg <= 0x2e09) || (reg >= 0x2e0c && reg <= 0x2e0d) ||
               (reg >= 0x2e12 && reg <= 0x2e13) || (reg >= 0x2e40 && reg <= 0x2e47);
    });
    const auto events = reducer.reduce({capture.commands.words, resources});
    if (events.empty()) throw Error{"workload_order", capture.commands.words.size()};
    const auto& dispatch = events.front();
    if (dispatch.kind != CommandKind::dispatch) throw Error{"workload_order", dispatch.offset};
    if (dispatch.offset + 5 != capture.commands.words.size())
        throw Error{"workload_order", dispatch.offset + 5};

    // Initial v0 is the local thread index. Restrict the global grid to a
    // single 1D workgroup so every lane writes a distinct destination record.
    const Word lanes = dispatch.require(0x2e07);
    if (!lanes || lanes > 1024 || dispatch.require(0x2e08) != 1 || dispatch.require(0x2e09) != 1 ||
        dispatch.count != (dispatch.thread_dimensions ? lanes : 1))
        throw Error{"single_workgroup", dispatch.offset};
    if (dispatch.require(0x2e12) != 0 || dispatch.require(0x2e13) != 16)
        throw Error{"unsupported_compute_layout", dispatch.offset};

    const Address low = dispatch.require(0x2e0c);
    const Address high = dispatch.require(0x2e0d);
    if (high > 0xff) throw Error{"invalid_compute_entry", dispatch.offset};
    const Address entry = (low << 8) | (high << 40);
    // The remainder of one capture range must be the complete program.
    std::span<const uint8_t> program;
    for (auto [base, bytes] : resources) {
        if (entry >= base && entry - base < bytes.size()) {
            program = bytes.subspan(entry - base);
            break;
        }
    }
    if (program.empty()) throw Error{"missing_range", dispatch.offset, entry, sizeof(Word)};
    if (program.size() % sizeof(Word) || program.size() / sizeof(Word) > max_rdna_words ||
        program.size() > (Address{1} << 48) - entry)
        throw Error{"invalid_compute_entry", dispatch.offset, entry, program.size()};

    // Eight user SGPRs hold the two adjacent four-word buffer descriptors.
    auto view = [&](Word first) {
        std::array<Word, 4> descriptor;
        for (Word i = 0; i < descriptor.size(); ++i) descriptor[i] = dispatch.require(first + i);
        return resolve_buffer(descriptor, resources, lanes);
    };
    const auto src = view(0x2e40);
    const auto dst = view(0x2e44);
    auto overlaps_output = [&](Address address, std::size_t size) {
        return address < dst.address + dst.bytes.size() && dst.address < address + size;
    };
    if (overlaps_output(entry, program.size()) || overlaps_output(src.address, src.bytes.size()))
        throw Error{"compute_alias", dispatch.offset, dst.address, dst.bytes.size()};

    std::vector<Word> code(program.size() / sizeof(Word));
    std::memcpy(code.data(), program.data(), program.size());
    const auto decoded = decode_rdna(code);
    for (const auto& op : decoded.instructions()) {
        // RSRC1=0 in this wave64 layout allocates only v0 through v3.
        if (op.reg >= 4 || op.lhs >= 4 || op.rhs >= 4)
            throw Error{"unsupported_compute_layout", op.offset, entry, program.size(), "compute"};
    }

    // The supported indexed operations touch exactly offset zero. Keep the
    // untouched bytes of each record and every inactive record in the result.
    std::vector<Word> packed_in(lanes), packed_out(lanes);
    for (Word i = 0; i < lanes; ++i)
        std::memcpy(&packed_in[i], src.bytes.data() + i * src.stride, sizeof(Word));
    if (int rc = ComputeRenderer{}.run_rdna(code, packed_in, packed_out)) return rc;
    std::vector<uint8_t> result(dst.bytes.begin(), dst.bytes.end());
    for (Word i = 0; i < lanes; ++i)
        std::memcpy(result.data() + i * dst.stride, &packed_out[i], sizeof(Word));
    output.swap(result);
    return 0;
}
