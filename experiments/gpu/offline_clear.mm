#include "offline_clear.hpp"
#include "gpu/shader/fragment_resource.hpp"
#include "gpu/tiled.hpp"
#import <Metal/Metal.h>

#include <bit>
#include <cmath>
#include <cstring>

namespace ps5::gpu {
namespace {
using Channels = std::array<Word, 4>;
using Pixel = std::vector<uint8_t>;

// Symbolically track the GFX10.3 user SGPR ABI, workgroup IDs and local IDs.
// Register allocation, move order and component routing belong to the shader.
Channels decode(std::span<const Word> code) try {
    enum Source : Word { unknown, local_x, local_y, global_x, global_y, layer, data };
    std::array<Word, 8> vgpr{local_x, local_y};
    Word load = 0;
    bool waited = false;
    size_t cursor = 0;
    auto next = [&](size_t pc) {
        if (cursor >= code.size()) throw Error{"truncated_clear_shader", pc};
        return code[cursor++];
    };
    while (cursor < code.size()) {
        const size_t pc = cursor;
        const auto op = next(pc);
        if ((op & ~7u) == 0xd7460000) { // V_LSHL_ADD_U32
            const auto args = next(pc);
            const Word axis = (args >> 18) & 255;
            if (axis > 1 || args != ((12u + axis) | (131u << 9) | ((256u + axis) << 18)) ||
                vgpr[axis] != local_x + axis)
                throw Error{"invalid_clear_position", pc};
            vgpr[op & 7] = global_x + axis;
        } else if ((op & ~(127u << 6)) == 0xf4280004) { // S_BUFFER_LOAD_DWORDX4 s[8:11], null
            const auto dst = (op >> 6) & 127;
            if (load || dst < 16 || dst > 96 || dst % 4 || next(pc) != 0xfa000000)
                throw Error{"invalid_clear_load", pc};
            load = dst;
        } else if (op == 0xbf8cc07f && load && !waited) { // S_WAITCNT lgkmcnt(0)
            waited = true;
        } else if ((op & 0xfe01fe00) == 0x7e000200) { // V_MOV_B32
            const auto dst = (op >> 17) & 255, src = op & 511;
            if (dst >= vgpr.size()) throw Error{"invalid_clear_vgpr", pc};
            if (src == 14) vgpr[dst] = layer;
            else if (waited && src >= load && src < load + 4) vgpr[dst] = data + src - load;
            else throw Error{"invalid_clear_move", pc};
        } else if (op == 0xf0200f28) { // IMAGE_STORE dmask:xyzw, 2D_ARRAY
            const auto args = next(pc);
            const Word coord = args & 255, value = (args >> 8) & 255;
            if (args >> 16 || coord > 5 || value > 4 || vgpr[coord] != global_x ||
                vgpr[coord + 1] != global_y || vgpr[coord + 2] != layer)
                throw Error{"invalid_clear_store", pc};
            Channels channels;
            for (Word i = 0; i < 4; ++i) {
                if (vgpr[value+i] < data) throw Error{"invalid_clear_data", pc};
                channels[i] = vgpr[value+i] - data;
            }
            const auto end = cursor;
            if (next(end) != 0xbf810000) throw Error{"missing_clear_end", end};
            return channels; // the registered allocation can also contain metadata
        } else throw Error{"unsupported_clear_instruction", pc};
    }
    throw Error{"missing_clear_store", cursor};
} catch (Error& e) {
    e.at_word("compute", code);
    throw;
}

Channels program(const SubmissionCapture& capture, const CommandEvent& cmd,
                 std::span<const Snapshot> memory) {
    using namespace fragment_resource;
    const Binding binding{cmd.require(0x2e0c), cmd.require(0x2e0d), cmd.offset};
    if (binding.hi > 255 || !binding.entry()) throw Error{"invalid_compute_entry", cmd.offset};
    std::optional<Allocation> allocation;
    for (const auto& r : capture.resources) {
        if (auto found = match(r, binding, Stage::compute, true, true)) {
            if (allocation) throw Error{"ambiguous_clear_header", cmd.offset};
            allocation = found;
        }
    }
    if (!allocation) throw Error{"missing_clear_header", cmd.offset};
    const auto bytes = resource_range(allocation->address, allocation->size, memory);
    if (std::ranges::none_of(memory, [&](const Snapshot& range) {
            return range.address == allocation->address && range.data.size() == allocation->size;
        })) throw Error{"invalid_clear_allocation", cmd.offset, allocation->address, allocation->size, "compute"};
    const auto start = binding.entry() - allocation->address;
    if (start >= bytes.size()) throw Error{"invalid_compute_entry", cmd.offset};
    std::vector<Word> words((bytes.size() - start) / 4);
    std::memcpy(words.data(), bytes.data() + start, words.size()*4);
    try { return decode(words); }
    catch (Error& e) {
        e.word_address = binding.entry() + 4*e.offset;
        throw;
    }
}

// Pinned AnyPS5 TextureFormat.cpp, SpirvImageEmitter.cpp::StoreTexel
// and SpirvFormatConvert.cpp::EmitFormatStoreComponent. Half stores use
// truncation toward zero, so write packed bits via the unsigned view.
MTLPixelFormat storage_format(Word format, size_t offset) {
    switch (format) {
    case 20: return MTLPixelFormatR32Uint;
    case 56: return MTLPixelFormatRGBA8Unorm;
    case 60: return MTLPixelFormatRGBA8Uint;
    case 71: return MTLPixelFormatRGBA16Uint;
    default: throw Error{"unsupported_clear_image", offset};
    }
}

uint16_t half_reference(Word bits) {
    const auto sign = uint16_t((bits >> 16) & 0x8000);
    const auto abs = bits & 0x7fffffffu;
    if (abs >= 0x7f800000) {
        const auto payload = (abs & 0x7fffff) >> 13;
        return sign | 0x7c00 | (abs > 0x7f800000 && !payload ? 1 : payload);
    }
    const double value = std::bit_cast<float>(abs);
    if (value >= 65504.) return sign | 0x7bff;
    if (value < 0x1p-14) return sign | uint16_t(std::ldexp(value, 24));
    int exponent;
    const double fraction = std::frexp(value, &exponent);
    return sign | ((exponent + 14) << 10) | uint16_t(fraction * 2048 - 1024);
}

Pixel pack(const Channels& color, MTLPixelFormat format) {
    Pixel result(format == MTLPixelFormatRGBA16Uint ? 8 : 4);
    if (format == MTLPixelFormatR32Uint) {
        std::memcpy(result.data(), color.data(), 4);
        return result;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (format == MTLPixelFormatRGBA16Uint) {
            const auto half = half_reference(color[i]);
            std::memcpy(result.data() + 2*i, &half, 2);
        } else if (format == MTLPixelFormatRGBA8Uint) {
            result[i] = std::min(color[i], 255u);
        } else {
            const auto value = std::bit_cast<float>(color[i]);
            const double scaled = std::clamp(double(value), 0., 1.) * 255.;
            const auto whole = static_cast<unsigned>(scaled);
            const auto fraction = scaled - whole;
            result[i] = whole + (fraction > 0.5 || (fraction == 0.5 && (whole & 1)));
        }
    }
    return result;
}

Pixel execute(const Channels& color, const Channels& routing, MTLPixelFormat format,
              Pixel sentinel, size_t offset) {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) throw Error{"metal_unavailable", offset};
        const char* source = R"(#include <metal_stdlib>
using namespace metal;
kernel void clear_array(constant float4& src [[buffer(0)]], constant uint4& map [[buffer(1)]],
                        texture2d_array<float, access::write> dst [[texture(0)]],
                        uint3 id [[thread_position_in_grid]]) {
    if (id.x < dst.get_width() && id.y < dst.get_height() && id.z < dst.get_array_size())
        dst.write(float4(src[map.x], src[map.y], src[map.z], src[map.w]), id.xy, id.z);
}
uint half_rtz(uint bits) {
    uint exp = (bits >> 23) & 255;
    uint mantissa = bits & 0x7fffff;
    uint sign = (bits >> 16) & 0x8000;
    if (exp == 255) return sign | 0x7c00 | (mantissa ? max(mantissa >> 13, 1u) : 0u);
    if (exp >= 143) return sign | 0x7bff;
    if (exp >= 113) return sign | ((exp - 112) << 10) | (mantissa >> 13);
    if (exp >= 103) return sign | ((mantissa | 0x800000) >> (126 - exp));
    return sign;
}
kernel void clear_integer(constant uint4& src [[buffer(0)]], constant uint4& map [[buffer(1)]],
                          constant uint& width [[buffer(2)]],
                          texture2d_array<uint, access::write> dst [[texture(0)]],
                          uint3 id [[thread_position_in_grid]]) {
    if (id.x >= dst.get_width() || id.y >= dst.get_height() || id.z >= dst.get_array_size()) return;
    uint4 value(src[map.x], src[map.y], src[map.z], src[map.w]);
    if (width == 8) value = min(value, uint4(255));
    if (width == 16)
        value = uint4(half_rtz(value.x), half_rtz(value.y), half_rtz(value.z), half_rtz(value.w));
    dst.write(value, id.xy, id.z);
})";
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:nil];
        const bool integer = format != MTLPixelFormatRGBA8Unorm;
        auto fn = [library newFunctionWithName:(integer ? @"clear_integer" : @"clear_array")];
        if (!fn) throw Error{"clear_metal_compile", offset};
        auto pipeline = [device newComputePipelineStateWithFunction:fn error:nil];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < 64)
            throw Error{"clear_metal_pipeline", offset};
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                     width:1 height:1 mipmapped:NO];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = 1;
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderWrite;
        auto texture = [device newTextureWithDescriptor:desc];
        auto queue = [device newCommandQueue];
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        if (!texture || !encoder) throw Error{"clear_metal_allocation", offset};
        // Force an unwritten texel to fail verification even for a zero clear.
        for (auto& component : sentinel) component ^= 255;
        [texture replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 slice:0
                     withBytes:sentinel.data() bytesPerRow:sentinel.size() bytesPerImage:sentinel.size()];
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setBytes:color.data() length:sizeof(color) atIndex:0];
        [encoder setBytes:routing.data() length:sizeof(routing) atIndex:1];
        if (integer) {
            const Word width = format == MTLPixelFormatRGBA16Uint ? 16 : format == MTLPixelFormatR32Uint ? 32 : 8;
            [encoder setBytes:&width length:sizeof(width) atIndex:2];
        }
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) throw Error{"clear_metal_execution", offset};
        Pixel result(sentinel.size());
        [texture getBytes:result.data() bytesPerRow:sentinel.size() bytesPerImage:sentinel.size() fromRegion:MTLRegionMake2D(0,0,1,1)
               mipmapLevel:0 slice:0];
        return result;
    }
}

struct ClearPlan {
    Address base;
    std::span<const uint8_t> backing;
    MTLPixelFormat format;
    Channels color, routing;
};

ClearPlan prepare(const SubmissionCapture& capture, const CommandEvent& cmd) {
    // The caller reduces the selected dispatch's contiguous register setup.
    // Check the dispatch boundary in the original, unmodified capture as well.
    const auto& words = capture.commands.words;
    constexpr std::array<Word, 5> group{0xc0031500, 1, 1, 1, 0x41};
    if (cmd.kind != CommandKind::dispatch || cmd.thread_dimensions || cmd.count != 1 ||
        cmd.offset > words.size() || words.size() - cmd.offset < group.size() ||
        !std::ranges::equal(group, std::span(words).subspan(cmd.offset, group.size())))
        throw Error{"invalid_clear_grid", cmd.offset};
    // Local X,Y in v0:v1, twelve user SGPRs followed by group X,Y,Z.
    if (cmd.require(0x2e07) != 8 || cmd.require(0x2e08) != 8 || cmd.require(0x2e09) != 1 ||
        cmd.require(0x2e12) != 0x402c0081 || cmd.require(0x2e13) != 0xb98)
        throw Error{"unsupported_clear_layout", cmd.offset};
    for (Word reg = 0x2e04; reg <= 0x2e06; ++reg)
        if (cmd.get(reg).value_or(0)) throw Error{"invalid_clear_grid", cmd.offset};
    std::vector<Snapshot> memory;
    for (const auto& r : capture.resources) memory.push_back({r.address, r.bytes});
    const auto channels = program(capture, cmd, memory);
    const auto hi = cmd.require(0x2e41), control = cmd.require(0x2e43);
    // SW_64KB_R_X, single-layer, single-level, uncompressed storage.
    const auto format = storage_format((hi >> 20) & 511, cmd.offset);
    if ((hi & ~0x1ff000ffu) || cmd.require(0x2e42) || (control & ~4095u) != 0xd1b00000 ||
        cmd.require(0x2e44) || cmd.require(0x2e45) != 0x700000 || cmd.require(0x2e46) || cmd.require(0x2e47))
        throw Error{"unsupported_clear_image", cmd.offset};
    // The supported formats occupy one 64 KiB tile, including the 8-byte texel.
    const Address base = (Address(cmd.require(0x2e40)) << 8) | (Address(hi & 255) << 40);
    constexpr size_t tile_size = 65536;
    if (!base || base % tile_size) throw Error{"tiled_alignment", cmd.offset, base, 0, "resource"};
    const auto upper = cmd.require(0x2e49);
    const auto src = cmd.require(0x2e48) | (Address(upper & 65535) << 32);
    if (!src || src % 4 || (upper >> 16) != 16 || cmd.require(0x2e4a) != 1 ||
        cmd.require(0x2e4b) != 0x4dfac)
        throw Error{"unsupported_clear_constant", cmd.offset, src, 16, "resource"};
    const auto input = resource_range(src, 16, memory);
    const auto backing = resource_range(base, tile_size, memory);
    if ((src < base + tile_size && base < src + 16) ||
        (capture.commands.address < base + tile_size &&
         base < capture.commands.address + words.size()*4))
        throw Error{"compute_alias", cmd.offset, base, tile_size, "resource"};
    Channels color;
    std::memcpy(color.data(), input.data(), sizeof(color));
    // AnyPS5 7251c7a8 SpirvImageEmitter.cpp StoreTexel inverts DST_SEL
    // for stores. R32_UINT accepts X,0,0,1 only. RGBA requires a permutation.
    const bool scalar = format == MTLPixelFormatR32Uint;
    if (scalar && (control & 4095u) != 0x204) throw Error{"invalid_clear_swizzle", cmd.offset};
    Channels routing{};
    Word used = 0;
    for (Word i = 0; i < (scalar ? 1u : 4u); ++i) {
        const Word component = ((control >> (3*i)) & 7) - 4;
        if (component > 3 || (used & (1u << component))) throw Error{"invalid_clear_swizzle", cmd.offset};
        used |= 1u << component;
        routing[component] = channels[i];
        if (format == MTLPixelFormatRGBA8Unorm && !std::isfinite(std::bit_cast<float>(color[channels[i]])))
            throw Error{"nonfinite_clear_color", cmd.offset, src, 16, "resource"};
    }
    return {base, backing, format, color, routing};
}
}

void inspect_clear(const SubmissionCapture& capture, const CommandEvent& cmd) {
    prepare(capture, cmd);
}

Resource offline_clear(const SubmissionCapture& capture, const CommandEvent& cmd) {
    const auto [base, backing, format, color, routing] = prepare(capture, cmd);
    Channels expected{};
    for (size_t i = 0; i < routing.size(); ++i) expected[i] = color[routing[i]];
    const auto reference = pack(expected, format);
    const auto pixel = execute(color, routing, format, reference, cmd.offset);
    if (pixel != reference) throw Error{"clear_verification_failed", cmd.offset, base, reference.size(), "resource"};
    // The SW_64KB_R_X equation is zero at (0,0,layer 0) with an aligned
    // base. All other lanes are out of bounds. Preserve all tile padding.
    Resource result{base, {backing.begin(), backing.end()}};
    std::ranges::copy(pixel, result.bytes.begin());
    return result;
}
}
