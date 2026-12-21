#include "realtime_shader_key.hpp"

#include "gpu/primitive_views.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <bit>
#include <cstdlib>
#include <string_view>
#include <map>

namespace ps5::gpu {
namespace {
void append(std::vector<uint8_t>& bytes, uint64_t value) {
    static_assert(std::endian::native == std::endian::little);
    const auto* first = reinterpret_cast<const uint8_t*>(&value);
    bytes.insert(bytes.end(), first, first + sizeof(value));
}

void append(std::vector<uint8_t>& bytes, std::span<const uint8_t> value) {
    append(bytes, value.size());
    bytes.insert(bytes.end(), value.begin(), value.end());
}

void append_program(std::vector<uint8_t>& bytes, const SubmissionCapture& capture,
                    fragment_resource::Binding program, bool vertex, bool prefilter) {
    const auto stage = vertex ? fragment_resource::Stage::primitive : fragment_resource::Stage::pixel;
    const Resource* header = nullptr;
    fragment_resource::Allocation allocation{};
    for (const auto& resource : capture.resources) {
        const auto candidate = fragment_resource::match(resource, program, stage, prefilter);
        if (!candidate) continue;
        if (header) throw Error{"ambiguous_realtime_shader_header", program.offset};
        header = &resource;
        allocation = *candidate;
    }
    if (!header) throw Error{"missing_realtime_shader_header", program.offset};
    const auto code = std::ranges::find(capture.resources, allocation.address, &Resource::address);
    const auto entry = program.entry();
    if (code == capture.resources.end() || code->bytes.size() != allocation.size ||
        entry < allocation.address || allocation.size < 8 || entry - allocation.address > allocation.size - 8)
        throw Error{"invalid_realtime_shader_code", program.offset, allocation.address, allocation.size, "resource"};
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

struct RealtimeShaderKeys::State {
    const SubmissionCapture& capture;
    std::span<const Snapshot> snapshots;
    std::map<std::array<Word, 4>, CC_SHA256_CTX> prefixes;
    std::vector<uint8_t> bytes;
    bool prefilter{};
};

RealtimeShaderKeys::RealtimeShaderKeys(const SubmissionCapture& capture, std::span<const Snapshot> snapshots,
                                       bool prefilter)
    : state(new State{capture, snapshots, {}, {}, prefilter}) {
    state->bytes.reserve(8192);
}

RealtimeShaderKeys::~RealtimeShaderKeys() = default;

std::string RealtimeShaderKeys::key(const CommandEvent& draw, std::string* range_family) {
    auto& [capture, snapshots, prefixes, bytes, prefilter] = *state;
    const auto& commands = capture.commands.words;
    if (!draw.is_reduced_draw() || draw.offset > commands.size() || commands.size() - draw.offset < 3 ||
        commands[draw.offset] != 0xc0012d00 || commands[draw.offset + 1] != draw.count ||
        commands[draw.offset + 2] != 2)
        throw Error{"unsupported_draw", draw.offset};
    const std::array programs{draw.require(0x2cc8), draw.require(0x2cc9), draw.require(0x2c08), draw.require(0x2c09)};
    auto prefix = prefixes.find(programs);
    if (prefix == prefixes.end()) {
        bytes.clear();
        append(bytes, 2);
        append_program(bytes, capture, {programs[0], programs[1], draw.offset}, true, prefilter);
        append_program(bytes, capture, {programs[2], programs[3], draw.offset}, false, prefilter);
        CC_SHA256_CTX hash;
        CC_SHA256_Init(&hash);
        CC_SHA256_Update(&hash, bytes.data(), static_cast<CC_LONG>(bytes.size()));
        prefix = prefixes.emplace(programs, hash).first;
    }

    bytes.clear();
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
    if (range_family) {
        auto hash = prefix->second;
        CC_SHA256_Update(&hash, bytes.data(), static_cast<CC_LONG>(bytes.size()));
        std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> family;
        CC_SHA256_Final(family.data(), &hash);
        range_family->assign(reinterpret_cast<const char*>(family.data()), family.size());
    }
    // Offline barycentric lowering embeds the guest's first vertex in MSL.
    append(bytes, draw.first_vertex());
    append(bytes, draw.count);

    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest;
    auto hash = prefix->second;
    CC_SHA256_Update(&hash, bytes.data(), static_cast<CC_LONG>(bytes.size()));
    CC_SHA256_Final(digest.data(), &hash);
    constexpr std::string_view hex = "0123456789abcdef";
    std::string key;
    key.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        key.push_back(hex[byte >> 4]);
        key.push_back(hex[byte & 15]);
    }
    return key;
}
std::string realtime_shader_key(const SubmissionCapture& capture, const CommandEvent& draw,
                                std::span<const Snapshot> snapshots) {
    return RealtimeShaderKeys(capture, snapshots).key(draw);
}
} // namespace ps5::gpu
