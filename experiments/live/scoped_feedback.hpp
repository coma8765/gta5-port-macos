#pragma once
#include "scoped_copy_shader.hpp"
#include "scoped_feedback_vertex.hpp"
#include "scoped_feedback_fragment.hpp"
#include "scoped_constant_pixel.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_linear_copy.hpp"
#include "scoped_offscreen_quad.hpp"
#include "scoped_write_set.hpp"

namespace ps5::runtime::live_profile {
struct FeedbackCopy {
    uint64_t target;
    gpu::TiledSurface sampled;
};

// One ordered dependency: an offscreen fragment pass reads the old tiled
// texture and writes a linear attachment. The copy shader reads the new
// attachment and updates the sampled texture before any display draw.
inline FeedbackCopy stage_scoped_feedback_draw(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, const gpu::SubmissionCapture& capture,
        const OffscreenBindings& pass, ScopedWriteSet& journal, auto&& owned,
        IndexedDispatchAudit* audit = nullptr) {
    auto authenticate = [&](services::Shader::ProgramPair pair) {
        std::vector<uint8_t> verified;
        const auto program = shaders.verified_program(engine.memory(), pair, owned, nullptr, &verified);
        if (pair[3] > 255 || !program) throw std::runtime_error("invalid_feedback_program");
        const auto& record = program->record;
        const auto header = std::ranges::find(capture.resources, record.header, &gpu::Resource::address);
        if (header == capture.resources.end() || header->bytes != verified)
            throw std::runtime_error("changed_feedback_shader_header");
        const auto entry = (uint64_t(pair[3]) << 40) | (uint64_t(pair[1]) << 8);
        const auto stage = gpu::shader_allocation(capture, *header, record.code, program->sizes.code,
                                                   entry, pass.draw, "invalid_feedback_program");
        std::vector<uint8_t> current(program->sizes.code);
        if (engine.memory().read(record.code, current) != cpu::CopyResult::ok || current != stage.code.bytes)
            throw std::runtime_error("changed_feedback_shader_code");
        return stage;
    };
    auto sh = [&](uint32_t reg) { return indexed_detail::get(pass.sh, reg); };
    const auto vertex = authenticate({0xc8,sh(0xc8),0xc9,sh(0xc9)});
    validate_feedback_vertex(vertex.instructions());
    const auto fragment = authenticate({8,sh(8),9,sh(9)});
    const auto order = decode_feedback_fragment(fragment.instructions());
    if (feedback_float_mode(fragment.header) != sh(0xa))
        throw std::runtime_error("invalid_feedback_float_mode");
    const auto copy = verified_scoped_copy(engine, shaders, capture, pass.dispatch, owned);
    if (copy.array) throw std::runtime_error("unsupported_feedback_copy");

    auto read = [&](uint64_t address, size_t size, bool immutable = true) {
        gpu::check_resource_range(address, size);
        if (!address || size > (4u << 20) || !mappings.owns_virtual(address, size) ||
            !engine.gpu_readable(address, size))
            throw std::runtime_error("unowned_feedback_input");
        if (immutable) journal.protect_draw_input(address, size);
        std::vector<uint8_t> bytes(size);
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_feedback_input");
        return bytes;
    };
    auto words = [&]<size_t N>(uint64_t address, std::array<uint32_t,N>& out) {
        const auto data = read(address, sizeof(out));
        std::memcpy(out.data(), data.data(), sizeof(out));
    };
    std::array<uint32_t,30> pixel;
    for (uint32_t i = 0; i < pixel.size(); ++i) pixel[i] = sh(12+i);
    std::array<uint32_t,12> table;
    words(pixel[28] | (uint64_t(pixel[29]) << 32), table);
    const auto [surface, masks, addends] = validate_constant_descriptors(pixel, table);
    const auto target = validate_offscreen_quad(pass.cx, pass.sh, pass.uc, pass.index, read,
                                                 surface.width, surface.height);
    const auto base = surface.address;
    std::array<float,2> values;
    const auto scalars = read(addends, sizeof(values));
    std::memcpy(values.data(), scalars.data(), sizeof(values));

    std::array<uint32_t,12> constants;
    std::array<uint32_t,8> destination;
    words(copy.constants, constants);
    words(copy.destination, destination);
    validate_linear_copy(copy.user, constants, destination, copy.grid, target, base,
                         surface.width, surface.height);

    // The sampled base is the only read-then-write range. Its original
    // bytes remain in the journal through commit and rollback.
    const auto& first = masks[order[0]];
    const auto& second = masks[order[1]];
    const auto linear = feedback_pixels({surface, read(base, surface.size, false),
        {read(first.address, first.bytes), first.extent},
        {read(second.address, second.bytes), second.extent}, values, sh(0xa)}, audit);
    journal.stage_dense_image(target, linear);
    return {target, surface};
}

inline void stage_scoped_feedback_copy(ScopedWriteSet& journal, const FeedbackCopy& copy) {
    validate_feedback_image(copy.sampled, copy.sampled.size);
    std::vector<uint8_t> linear(copy.sampled.size);
    journal.read_ordered_image(copy.target, linear);
    journal.stage_dense_image(copy.sampled.address, feedback_tile(copy.sampled, linear));
}
}
