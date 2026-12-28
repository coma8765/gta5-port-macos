#pragma once

#include "scoped_copy_program.hpp"
#include "scoped_copy_extent.hpp"
#include "scoped_copy_layout.hpp"
#include "gpu/scalar_views.hpp"
#include "scoped_indexed_compute.hpp"

namespace ps5::runtime::live_profile {
struct ScopedCopyShader {
    std::array<uint32_t,8> source{};
    std::array<uint32_t,14> user{};
    uint64_t constants{}, destination{};
    bool array{};
    std::array<uint32_t,3> grid{};
    uint64_t entry{};
    size_t code_bytes{}, dispatch_offset{};
};

inline uint32_t validate_image_copy_dispatch(const ScopedCopyShader& shader,
        const std::array<uint32_t,12>& c, const std::array<uint32_t,8>& destination) {
    const auto src = scoped_copy_shape(shader.source);
    const auto dst = scoped_copy_shape(destination);
    if (shader.source[3] >> 28 != 9 || (destination[3] >> 28) != (shader.array ? 13u : 9u) ||
        src.format != dst.format)
        throw std::runtime_error("invalid_scoped_copy_extent");
    return validate_copy_extent(c, shader.grid, src.width, src.height,
                                dst.width, dst.height, dst.layers, shader.array);
}

// Both standalone and mixed dispatches prove the entire registered
// allocation against the same paused resource snapshot.
inline ScopedCopyShader bind_scoped_copy(const gpu::SubmissionCapture& capture,
        const ScopedDispatchState& state, services::Shader::ProgramPair pair, auto&& verify) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("invalid_scoped_copy_state");
    };
    require(state.threads == copy_local_threads && state.resource2 == copy_resource2 &&
            state.present[12] && state.present[13] && pair[3] <= 255);
    ScopedCopyShader result;
    result.dispatch_offset = state.offset;
    result.entry = (uint64_t(pair[3]) << 40) | (uint64_t(pair[1]) << 8);
    const auto code = std::ranges::find(capture.resources, result.entry, &gpu::Resource::address);
    require(result.entry && code != capture.resources.end());
    result.code_bytes = code->bytes.size();
    const auto program = verify(pair);
    if (!program || program->record.code != result.entry || program->sizes.code != result.code_bytes)
        throw std::runtime_error("unverified_scoped_copy_shader");
    // Wave64 allocates vector registers in units of four.
    const auto vgprs = 4 * (1 + (state.resource1 & 63));
    result.array = scoped_copy_is_array(code->bytes, vgprs);

    const auto& words = capture.commands.words;
    require(state.offset < words.size() && words.size() - state.offset >= 5 &&
            words[state.offset] == 0xc0031500);
    std::copy_n(words.begin() + state.offset + 1, 3, result.grid.begin());
    std::copy_n(state.user.begin(), 8, result.source.begin());
    std::copy_n(state.user.begin(), result.user.size(), result.user.begin());
    // S_BUFFER_LOAD_DWORDX8 at 0 and DWORDX4 at 32 span all 48 bytes,
    // including the final unused lane. S_LOAD_DWORDX8 reads the output T#.
    const gpu::Float4Buffer constants(std::span(state.user).subspan(8,4), 3);
    result.constants = constants.address();
    result.destination = state.user[12] | (uint64_t(state.user[13]) << 32);
    require(result.destination && !(result.destination & 3));
    gpu::check_resource_range(result.destination, 32);
    return result;
}

// Both callers prove the enclosing packet order and synchronization. The
// standalone planner restricts indirect tables to the compute register bank.
inline ScopedCopyShader decode_scoped_copy(const gpu::SubmissionCapture& capture,
        std::span<const size_t> offsets, size_t dispatch_offset, bool standalone, auto&& verify) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("invalid_scoped_copy_state");
    };
    const auto target = std::ranges::find(offsets, dispatch_offset);
    require(target != offsets.end());
    const auto index = size_t(target - offsets.begin());

    // Reuse the indexed register folder for checked inline and indirect
    // writes, adjacent LO/HI pairs and zero group origin. Copy programs
    // require the entire allocation rather than a short instruction prefix.
    std::vector<services::Shader::ProgramPair> programs;
    const auto states = capture_indexed_compute(capture, offsets, [&](auto pair) {
        programs.push_back(pair);
        return std::array<uint32_t, scoped_extra_words>{};
    }, standalone);
    const auto& state = states[index];
    const auto& pair = programs[index];
    return bind_scoped_copy(capture, state, pair, verify);
}

// A feedback pass has a single interleaved dispatch. Standalone submissions
// supply their complete list so the register folder can track inherited state.
inline ScopedCopyShader verified_scoped_copy(cpu::Engine& engine, const services::ScopedShader& shaders,
        const gpu::SubmissionCapture& capture, size_t offset, auto&& owned,
        std::span<const size_t> standalone = {}) {
    const std::array single{offset};
    return decode_scoped_copy(capture, standalone.empty() ? std::span<const size_t>(single) : standalone,
        offset, !standalone.empty(), [&](auto pair) {
            return shaders.verified_program(engine.memory(), pair, owned);
        });
}
}
