#pragma once

#include "gpu/submission.hpp"
#include "gpu/indexed_literal_sampler.hpp"

#include <map>

namespace ps5::gpu {

enum class CompiledStage : Word { vertex = 0, fragment = 4 };

enum class CompiledBindingKind : Word {
    uniform_buffer, storage_buffer, uniform_texel_buffer, storage_texel_buffer,
    sampled_image, storage_image, sampler
};

enum class CompiledBindingRole : Word {
    guest_buffers, guest_images, guest_samplers, gds, bda_page_table, fault_buffer,
    flattened_srt, shader_data, image_table, sampler_table, image_table_map, image_storage_table
};

struct CompiledBinding {
    Word descriptor_set, binding;
    CompiledBindingKind kind;
    CompiledBindingRole role;
    Word count;
    bool read_only;
    std::vector<Word> guest_descriptor, buffer_extent, buffer_read_bound;
    std::vector<bool> buffer_written, buffer_atomic;
    std::vector<uint64_t> image_samplers;
    std::optional<Word> image_shape;
};

struct CompiledSpecialization {
    Word id;
    Word value;
};

struct CompiledVertexAttribute {
    Word location, components, fetch_index, format_components;
    std::vector<Word> guest_descriptor;
};

struct CompiledModule {
    CompiledStage stage;
    Address guest_entry;
    Word runtime_abi, physical_address_abi;
    std::vector<Word> spirv;
    std::vector<CompiledBinding> bindings;
    std::vector<CompiledSpecialization> specialization;
    std::vector<CompiledVertexAttribute> vertex_attributes;
    Word push_offset;
    std::vector<uint8_t> push_constants;
    bool physical_addresses;
    Word runtime_image_count, memory_offset_dword, shader_data_dwords;
    std::vector<Word> shader_data_user_words;
    std::optional<IndexedSamplerSites> indexed_sampler_sites{};
};

struct CompiledDraw {
    Word queue, sequence, packet_word_offset, first_vertex, vertex_count;
    CompiledModule vertex, fragment;
};

inline constexpr std::size_t max_compiled_draw_bytes = 4 * 1024 * 1024;

struct BoundCompiledDraw { CommandEvent draw; Word reset_state; };

// Borrows one immutable submission. Each distinct stage binding is checked
// against the complete capture once, and packet identity on every draw.
class CompiledDrawBindings {
    const SubmissionCapture& capture;
    const bool prefilter;
    std::map<std::pair<Word, Word>, Address> vertex, fragment;

    Address entry(const CommandEvent&, bool is_vertex);

public:
    explicit CompiledDrawBindings(const SubmissionCapture&, bool prefilter = false);
    void validate(const CompiledDraw&, const CommandEvent&);
};

void validate_compiled_draw(const CompiledDraw&, const SubmissionCapture&, const CommandEvent&);
BoundCompiledDraw bind_compiled_draw(const CompiledDraw&, const SubmissionCapture&);
}
