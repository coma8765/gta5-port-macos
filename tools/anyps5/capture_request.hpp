#pragma once
#include "Recompiler.hpp"
#include "Optimization/RequestMemoryView.hpp"
#include "BdaAbi.hpp"

#include "gpu/commands.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/shader/graphics_users.hpp"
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

SpirvTarget Target(bool mesh = false, bool native_fragment = false) {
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
    if (native_fragment && !mesh) {
        static constexpr std::array<std::uint32_t, 6> pixel_caps{
            capabilities[0], capabilities[1], capabilities[2], capabilities[3], capabilities[4],
            spv::CapabilityFragmentBarycentricKHR};
        static constexpr std::array<std::string_view, 3> pixel_ext{
            extensions[0], extensions[1], "SPV_KHR_fragment_shader_barycentric"};
        // AnyPS5 7251c7a8 HostInterpolationChecker::Lower preserves ordinary
        // interpolants and emits native weights for remaining smooth reads.
        // fragmentShaderBarycentricEnabled would request PerVertexKHR inputs,
        // which the pinned Metal backend cannot link.
        target.fragmentBarycentricBuiltins = true;
        target.supportedCapabilities = pixel_caps;
        target.supportedExtensions = pixel_ext;
    }
    if (mesh) {
        // Offline compilation limits. The consuming pipeline must also check
        // the device limits and the compiled mesh threadgroup size.
        static constexpr std::array<std::uint32_t, 6> mesh_caps{
            capabilities[0], capabilities[1], capabilities[2], capabilities[3], capabilities[4],
            spv::CapabilityMeshShadingEXT};
        static constexpr std::array<std::string_view, 3> mesh_ext{
            extensions[0], extensions[1], "SPV_EXT_mesh_shader"};
        target.vulkanVersion = 0x00402000u;
        target.spirvVersion = 0x00010500u;
        target.supportedCapabilities = mesh_caps;
        target.supportedExtensions = mesh_ext;
        target.mesh = MeshTargetLimits{{256, 1, 1}, 256, 32768, 256, 256, 128, 16384, 1, 1};
    }
    return target;
}

std::vector<std::uint8_t> read_file(const char* path, std::uintmax_t max_file_bytes = 16u * 1024u * 1024u) {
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

std::uint32_t require_context(const auto& draw, std::uint32_t offset) {
    const auto value = draw.get(0xa000u + offset);
    if (!value) throw std::runtime_error("missing_pixel_context_register_0x" + [&] {
        char text[16];
        std::snprintf(text, sizeof(text), "%03x", offset);
        return std::string(text);
    }());
    return *value;
}
std::uint32_t require_user_count(const CommandEvent& draw, std::uint32_t register_offset) {
    try {
        return ps5::gpu::graphics_user_detail::count(draw.state, draw.offset, register_offset);
    } catch (const ps5::gpu::Error& e) {
        if (std::string_view(e.reason) == "missing_stage_user_count")
            throw std::runtime_error("missing_fragment_user_count");
        throw std::runtime_error(e.reason);
    }
}

std::vector<std::uint32_t> user_words(const CommandEvent& draw, std::uint32_t base, std::uint32_t count) {
    try {
        return ps5::gpu::graphics_user_detail::read(draw.state, draw.offset, base, count);
    } catch (const ps5::gpu::Error& e) {
        throw std::runtime_error(e.reason);
    }
}
std::vector<std::uint32_t> words_from(const Resource& resource) {
    if (resource.bytes.size() % sizeof(Word) != 0) throw std::runtime_error("unaligned_shader_code");
    std::vector<std::uint32_t> words(resource.bytes.size() / sizeof(Word));
    for (std::size_t i = 0; i < words.size(); ++i)
        for (unsigned byte = 0; byte < sizeof(Word); ++byte)
            words[i] |= std::uint32_t(resource.bytes[i * sizeof(Word) + byte]) << (8u * byte);
    return words;
}

std::uint32_t optional_context(const auto& draw, std::uint32_t offset) {
    return draw.get(0xa000u + offset).value_or(0u);
}

bool stencil_operation_value_replaces(const auto& draw) {
    const auto value = [&](std::uint32_t offset) { return optional_context(draw, offset); };
    if ((value(0x203u) & 6u) != 4u) return false;
    const auto depth_control = value(0x200u);
    if ((depth_control & 1u) == 0u || (value(0x011u) & 1u) == 0u ||
        (value(0x002u) & 0x02000000u) != 0u || (value(0x000u) & 2u) != 0u) return false;
    const auto replaces = [](std::uint32_t ops, std::uint32_t ref_mask) {
        if (((ref_mask >> 16u) & 0xffu) == 0u) return false;
        return (ops & 0xfu) == 4u || ((ops >> 4u) & 0xfu) == 4u || ((ops >> 8u) & 0xfu) == 4u;
    };
    const auto ops = value(0x10bu);
    return replaces(ops, value(0x10cu)) || ((depth_control & 0x80u) != 0u && replaces(ops >> 12u, value(0x10du)));
}
ShaderPixelStageInfo decode_pixel_context(const auto& draw, std::size_t header_input_count) {
    constexpr std::uint32_t input_control = 0x1b6u;
    constexpr std::uint32_t input_enable = 0x1b3u;
    constexpr std::uint32_t input_address = 0x1b4u;
    constexpr std::uint32_t barycentric = 0x1b8u;
    constexpr std::uint32_t shader_control = 0x203u;
    constexpr std::uint32_t color_format = 0x1c5u;
    const auto in_control = require_context(draw, input_control);
    const auto state_count = in_control & 0x3fu;
    if (state_count > 32u || ((in_control >> 9u) & 0x1fu) != 0u)
        throw std::runtime_error("invalid_pixel_input_count");
    const auto input_count = std::max<std::size_t>(state_count, header_input_count);
    if (input_count > 32u) throw std::runtime_error("pixel_input_count_overflow");
    const auto ena = require_context(draw, input_enable);
    const auto addr = require_context(draw, input_address);
    const auto active = ena & addr;
    constexpr std::uint32_t known = PixelInputBit(PixelInput::PerspectiveSample) | PixelInputBit(PixelInput::PerspectiveCenter) |
        PixelInputBit(PixelInput::PerspectiveCentroid) | PixelInputBit(PixelInput::LinearSample) |
        PixelInputBit(PixelInput::LinearCenter) | PixelInputBit(PixelInput::LinearCentroid) |
        PixelInputBit(PixelInput::PositionX) | PixelInputBit(PixelInput::PositionY) | PixelInputBit(PixelInput::PositionZ) |
        PixelInputBit(PixelInput::PositionW) | PixelInputBit(PixelInput::FrontFace) | PixelInputBit(PixelInput::Ancillary) |
        PixelInputBit(PixelInput::SampleCoverage) | PixelInputBit(PixelInput::LineStipple) | PixelInputBit(PixelInput::PositionFixedPoint);
    if ((active & ~known) != 0u) throw std::runtime_error("unsupported_pixel_input_mask");

    std::array<std::uint32_t, 32> settings{};
    for (std::uint32_t i = 0; i < input_count; ++i)
        settings[i] = i < state_count ? require_context(draw, 0x191u + i) : draw.get(0xa000u + 0x191u + i).value_or(i);
    const auto control = require_context(draw, shader_control);
    const auto conservative = (control >> 13u) & 3u;
    if (conservative == 3u) throw std::runtime_error("invalid_conservative_z");
    const auto format = require_context(draw, color_format);
    std::array<std::uint8_t, 8> output{};
    for (std::uint32_t i = 0; i < 8u; ++i) output[i] = static_cast<std::uint8_t>((format >> (4u * i)) & 0xfu);
    const auto loaded = [&](unsigned bit) { return (active & (1u << bit)) != 0u; };
    std::uint32_t bary = 0;
    if (loaded(6) || loaded(7)) {
        if (const auto value = draw.get(0xa000u + barycentric)) bary = *value;
    }
    const auto float_location = (bary >> 16u) & 3u;
    if (float_location == 3u) throw std::runtime_error("invalid_pixel_position_location");
    ShaderPixelStageInfo pixel{};
    pixel.interpolatorCount = static_cast<std::uint32_t>(input_count);
    pixel.interpolatorSettings = settings;
    pixel.wave32 = (in_control & 0x8000u) != 0u;
    pixel.inputAddr = addr;
    pixel.hasPerspectiveCenterVgpr = loaded(static_cast<unsigned>(PixelInput::PerspectiveCenter));
    pixel.perspectiveCentroid = loaded(static_cast<unsigned>(PixelInput::PerspectiveCentroid));
    pixel.posX = loaded(static_cast<unsigned>(PixelInput::PositionX));
    pixel.posY = loaded(static_cast<unsigned>(PixelInput::PositionY));
    pixel.posZ = loaded(static_cast<unsigned>(PixelInput::PositionZ));
    pixel.posW = loaded(static_cast<unsigned>(PixelInput::PositionW));
    pixel.frontFace = loaded(static_cast<unsigned>(PixelInput::FrontFace));
    pixel.frontFaceAllBits = pixel.frontFace && ((bary >> 24u) & 1u) != 0u;
    pixel.ancillary = loaded(static_cast<unsigned>(PixelInput::Ancillary));
    pixel.sampleShading = loaded(static_cast<unsigned>(PixelInput::PerspectiveSample)) && loaded(static_cast<unsigned>(PixelInput::LinearSample));
    pixel.noPerspective = loaded(static_cast<unsigned>(PixelInput::LinearCenter));
    pixel.linearCentroid = loaded(static_cast<unsigned>(PixelInput::LinearCentroid));
    pixel.pixelKillEnable = ((control >> 6u) & 1u) != 0u;
    pixel.depthExportEnable = (control & 1u) != 0u;
    if (pixel.depthExportEnable) {
        if ((optional_context(draw, 0x003u) & 0x10000u) != 0u) {
            pixel.depthExportMin = -INFINITY;
            pixel.depthExportMax = INFINITY;
        } else {
            pixel.depthExportMin = std::bit_cast<float>(require_context(draw, 0x0b4u));
            pixel.depthExportMax = std::bit_cast<float>(require_context(draw, 0x0b5u));
            if (!std::isfinite(pixel.depthExportMin) || !std::isfinite(pixel.depthExportMax) ||
                pixel.depthExportMin > pixel.depthExportMax)
                throw std::runtime_error("invalid_pixel_depth_bounds");
        }
    }
    pixel.sampleMaskExportEnable = ((control >> 8u) & 1u) != 0u;
    const auto stencil_value = stencil_operation_value_replaces(draw);
    pixel.stencilRefExportEnable = ((control >> 1u) & 1u) != 0u || stencil_value;
    pixel.stencilOperationValueExport = stencil_value;
    const auto early_z = ((control >> 12u) & 1u) != 0u ||
        ((((control >> 4u) & 3u) & 1u) != 0u && !pixel.pixelKillEnable &&
         !pixel.depthExportEnable && !pixel.sampleMaskExportEnable && !pixel.stencilRefExportEnable);
    if (stencil_value && early_z) throw std::runtime_error("early_z_stencil_operation_value");
    pixel.earlyZ = early_z;
    pixel.executeOnNoop = ((control >> 10u) & 1u) != 0u;
    pixel.conservativeZExport = static_cast<ConservativeZExport>(conservative);
    pixel.orderedPixelShader = ((control >> 16u) & 1u) != 0u;
    pixel.targetOutputMode = output;
    pixel.targetExportMapping.fill(0xe4u); // upstream ExportMappings default for no recorded color target.
    pixel.positionLocation = (bary & 0x100000u) != 0u ? PixelPositionLocation::UpperLeft : static_cast<PixelPositionLocation>(float_location);
    return pixel;
}

std::size_t header_input_count(const Resource& header) {
    if (header.bytes.size() < 84u) throw std::runtime_error("fragment_header_too_small");
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= std::uint32_t(header.bytes[80u + i]) << (8u * i);
    return value;
}

std::array<std::uint8_t, 8> export_mappings(const auto& draw, bool indexed = false) {
    std::array<std::uint8_t, 8> mappings{};
    mappings.fill(0xe4u);
    const auto shader_mask = require_context(draw, 0x08fu);
    const auto target_mask = require_context(draw, 0x08eu) & shader_mask;
    const auto export_format = require_context(draw, 0x1c5u);
    std::array<std::uint32_t, 8> slots{};
    std::size_t slot_count = 0;
    for (std::uint32_t slot = 0; slot < 8u; ++slot)
        if (((shader_mask >> (4u * slot)) & 0xfu) != 0u) slots[slot_count++] = slot;
    std::size_t export_count = 0;
    for (std::size_t index = 0; index < slot_count; ++index) {
        const auto slot = slots[index];
        if (((target_mask >> (4u * slot)) & 0xfu) != 0u && ((export_format >> (4u * index)) & 0xfu) != 0u)
            export_count = index + 1u;
    }
    for (std::size_t index = 0; index < export_count; ++index) {
        const auto slot = slots[index];
        if (((target_mask >> (4u * slot)) & 0xfu) == 0u) continue;
        const auto slot_export = (export_format >> (4u * index)) & 0xfu;
        if (slot_export == 0u) continue;
        const auto info = require_context(draw, 0x31cu + slot * 0xfu);
        const auto format = (info >> 2u) & 0x1fu;
        const auto number = (info >> 8u) & 7u;
        const auto swap = (info >> 11u) & 3u;
        // These are the supported observed render-target formats from the
        // pinned DecodeColorFormat contract. These use the default e4
        // component mapping when CB_COLOR_INFO.SWAP is zero.
        // State.cpp DecodeColorFormatRaw case 6: native packed
        // B10G11R11 float, with red in the low eleven bits.
        // Case 1: single R8_UNORM maps red to red only for SWAP zero.
        const bool known = (indexed && format == 1u && number == 0u) ||
                           (indexed && format == 6u && number == 7u) ||
                           // State.cpp DecodeColorFormatRaw case 14, RGBA32_FLOAT.
                           (indexed && format == 14u && number == 7u && slot_export == 9u) ||
                           (format == 10u && number == 0u) ||
                           (format == 5u && number == 7u) ||
                           // State.cpp DecodeColorFormatRaw case 5, native RG16 UNORM.
                           (indexed && format == 5u && number == 0u && slot_export == 5u) ||
                           (format == 12u && number == 7u);
        // DecodeColorFormatRaw: the UNORM 10:10:10:2 and alternate
        // BGRA8 formats carry their channel order in the attachment.
        const bool indexed_identity = indexed && number == 0 &&
            ((format == 9 && swap <= 1) || (format == 10 && swap == 1));
        // Alternate sRGB maps to BGRA8Unorm_sRGB on the attachment.
        const bool bgra_srgb = indexed && format == 10u && number == 6u && swap == 1u && slot_export == 4u;
        if (!bgra_srgb && !indexed_identity && (!known || swap != 0u)) throw std::runtime_error("unsupported_color_export_mapping");
        mappings[index] = 0xe4u;
    }
    return mappings;
}
std::optional<ShaderFloatMode> fragment_float_mode(const Resource& header) {
    if (header.bytes.size() < 96u) return std::nullopt;
    auto read_word = [&](std::size_t offset) {
        Word value = 0;
        for (unsigned byte = 0; byte < 4u; ++byte) value |= Word(header.bytes[offset + byte]) << (8u * byte);
        return value;
    };
    const auto table = Address(read_word(32u)) | (Address(read_word(36u)) << 32u);
    const auto count = header.bytes[92u];
    if (!table) return std::nullopt;
    if (count > 64u || table < header.address || table - header.address > header.bytes.size() ||
        count > (header.bytes.size() - static_cast<std::size_t>(table - header.address)) / 8u)
        throw std::runtime_error("invalid_fragment_shader_register_table");
    for (std::size_t i = 0; i < count; ++i) {
        const auto pos = static_cast<std::size_t>(table - header.address) + i * 8u;
        const auto offset = read_word(pos);
        if (offset != 0x00au) continue;
        const auto value = read_word(pos + 4u);
        return ShaderFloatMode{(value >> 12u) & 0xffu, ((value >> 21u) & 1u) != 0u,
                               ((value >> 23u) & 1u) != 0u, ((value >> 29u) & 1u) != 0u};
    }
    return std::nullopt;
}

void validate_vertex_route(const auto& draw) {
    const auto stages = require_context(draw, 0x2d5u);
    const auto primitive = draw.get(0xc000u + 0x242u);
    if (!primitive) throw std::runtime_error("missing_vertex_primitive_register");
    if (*primitive == 9u || (stages & 0x2000u) == 0u ||
        ((stages & ~0x0247a010u) != 0u && stages != 0x02002008u))
        throw std::runtime_error("unsupported_vertex_routing");
}

} // namespace
