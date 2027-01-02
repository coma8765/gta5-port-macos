#pragma once
#include "pixel_renderer.hpp"
#include "gpu/resource_versions.hpp"
#include "gpu/shader/pair.hpp"
#include "gpu/shader/pixel.hpp"
#include "gpu/shader/vertex.hpp"
#include "gpu/shader/attribute.hpp"
#include "gpu/vertex_views.hpp"

#include <algorithm>
#include <functional>

namespace pixel_replay {
struct Draw {
    ps5::gpu::ImageView texture, target;
    ps5::gpu::RasterState raster;
    ps5::gpu::BufferView vertices;
};

// Borrow the capture through synchronous execution. Keep the reduced events
// (packet offsets and register snapshots) alongside the resolved draw views.
// The views describe ranges only until the corresponding acquire has run.
struct Plan {
    std::vector<ps5::gpu::Snapshot> resources;
    std::vector<ps5::gpu::OrderedEvent> events;
    std::vector<Draw> draws;
    std::span<const ps5::gpu::Word> vertex, fragment;
    std::size_t record_size;
};

// Only the exact generated control words select the built-in triangle.
inline Plan resolve(const ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5::gpu;
    validate_submission(capture);
    if (capture.origin != Origin::generated) throw Error{"generated_only", 8};
    const bool typed = is_attribute(capture.vertex.words);
    std::span<const Word> vertex;
    if (!std::ranges::equal(capture.vertex.words, triangle_vertex)) {
        if (typed) decode_attribute(capture.vertex.words);
        else decode_vertex(capture.vertex.words);
        vertex = capture.vertex.words;
    }

    const auto& code = capture.fragment.words;
    const auto program = decode_pixel(code);
    for (const auto& op : program.math()) {
        // RSRC1=1 in this layout provides v0..v7. Validate even dead writes.
        if (((code[op.offset] >> 17) & 255) >= 8)
            throw Error{"unsupported_pixel_layout", op.offset, capture.fragment.address,
                        code.size() * sizeof(Word), "fragment", code[op.offset]};
    }

    std::vector<Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const Submission input{capture.commands.words, resources};
    constexpr auto control = +[](Word reg) {
        return (reg >= 0x2c08 && reg <= 0x2c17) || // PS program, resources, user data
               (reg >= 0xa10f && reg <= 0xa114) || // viewport
               reg == 0xa080 || reg == 0xa094 || reg == 0xa095 || reg == 0xa1e0 || reg == 0xc242 ||
               reg == 0xa318 || reg == 0xa390 || reg == 0xa3b0 || reg == 0xa3b8 ||
               (reg >= 0xa31b && reg <= 0xa31d);
    };
    constexpr auto pair = +[](Word reg) {
        return control(reg) || (reg >= 0x2c48 && reg <= 0x2c4f);
    };
    // Only the validated typed pair supports the second V# and a vertex
    // base. The raw fetch and the fixed control remain zero-based.
    constexpr auto attributes = +[](Word reg) {
        return pair(reg) || reg == vertex_base_register || (reg >= 0x2c50 && reg <= 0x2c53);
    };
    CommandReducer reducer(vertex.empty() ? control : typed ? attributes : pair);
    // Offline replay validates a recorded flip without presenting the target.
    auto events = !input.words.empty() && input.words.front() == 0xc0001200
        ? reducer.reduce_frame(input, capture.commands.address).events
        : reducer.reduce_ordered(input, capture.commands.address);
    const auto packets = inspect(input);
    auto overlaps = [](Address address, std::size_t size, const ImageView& view) {
        return address < view.address ? view.address - address < size
                                      : address - view.address < view.bytes.size();
    };

    constexpr auto xyuv_size = VertexFetch::words * sizeof(Word);
    const auto record_size = typed ? AttributeProgram::record_bytes : xyuv_size;
    std::vector<Draw> draws;
    for (const auto& event : events) {
        const auto* draw = std::get_if<CommandEvent>(&event);
        if (!draw) continue;
        if (draw->kind != CommandKind::draw) throw Error{"workload_order", draw->offset};
        const Word first = draw->first_vertex();
        if ((vertex.empty() && draw->count != 3) ||
            (typed && !typed_vertex_range(draw->count, first)) ||
            (!typed && (first || (draw->count != 3 && draw->count != 6))))
            throw Error{"unsupported_draw", draw->offset};
        if (draws.size() == 64) throw Error{"draw_limit", draw->offset};

        const Address lo = draw->require(0x2c08), hi = draw->require(0x2c09);
        const Address entry = (lo << 8) | (hi << 40);
        if (hi > 255 || entry != capture.fragment.address ||
            code.size() * sizeof(Word) > (Address{1} << 48) - entry)
            throw Error{"invalid_pixel_entry", draw->offset, entry};
        if (draw->require(0x2c0a) != 1 || draw->require(0x2c0b) != 24)
            throw Error{"unsupported_pixel_layout", draw->offset};
        std::array<Word, 8> image;
        std::array<Word, 4> sampler;
        for (Word i = 0; i < image.size(); ++i) image[i] = draw->require(0x2c0c + i);
        for (Word i = 0; i < sampler.size(); ++i) sampler[i] = draw->require(0x2c14 + i);
        const auto texture = resolve_image(image, sampler, resources);
        const auto target = resolve_target(*draw, resources);
        if (overlaps(texture.address, texture.bytes.size(), target))
            throw Error{"texture_target_alias", draw->offset, target.address, target.bytes.size()};
        BufferView vertices{};
        if (!vertex.empty()) {
            const Address vs_lo = draw->require(0x2c48), vs_hi = draw->require(0x2c49);
            const Address vs_entry = (vs_lo << 8) | (vs_hi << 40);
            if (vs_hi > 255 || vs_entry != capture.vertex.address ||
                vertex.size_bytes() > (Address{1} << 48) - vs_entry)
                throw Error{"invalid_vertex_entry", draw->offset, vs_entry};
            const Word rsrc1 = draw->require(0x2c4a), rsrc2 = draw->require(0x2c4b);
            const bool layout = typed ? AttributeProgram::valid_layout(rsrc1, rsrc2)
                                      : rsrc1 == 1 && rsrc2 == 8;
            if (!layout) throw Error{"unsupported_vertex_layout", draw->offset};
            std::array<Word, 8> words;
            auto descriptors = std::span(words).first(typed ? 8 : 4);
            for (Word i = 0; i < descriptors.size(); ++i)
                descriptors[i] = draw->require(0x2c4c + i);
            // Resolve the active subrange once. Alias checks and versioned
            // reads must use the same shifted base as the Metal upload.
            vertices = typed ? resolve_vertex_attributes(descriptors, resources, draw->count, first)
                             : resolve_buffer(descriptors, resources, draw->count);
            if (vertices.stride < record_size)
                throw Error{"unsupported_vertex_stride", draw->offset, vertices.address, vertices.stride};
            // Match the indexed fetches below. Padding and inactive records
            // do not participate in the draw's read dependencies.
            for (Word i = 0; i < draw->count; ++i)
                if (overlaps(vertices.address + i * vertices.stride, record_size, target))
                    throw Error{"vertex_target_alias", draw->offset, target.address, target.bytes.size()};
        }
        // Indirect register pairs were expanded from the pre-execution bytes.
        // Even an acquire cannot make those pre-decoded pairs authoritative.
        for (const auto& p : packets) {
            if (p.offset <= draw->offset || p.pairs.empty()) continue;
            const auto size = p.pairs.size() * sizeof(Word);
            if (overlaps(p.address, size, target))
                throw Error{"table_dependency", p.offset, p.address, size};
        }
        draws.push_back({texture, target, resolve_raster(*draw, target.width, target.height), vertices});
    }
    if (draws.empty()) throw Error{"workload_order", input.words.size()};

    return {std::move(resources), std::move(events), std::move(draws), vertex, code, record_size};
}
}

inline int replay_pixel(const ps5::gpu::SubmissionCapture& capture, std::vector<uint8_t>& output,
                        ps5::gpu::ImageView* final_layout = nullptr,
                        std::function<void(ps5::gpu::Address, std::vector<uint8_t>)> publish = {}) {
    using namespace ps5::gpu;
    const auto [resources, events, draws, vertex, code, record_size] = pixel_replay::resolve(capture);
    constexpr auto packed_limit = std::max(6 * VertexFetch::words * sizeof(Word),
                                           streamed_vertices * AttributeProgram::record_bytes);
    ResourceVersions versions(resources);
    PixelRenderer renderer;
    std::size_t index = 0;
    for (const auto& event : events) {
        if (const auto* sync = std::get_if<SyncEvent>(&event)) {
            versions.apply(*sync);
            continue;
        }
        auto [texture, target, raster, vertices] = draws[index++];
        // The typed loads read adjacent 16-byte and 4-byte fields. Read
        // those bytes together, excluding the twelve trailing padding bytes.
        // Resolve their current writer after all preceding acquire operations.
        std::array<uint8_t, packed_limit> packed;
        std::span<const uint8_t> records;
        if (!vertex.empty()) {
            for (Word i = 0; i < raster.vertex_count; ++i) {
                const auto record = versions.read(vertices.address + i * vertices.stride, record_size);
                std::ranges::copy(record.bytes(), packed.begin() + i * record_size);
            }
            records = std::span(packed).first(raster.vertex_count * record_size);
        }
        const auto sampled = versions.read(texture.address, texture.bytes.size());
        const auto loaded = versions.read(target.address, target.bytes.size());
        texture.bytes = sampled.bytes();
        target.bytes = loaded.bytes();
        auto token = versions.begin_write(target.address, target.bytes.size());
        std::vector<uint8_t> pixels;
        if (int rc = renderer.draw(code, texture, target, raster, pixels, vertex, records)) return rc;
        versions.complete(token, pixels);
        if (publish) publish(target.address, std::move(pixels));
    }
    versions.finish();
    const auto& target = draws.back().target;
    const auto final = versions.readback(target.address, target.bytes.size());
    const auto bytes = final.bytes();
    std::vector<uint8_t> result(bytes.begin(), bytes.end());
    if (final_layout) *final_layout = {target.address, target.width, target.height, target.row_bytes, {}};
    output.swap(result);
    return 0;
}
