#pragma once
#include "gpu/shader/fragment_resource.hpp"

#include <charconv>
#include <fstream>
#include <string_view>

// Both probes select only a fragment from the draw. The vertex stage,
// texture and expected attachment remain controlled by each Metal test.
struct ProbeInput {
    const char* output = nullptr;
    bool submission = false;
    std::size_t draw_index{};
    ps5::gpu::WordBuffer selected;

    const char* read(int argc, char** argv, auto resolve) {
        submission = argc >= 2 && std::string_view(argv[1]) == "--submission";
        if (submission ? (argc < 4 || argc > 5) : argc > 3)
            return "expected [fragment.bin [out.rgba]] or "
                   "--submission capture.ps5s DRAW_INDEX [out.rgba] (zero-based)";
        if (argc == (submission ? 5 : 3)) output = argv[argc - 1];
        if (!submission) return nullptr;

        const std::string_view token(argv[3]);
        const auto end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, draw_index);
        if (parsed.ec != std::errc{} || parsed.ptr != end || (token.size() > 1 && token[0] == '0'))
            return "invalid draw index";

        std::ifstream file(argv[2], std::ios::binary);
        if (!file) return "submission unavailable";
        std::vector<uint8_t> bytes(ps5::gpu::max_submission_bytes + 1);
        file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (file.bad() || !file.eof()) return "submission read failed or oversize";
        bytes.resize(file.gcount());
        selected = resolve(ps5::gpu::decode_submission(bytes), draw_index);
        return nullptr;
    }
};

// Reject other valid bindings and routes even if some probe pixels coincide.
inline const char* check_probe_interface(const ps5::gpu::InterpolationProgram& program) {
    if (program.resource_sgpr() != 0 || program.sampler_sgpr() != 8 || program.m0_sgpr() != 12)
        return "unsupported fragment bindings";
    const auto uv = program.uv();
    for (std::size_t i = 0; i < uv.size(); ++i)
        if (uv[i].attribute != 1 || uv[i].channel != i) return "unexpected UV routing";
    const auto rgba = program.rgba();
    for (std::size_t i = 0; i < rgba.size(); ++i)
        if (rgba[i].sampled != i || rgba[i].input.attribute != 0 || rgba[i].input.channel != i)
            return "unexpected RGBA routing";
    return nullptr;
}
