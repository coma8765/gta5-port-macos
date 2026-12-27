#pragma once

#include "../gpu/indexed_shader.hpp"
#include "scoped_indexed_draw.hpp"
#include "scoped_shader_key.hpp"

namespace ps5::runtime::live_profile {
class IndexedShaderLibrary {
    gpu::ShaderPreparation<gpu::IndexedProgram> programs;
    std::map<std::string, gpu::IndexedVertex> vertices;
    std::map<std::string, gpu::IndexedVariant> fragments;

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
            const auto vertex = stage(vertices, vs, "vertex", gpu::decode_indexed_fetch);
            const auto variant = stage(fragments, ps, "fragment", gpu::decode_indexed_fragment);
            return gpu::IndexedProgram{variant, vertex};
        });
        if (!program.vertex.accepts_stream(draw.stream_id))
            throw std::runtime_error("mismatched_indexed_vertex_stream");
        gpu::ScopedIndexedDraw input{draw.indices, draw.vertices, draw.vertex_uniform, draw.fragment_uniform,
                                    draw.texture, draw.coverage, program.variant, program.vertex.clip_space};
        gpu::validate_indexed_bindings(input);
        return input;
    }
};
}
