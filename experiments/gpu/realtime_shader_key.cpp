#include "realtime_shader_key.hpp"

#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <bit>

namespace ps5::gpu {
namespace {
void append(std::vector<uint8_t>& bytes, uint64_t value) {
    for (unsigned shift = 0; shift != 64; shift += 8)
        bytes.push_back(static_cast<uint8_t>(value >> shift));
}

void append(std::vector<uint8_t>& bytes, std::span<const uint8_t> value) {
    append(bytes, value.size());
    bytes.insert(bytes.end(), value.begin(), value.end());
}

void append_program(std::vector<uint8_t>& bytes, const SubmissionCapture& capture,
                    const CommandEvent& draw, bool vertex) {
    const auto low = vertex ? 0x2cc8u : 0x2c08u;
    const fragment_resource::Binding program{draw.require(low), draw.require(low + 1), draw.offset};
    const auto stage = vertex ? fragment_resource::Stage::primitive : fragment_resource::Stage::pixel;
    const Resource* header = nullptr;
    fragment_resource::Allocation allocation{};
    for (const auto& resource : capture.resources) {
        const auto candidate = fragment_resource::match(resource, program, stage);
        if (!candidate) continue;
        if (header) throw Error{"ambiguous_realtime_shader_header", draw.offset};
        header = &resource;
        allocation = *candidate;
    }
    if (!header) throw Error{"missing_realtime_shader_header", draw.offset};
    const auto code = std::ranges::find(capture.resources, allocation.address, &Resource::address);
    const auto entry = program.entry();
    if (code == capture.resources.end() || code->bytes.size() != allocation.size ||
        entry < allocation.address || allocation.size < 8 || entry - allocation.address > allocation.size - 8)
        throw Error{"invalid_realtime_shader_code", draw.offset, allocation.address, allocation.size, "resource"};
    append(bytes, program.entry());
    append(bytes, header->address);
    append(bytes, header->bytes);
    append(bytes, code->bytes);
}

size_t append_users(std::vector<uint8_t>& bytes, const CommandEvent& draw, Word count_reg) {
    const auto mode = draw.require(count_reg);
    const size_t count = ((mode >> 1) & 31) | ((mode >> 22) & 32);
    if (count > 32 || mode >> 28)
        throw Error{"unsupported_realtime_shader_user_count", draw.offset};
    append(bytes, mode);
    for (size_t i = 0; i < count; ++i) append(bytes, draw.require(count_reg + 1 + i));
    return count;
}
}

std::string realtime_shader_key(const SubmissionCapture& capture, const CommandEvent& draw,
                                std::span<const Snapshot> snapshots) {
    static_assert(std::endian::native == std::endian::little);
    const auto& commands = capture.commands.words;
    if (!draw.is_reduced_draw() || draw.offset > commands.size() || commands.size() - draw.offset < 3 ||
        commands[draw.offset] != 0xc0012d00 || commands[draw.offset + 1] != draw.count ||
        commands[draw.offset + 2] != 2)
        throw Error{"unsupported_draw", draw.offset};
    std::vector<uint8_t> bytes;
    bytes.reserve(8192);
    append(bytes, 2);
    append_program(bytes, capture, draw, true);
    append_program(bytes, capture, draw, false);
    append_users(bytes, draw, 0x2c8b);
    const auto fragment_users = append_users(bytes, draw, 0x2c0b);

    // Match the pinned producer's vertex fetch input and its one indirect
    // fragment descriptor layout. Unmodeled rooted descriptors cannot hit.
    const PrimitiveViews primitive(draw, snapshots, FramePolicy::generic);
    append(bytes, resource_range(primitive.vertex_descriptor_address(), 32, snapshots));
    append(bytes, resource_range(primitive.selectors_address(), 8, snapshots));
    if (fragment_users == 30) {
        const Address srt = draw.require(0x2c28) | (Address(draw.require(0x2c29)) << 32);
        const auto root = std::ranges::find(snapshots, srt, &Snapshot::address);
        if (!srt || srt % 16 || root == snapshots.end() || root->data.size() > 128)
            throw Error{"invalid_realtime_shader_srt", draw.offset, srt};
        append(bytes, root->data);
    }

    // Producer pixel inputs, export formats and optional stencil/depth state.
    // Preserve the distinction between an omitted register and an explicit 0.
    const auto context = [&](Word reg) {
        const auto value = draw.get(reg);
        append(bytes, value ? uint64_t{1} << 32 | *value : 0);
    };
    for (Word reg = 0xa191; reg < 0xa1b1; ++reg) context(reg);
    for (Word reg : {0xa000, 0xa002, 0xa003, 0xa011, 0xa08e, 0xa08f, 0xa0b4, 0xa0b5,
                     0xa10b, 0xa10c, 0xa10d, 0xa1b3, 0xa1b4, 0xa1b6, 0xa1b8, 0xa1c5,
                     0xa200, 0xa203, 0xa2d5, 0xc242})
        context(reg);
    for (Word slot = 0; slot < 8; ++slot) context(0xa31c + slot * 0xf);
    // Offline barycentric lowering embeds the guest's first vertex in MSL.
    append(bytes, draw.first_vertex());
    append(bytes, draw.count);

    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest;
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    constexpr std::string_view hex = "0123456789abcdef";
    std::string key;
    key.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        key.push_back(hex[byte >> 4]);
        key.push_back(hex[byte & 15]);
    }
    return key;
}
} // namespace ps5::gpu
