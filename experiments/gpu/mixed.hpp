#pragma once
#include "compute.hpp"
#include "gpu/submission.hpp"
#include "readback.hpp"

#include <bit>
#include <cstring>

// Generated PS5S ABI only. A single dispatch writes the four texels consumed
// by the following draw. Every view must occupy one complete capture range.
struct MixedDraw {
    std::array<ps5::gpu::Word, 3> code;
    std::array<ps5::gpu::Word, 4> source;
    ps5::gpu::Triangle triangle;
    ps5::gpu::ShaderPair pair;
};

inline MixedDraw decode_mixed(const ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5::gpu;
    static_assert(std::endian::native == std::endian::little);
    validate_submission(capture);
    if (capture.origin != Origin::generated) throw Error{"generated_only", 8};

    std::vector<Snapshot> snapshots;
    for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
    const Submission input{capture.commands.words, snapshots};
    constexpr Word sh = 0x2c00;
    CommandReducer reducer([](Word reg) {
        return (reg >= sh && reg <= sh + 4) || (reg >= sh + 8 && reg <= sh + 19);
    });
    const auto events = reducer.reduce(input);
    if (events.size() != 2 || events[0].kind != CommandKind::dispatch ||
        events[1].kind != CommandKind::draw || events[1].offset + 3 != input.words.size())
        throw Error{"workload_order", events.size() > 2 ? events[2].offset : input.words.size()};
    const auto& dispatch = events[0];
    if (dispatch.thread_dimensions) throw Error{"unsupported_dispatch", dispatch.offset};
    const auto& draw = events[1];
    if (dispatch.count != 4) throw Error{"dispatch_size", dispatch.offset};

    auto pointer = [](const CommandEvent& event, Word slot) {
        const Address low = event.require(sh + slot);
        const Address address = low | (Address(event.require(sh + slot + 1)) << 32);
        if (!address || address % 4) throw Error{"invalid_binding", event.offset, address};
        return address;
    };
    auto resource = [&](Address address, std::size_t size, std::size_t offset) {
        for (const auto& r : snapshots) {
            if (r.address != address) continue;
            if (r.data.size() != size) throw Error{"resource_size", offset, address, size};
            return r.data;
        }
        throw Error{"missing_range", offset, address, size};
    };

    // SH 14/16/18 bind the compute program, input and output. PS5S stores
    // resources as bytes, so decode into aligned words before Metal upload.
    std::array<Word, 3> code;
    std::array<Word, 4> source;
    const auto program = pointer(dispatch, 14);
    const auto src = pointer(dispatch, 16);
    const auto dst = pointer(dispatch, 18);
    if (src == dst) throw Error{"compute_alias", dispatch.offset, dst};
    std::memcpy(code.data(), resource(program, sizeof code, dispatch.offset).data(), sizeof code);
    std::memcpy(source.data(), resource(src, sizeof source, dispatch.offset).data(), sizeof source);
    resource(dst, sizeof source, dispatch.offset);

    // Reduction used pre-dispatch snapshots. Never consume a register table
    // whose bytes depend on the result of GPU work that has yet to execute.
    for (const auto& packet : inspect(input)) {
        if (packet.offset <= dispatch.offset || packet.pairs.empty()) continue;
        const auto start = packet.address;
        const auto bytes = packet.pairs.size() * sizeof(Word);
        if (start <= dst ? dst - start < bytes : start - dst < sizeof source)
            throw Error{"table_dependency", packet.offset, start, bytes};
    }

    // SH 0..4 retain the generated triangle layout. SH 8/10/12 bind
    // vertex, fragment and the full 32x32 RGBA8 attachment, respectively.
    const auto clear_color = draw.require(sh);
    const auto blend = draw.require(sh + 1);
    if (blend > 1 || draw.require(sh + 4) != 1) throw Error{"unsupported_state", draw.offset};
    if (pointer(draw, 2) != dst) throw Error{"texture_dependency", draw.offset};
    if (pointer(draw, 8) != capture.vertex.address || pointer(draw, 10) != capture.fragment.address)
        throw Error{"shader_binding", draw.offset};
    resource(pointer(draw, 12), sizeof(Readback), draw.offset);
    const auto pair = translate_pair(capture.vertex.words, capture.fragment.words);

    Triangle triangle{};
    triangle.clear_rgba = clear_color;
    triangle.source_over = blend != 0;
    triangle.count = draw.count;
    triangle.texture_address = dst;
    triangle.fence = capture.sequence;
    return {code, source, triangle, pair};
}

// Single host producer/consumer. At most two submissions are retained.
// finish waits for the oldest submission and publishes only on success.
// Session teardown drains pending GPU work without publishing its pixels.
class MixedRenderer {
    struct Resources;
    std::unique_ptr<Resources> resources;
public:
    MixedRenderer();
    ~MixedRenderer();
    int submit(const ps5::gpu::SubmissionCapture& capture);
    bool ready() const;
    int finish(Readback& output, double* gpu_ms = nullptr);
    unsigned compilations() const;
    unsigned pipelines() const;
};

inline int render_mixed(const ps5::gpu::SubmissionCapture& capture, Readback& frame) {
    MixedRenderer renderer;
    if (int rc = renderer.submit(capture)) return rc;
    return renderer.finish(frame);
}
