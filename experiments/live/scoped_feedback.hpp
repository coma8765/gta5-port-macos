#pragma once
#include "scoped_shader_key.hpp"
#include "scoped_constant_pixel.hpp"
#include "scoped_indexed_compute.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_linear_copy.hpp"
#include "scoped_offscreen_quad.hpp"
#include "scoped_write_set.hpp"

namespace ps5::runtime::live_profile {
// One ordered dependency: an offscreen fragment pass reads the old tiled
// texture and writes a linear attachment. The copy shader reads the new
// attachment and updates the sampled texture before any display draw.
inline void stage_scoped_feedback(cpu::Engine& engine, const services::ScopedMap& mappings,
        const services::ScopedShader& shaders, const gpu::SubmissionCapture& capture,
        const OffscreenBindings& pass, ScopedWriteSet& journal, auto&& owned) {
    auto authenticate = [&](services::Shader::ProgramPair pair, size_t length, std::string_view digest) {
        const auto program = shaders.verified_program(engine.memory(), pair, owned);
        const auto entry = (uint64_t(pair[3]) << 40) | (uint64_t(pair[1]) << 8);
        const auto it = std::ranges::find(capture.resources, entry, &gpu::Resource::address);
        if (pair[3] > 255 || !program || program->record.code != entry || program->sizes.code != length ||
            it == capture.resources.end() || it->bytes.size() != length)
            throw std::runtime_error("invalid_feedback_program");
        const auto key = scoped_shader_key(it->bytes);
        if (key != digest) throw std::runtime_error("unsupported_feedback_shader");
        return *program;
    };
    auto sh = [&](uint32_t reg) { return indexed_detail::get(pass.sh, reg); };
    authenticate({0xc8,sh(0xc8),0xc9,sh(0xc9)}, 704,
        "31627e2f06841aaa1690c5d0d0f2121a7a15cef5c3227f34d799140c31e31c86");
    const auto fragment = authenticate({8,sh(8),9,sh(9)}, 448, constant_pixel_hash);
    const auto header = std::ranges::find(capture.resources,fragment.record.header,&gpu::Resource::address);
    if (header == capture.resources.end() || header->bytes.size() != fragment.sizes.header ||
        feedback_float_mode(*header) != sh(0xa))
        throw std::runtime_error("invalid_feedback_float_mode");
    const std::array launches{pass.dispatch};
    const auto compute = capture_indexed_compute(capture, launches, [&](auto pair) {
        authenticate(pair, 336, scoped_copy_2d_key);
        return std::array<uint32_t,scoped_extra_words>{};
    });
    const auto& state = compute.front();
    if (state.threads != std::array<uint32_t,3>{8,8,1} || state.resource2 != 0xb9c ||
        !state.present[12] || !state.present[13])
        throw std::runtime_error("invalid_feedback_grid");

    auto read = [&](uint64_t address, size_t size, bool immutable = true) {
        gpu::check_resource_range(address, size);
        if (!address || size > 65536 || !mappings.owns_virtual(address, size) ||
            !engine.gpu_readable(address, size))
            throw std::runtime_error("unowned_feedback_input");
        if (immutable) journal.protect_image(address, size);
        std::vector<uint8_t> bytes(size);
        if (engine.memory().read(address, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_feedback_input");
        return bytes;
    };
    auto words = [&]<size_t N>(uint64_t address, std::array<uint32_t,N>& out) {
        const auto data = read(address, sizeof(out));
        std::memcpy(out.data(), data.data(), sizeof(out));
    };
    const auto target = validate_offscreen_quad(pass.cx, pass.sh, pass.uc, pass.index, read);
    std::array<uint32_t,30> pixel;
    for (uint32_t i = 0; i < pixel.size(); ++i) pixel[i] = sh(12+i);
    std::array<uint32_t,12> table;
    words(pixel[28] | (uint64_t(pixel[29]) << 32), table);
    validate_constant_descriptors(pixel, table);
    const auto base = (uint64_t(pixel[0]) << 8) | (uint64_t(pixel[1] & 255) << 40);
    const auto cb = gpu::Float4Buffer(std::span(table).last<4>(), 1);
    std::array<float,2> values;
    const auto scalars = read(cb.address(), sizeof(values));
    std::memcpy(values.data(), scalars.data(), sizeof(values));

    const std::span<const uint32_t> user = std::span(state.user).first(14);
    std::array<uint32_t,12> constants;
    std::array<uint32_t,8> destination;
    words(gpu::Float4Buffer(user.subspan<8,4>(), 3).address(), constants);
    words(user[12] | (uint64_t(user[13]) << 32), destination);
    validate_linear_copy(user, constants, destination,
        std::span(capture.commands.words).subspan(pass.dispatch + 1, 3), target, base);

    // The sampled base is the only read-then-write range. Its original
    // bytes remain in the journal through commit and rollback.
    const auto surface = gpu::tiled_image_geometry(std::span(pixel).first<8>(), gpu::TiledFormatPolicy::compiled);
    const auto images = feedback_pixels(surface, read(base, 65536, false),
        read(uint64_t(pixel[8]) << 8, 4), read(uint64_t(pixel[16]) << 8, 4), values, sh(0xa));
    journal.stage_dense_image(target, images.linear);
    journal.stage_dense_image(base, images.tiled);
}
}
