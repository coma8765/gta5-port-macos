#pragma once

#include "../gpu/indexed_shader.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_shader_key.hpp"

namespace ps5::runtime::live_profile {
// Existing Metal translations are cached per stage. The vertex artifacts
// all expose the same affine position, linear tint and UV interface.
// A cache miss goes through the ISA decoder, independent of resource sizes.
class IndexedShaderLibrary {
    gpu::ShaderPreparation<gpu::IndexedProgram> programs;
    std::map<std::string, std::optional<uint32_t>> vertices{
        {"1194ac4628cfb90977b25179546658540ec592e1b89554cffac822ba046f7122", std::nullopt},
        {"2d2e86d5a74aa23de56dfd91645953a6adc4580d1920d26c685eab7087368f5f", std::nullopt},
        {"a2d58865e2f8a12374b6a0b476f8736cb0fa6b079aab35220d87a6c0e9c13a21", std::nullopt},
        {"4c3cd5d2945d5676c637d0f2b7767b6272e991e414adbdd68c9ed2a788b53989", std::nullopt}};
    std::map<std::string, gpu::IndexedVariant> fragments{
        {"643cd3c278a60fa0a1c69d13eb6f2bb0ebc6297a936003c140812f53bfb91146", gpu::IndexedVariant::modulation},
        {"5a499d3bf0ca63b9bc31d89ae80df45ff3261227893cb0c1476ef1611477a480", gpu::IndexedVariant::coverage},
        {"9ebff5902ca95e76c8ca3c149df0bde91ad2267dd8612ae06da55a3082505770", gpu::IndexedVariant::tint},
        {"40698a119573b07aba8ab0a1febe13bff7dcadc8dcc622adc062cd54bbd416b6", gpu::IndexedVariant::gradient}};

    // Distinct registrations may share code. Retain only the decoded
    // result, never pointers, guest addresses or live descriptor contents.
    static auto stage(auto& entries, const gpu::ShaderAllocation& allocation, const char* name, auto decode) {
        const auto code = allocation.instructions();
        auto key = scoped_shader_key(code);
        auto it = entries.find(key);
        if (it == entries.end()) {
            const auto result = decode(gpu::indexed_words(code, name));
            it = entries.emplace(std::move(key), result).first;
        }
        return it->second;
    }

public:
    gpu::ScopedIndexedDraw prepare(const ScopedIndexedDraw& draw, auto&& resolve) {
        const auto program = programs.prepare(draw.programs, resolve, [&](const auto& vs, const auto& ps) {
            const auto stream = stage(vertices, vs, "vertex", gpu::decode_indexed_vertex);
            const auto variant = stage(fragments, ps, "fragment", gpu::decode_indexed_fragment);
            return gpu::IndexedProgram{variant, stream};
        });
        if (program.stream && *program.stream != draw.stream_id)
            throw std::runtime_error("mismatched_indexed_vertex_stream");
        gpu::ScopedIndexedDraw input{draw.indices, draw.vertices, draw.vertex_uniform, draw.fragment_uniform,
                                    draw.texture, draw.coverage, program.variant, program.stream.has_value()};
        gpu::validate_indexed_bindings(input);
        return input;
    }
};
}
