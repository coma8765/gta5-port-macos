#pragma once
#include "Recompiler.hpp"
#include "Optimization/RequestMemoryView.hpp"
#include "BdaAbi.hpp"

#include "gpu/commands.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/submission.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <optional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <spirv/unified1/spirv.hpp>

using namespace ShaderRecompiler;

namespace {

using ps5::gpu::Address;
using ps5::gpu::CommandEvent;
using ps5::gpu::Error;
using ps5::gpu::Resource;
using ps5::gpu::SubmissionCapture;
using ps5::gpu::Word;

SpirvTarget Target() {
    static constexpr std::array<std::uint32_t, 5> capabilities{
        spv::CapabilityShader, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses,
        spv::CapabilityStorageBuffer8BitAccess, spv::CapabilityClipDistance,
    };
    static constexpr std::array<std::string_view, 2> extensions{
        "SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage",
    };
    SpirvTarget target{};
    target.vulkanVersion = 0x00401000u;
    target.spirvVersion = 0x00010300u;
    target.subgroupSize = 32u;
    target.bdaAbiVersion = BdaAbi::Version;
    target.supportedCapabilities = capabilities;
    target.supportedExtensions = extensions;
    target.maxWorkgroupSize = {1024u, 1024u, 64u};
    target.maxWorkgroupInvocations = 1024u;
    target.maxWorkgroupSharedMemoryBytes = 32768u;
    return target;
}

std::vector<std::uint8_t> read_file(const char* path) {
    constexpr std::uintmax_t max_file_bytes = 16u * 1024u * 1024u;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("cannot_open_ps5s");
    const auto end = input.tellg();
    if (end < 0) throw std::runtime_error("cannot_size_ps5s");
    if (static_cast<std::uintmax_t>(end) > max_file_bytes) throw std::runtime_error("ps5s_file_too_large");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(end));
    input.seekg(0);
    if (!bytes.empty() && !input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        throw std::runtime_error("cannot_read_ps5s");
    return bytes;
}

const Resource& find_resource(const SubmissionCapture& capture, Address address) {
    const auto it = std::ranges::find(capture.resources, address, &Resource::address);
    if (it == capture.resources.end()) throw std::runtime_error("missing_program_resource");
    return *it;
}

struct ProgramObservation {
    Address entry;
    Address code;
    std::size_t code_bytes;
    Address header;
    std::size_t header_bytes;
    const Resource* header_resource;
    const Resource* code_resource;
};

ProgramObservation observe_program(const SubmissionCapture& capture, const CommandEvent& draw, bool vertex) {
    const auto registered = ps5::gpu::fragment_resource::bound_entry(capture, draw, vertex);
    const auto stage = vertex ? ps5::gpu::fragment_resource::Stage::primitive
                              : ps5::gpu::fragment_resource::Stage::pixel;
    std::optional<ps5::gpu::fragment_resource::Allocation> allocation;
    const Resource* header_resource = nullptr;
    for (const auto& resource : capture.resources) {
        const auto candidate = ps5::gpu::fragment_resource::match(resource, registered.binding, stage);
        if (!candidate) continue;
        if (allocation) throw std::runtime_error(vertex ? "ambiguous_primitive_header" : "ambiguous_fragment_header");
        allocation = candidate;
        header_resource = &resource;
    }
    if (!allocation || !header_resource)
        throw std::runtime_error(vertex ? "invalid_primitive_program" : "invalid_fragment_program");
    const auto read_word = [&](std::size_t offset) {
        if (offset > header_resource->bytes.size() || header_resource->bytes.size() - offset < sizeof(Word))
            throw std::runtime_error(vertex ? "invalid_primitive_header" : "invalid_fragment_header");
        Word value = 0;
        for (unsigned i = 0; i < sizeof(Word); ++i) value |= Word(header_resource->bytes[offset + i]) << (8u * i);
        return value;
    };
    const auto code = Address(read_word(16)) | (Address(read_word(20)) << 32u);
    const auto code_bytes = allocation->size;
    if (code != allocation->address || code_bytes == 0 || code_bytes % sizeof(Word) != 0)
        throw std::runtime_error(vertex ? "invalid_primitive_code_span" : "invalid_fragment_code_span");
    const auto& code_resource = find_resource(capture, code);
    if (code_resource.bytes.size() != code_bytes)
        throw std::runtime_error(vertex ? "invalid_primitive_code_span" : "invalid_fragment_code_span");
    return {registered.binding.entry(), code, code_bytes, header_resource->address, header_resource->bytes.size(), header_resource, &code_resource};
}

std::uint32_t require_context(const CommandEvent& draw, std::uint32_t offset) {
    const auto value = draw.get(0xa000u + offset);
    if (!value) throw std::runtime_error("missing_pixel_context_register_0x" + [&] {
        char text[16];
        std::snprintf(text, sizeof(text), "%03x", offset);
        return std::string(text);
    }());
    return *value;
}
std::uint32_t require_user_count(const CommandEvent& draw, std::uint32_t register_offset) {
    const auto value = draw.get(0x2c00u + register_offset);
    if (!value) throw std::runtime_error("missing_fragment_user_count");
    const auto count = ((*value >> 1u) & 0x1fu) | (((*value >> 27u) & 1u) << 5u);
    if (count > 32u) throw std::runtime_error("stage_user_count_overflow");
    if ((*value >> 28u) != 0u) throw std::runtime_error("shared_vgpr_not_supported");
    return count;
}

std::vector<std::uint32_t> user_words(const CommandEvent& draw, std::uint32_t base, std::uint32_t count) {
    std::vector<std::uint32_t> words;
    words.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto value = draw.get(0x2c00u + base + i);
        if (!value) throw std::runtime_error("missing_stage_user_word");
        words.push_back(*value);
    }
    return words;
}
std::vector<std::uint32_t> words_from(const Resource& resource) {
    if (resource.bytes.size() % sizeof(Word) != 0) throw std::runtime_error("unaligned_shader_code");
    std::vector<std::uint32_t> words(resource.bytes.size() / sizeof(Word));
    for (std::size_t i = 0; i < words.size(); ++i)
        for (unsigned byte = 0; byte < sizeof(Word); ++byte)
            words[i] |= std::uint32_t(resource.bytes[i * sizeof(Word) + byte]) << (8u * byte);
    return words;
}

} // namespace
