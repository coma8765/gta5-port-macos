#pragma once

#include "checkpoint/archive.hpp"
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
    size_t code_bytes{};
};

// This only decodes the immutable register stream. The caller verifies
// registration, synchronization, image layouts and all live memory ranges.
inline ScopedCopyShader decode_scoped_copy(const gpu::SubmissionCapture& capture, size_t dispatch_offset) {
    auto require = [](bool valid) {
        if (!valid) throw std::runtime_error("invalid_scoped_copy_state");
    };
    const std::span<const uint32_t> words = capture.commands.words;
    require(dispatch_offset < words.size());
    std::vector<size_t> offsets;
    for (size_t at = 0; at < words.size();) {
        const auto header = words[at];
        const size_t n = 2 + ((header >> 16) & 0x3fff);
        require(header >> 30 == 3 && n <= words.size() - at);
        if (header == 0xc0031500) {
            require(offsets.size() < gpu::max_submission_resources);
            offsets.push_back(at);
        } else if ((header & 0xffff) != 0x7600 && header != 0xc0036300) {
            // Only synchronization packets may intervene between SH writes.
            switch (header) {
            case 0xc0004600: case 0xc0081000: case 0xc0055000: case 0xc0064900:
            case 0xc0027904: case 0xc0053c00: case 0xc0017904: case 0xc0065800: break;
            default: require(false);
            }
        }
        at += n;
    }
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
    }, true);
    const auto& state = states[index];
    const auto& pair = programs[index];
    require(state.threads == std::array<uint32_t,3>{8,8,1} && state.resource2 == 0xb9c &&
            state.present[12] && state.present[13] && pair[3] <= 255);
    ScopedCopyShader result;
    result.entry = (uint64_t(pair[3]) << 40) | (uint64_t(pair[1]) << 8);
    const auto code = std::ranges::find(capture.resources, result.entry, &gpu::Resource::address);
    require(result.entry && code != capture.resources.end());
    result.code_bytes = code->bytes.size();
    require(result.code_bytes == 384 || result.code_bytes == 336);
    checkpoint::Hash hash;
    hash.add(code->bytes.data(), result.code_bytes);
    std::string key;
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : hash.finish()) {
        key += hex[byte >> 4];
        key += hex[byte & 15];
    }
    // GFX1010 IMAGE_LOAD 2D, followed by IMAGE_STORE 2D_ARRAY or 2D.
    result.array = result.code_bytes == 384;
    if (key != (result.array ? "589f5fe3b7d8ea84098d460280118247d68041b14d3462d08e783cb5b31693f7"
                            : "86911c73412351b0fa064b919161f40e85035f5956dce3d95780ea5a4388b60e"))
        throw std::runtime_error("unsupported_scoped_copy_shader");

    std::copy_n(words.begin() + dispatch_offset + 1, 3, result.grid.begin());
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
}
