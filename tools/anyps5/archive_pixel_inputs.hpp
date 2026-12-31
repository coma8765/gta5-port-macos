#pragma once
#include "archive_vector_memory.hpp"
#include "archive_pixel_exports.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>
#include <bit>
#include <string>

namespace archive_graphics {
// Pixel ABI: I,J initially occupy v0,v1. P1 is only meaningful as the
// reaching definition of a matching P2. P0 requires verified flat routing.
// Linked requests validate vertex masks and interpolation routes. The caller owns primitive order.
struct PixelInputs : VectorMemory {
    std::array<std::string,256> regs{};
    std::array<unsigned,256> partial{};
    std::array<unsigned,256> packed{}; // reaching 16-bit conversion, cleared by every other write
    unsigned smooth_inputs{};

    std::string get(unsigned r, auto require) const {
        require(r < regs.size() && !pending[r] && !partial[r] && !regs[r].empty());
        return regs[r];
    }

    void put(unsigned r, std::string value, auto require) {
        require(r < regs.size() && !partial[r] && !pending[r]);
        packed[r] = 0;
        regs[r] = std::move(value);
    }

    void interpolate(const ShaderRecompiler::RdnaInstruction& i, PixelStage& out, auto require) {
        using namespace ShaderRecompiler;
        const auto reg = i.destination.reg, attr = i.source1.value, lane = i.source2.value;
        const auto id = 1 + 4*attr + lane;
        require(i.family == RdnaInstructionFamily::VINTRP && attr < out.varyings.size() &&
                lane < 4 && reg < regs.size() && !pending[reg] && out.m0 != 128);
        const bool flat = i.op == RdnaOpcode::VInterpMovF32;
        const unsigned bit = 1u << attr;
        if ((flat ? smooth_inputs : out.flat_inputs) & bit)
            throw std::runtime_error("invalid pixel interpolation route at byte " + std::to_string(i.programCounter));
        (flat ? out.flat_inputs : smooth_inputs) |= bit;
        out.flat = !smooth_inputs;
        if (flat) {
            require((i.rawWords[0] & 255) == 2); // P0
        } else if (i.op == RdnaOpcode::VInterpP1F32) {
            require(!i.source0.reg && regs[0].empty() && !partial[0] &&
                    reg != 1 && !partial[reg]);
            partial[reg] = id;
            return;
        } else {
            require(i.source0.reg == 1 && regs[1].empty() && !partial[1] && partial[reg] == id);
            partial[reg] = 0;
        }
        out.varyings[attr] |= 1u << lane;
        put(reg, "as_type<uint>(in.attr" + std::to_string(attr) + "." + "xyzw"[lane] + ")", require);
    }

    // The archive binding accepts only normalized clamp-to-edge, single
    // level RGBA8. Gather returns four neighbours of one channel in the
    // pinned frontend's order, irrespective of the sampler's min/mag filter.
    static void gather(std::string& body, const std::string& image, const std::string& uv,
                       const std::string& offset, const std::string& value, unsigned mask) {
        const auto size = value + "Size", origin = value + "Origin";
        body += "    int2 " + size + " = int2(" + image + ".get_width(), " + image + ".get_height());\n";
        body += "    int2 " + origin + " = int2(clamp(floor(" + uv + " * float2(" + size +
                ") - 0.5f), float2(-64.0f), float2(" + size + ") + 64.0f));\n";
        if (!offset.empty()) {
            // Sign-extend the low six bits of each of the first two bytes.
            body += "    " + origin + " += int2((uint2(" + offset + ", " + offset +
                    " >> 8u) & 63u) ^ 32u) - 32;\n";
        }
        body += "    float4 " + value + " = float4(";
        constexpr const char* corners[]{"0,1","1,1","1,0","0,0"};
        for (unsigned n = 0; n < 4; ++n) {
            if (n) body += ", ";
            body += image + ".read(uint2(clamp(" + origin + " + int2(" + corners[n] +
                    "), int2(0), " + size + " - 1)), 0u)." + "xyzw"[std::countr_zero(mask)];
        }
        body += ");\n";
    }

    void sample(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out, std::string& body,
                bool wqm, ScalarMemory& sm, auto require) {
        using namespace ShaderRecompiler;
        const bool offset = i.op == RdnaOpcode::ImageGather4LzO;
        const bool gathering = offset || i.op == RdnaOpcode::ImageGather4Lz;
        const bool lz = i.imageSampleFlags == RdnaImageSampleFlagLevelZero;
        const bool lod = i.imageSampleFlags == RdnaImageSampleFlagLod;
        const bool volume = i.imageDimension == RdnaImageDimension::Dim3D;
        const auto image = i.source1.reg, sampler = i.source2.reg;
        const auto mask = i.imageDmask, dst = i.destination.reg;
        const auto opcode = offset ? 0xf15c0000u : gathering ? 0xf11c0000u :
                            lod ? 0xf0900000u : lz ? 0xf09c0000u : 0xf0800000u;
        require(i.family == RdnaInstructionFamily::MIMG && mask &&
                (volume ? !i.imageNsaDwordCount : i.imageDimension == RdnaImageDimension::Dim2D) &&
                (gathering ? (!volume && std::has_single_bit(mask)) : (lz || lod || wqm)) &&
                (i.rawWords[0] & ~0xf02u) == (opcode | (volume ? 16u : 8u)) &&
                !(i.rawWords[1] >> 26) && (image+8 <= sampler || sampler+4 <= image) &&
                dst + i.dataDwordCount <= regs.size());
        const Sample pair{sm.reference(image,8),sm.reference(sampler,4),volume};
        const auto suffix = texture(out,pair,require);
        const auto value = "texel" + std::to_string(i.programCounter);
        // Offset precedes U,V. Explicit LOD follows all coordinates and
        // may itself be non-contiguous in the NSA extension.
        auto arg = [&](unsigned n) {
            return get(address(i,n,2+volume+lod+offset,require),require);
        };
        const auto coords = std::string(volume ? "float3(" : "float2(") +
                "as_type<float>(" + arg(offset) + "), as_type<float>(" + arg(offset+1) + ")" +
                (volume ? ", as_type<float>(" + arg(2) + ")" : "") + ")";
        if (gathering) {
            gather(body,"image"+suffix,coords,offset ? arg(0) : "",value,mask);
        } else {
            const std::string level = lod ? ", level(as_type<float>(" + arg(2+volume) + "))" :
                                      lz ? ", level(0.0f)" : "";
            body += "    float4 " + value + " = image" + suffix + ".sample(state" + suffix +
                    ", " + coords + level + ");\n";
        }
        issue(Kind::sample,require);
        texel(dst,gathering ? 15u : mask,value,[&](unsigned r, auto x){ put(r,std::move(x),require); });
    }

    void finish(PixelStage& out, const PixelRequest& request, std::string& args, auto require) const {
        require(issued == retired && std::ranges::all_of(partial, [](unsigned n){ return !n; }));
        bool linear = false;
        if (request.linked && (out.position || out.m0 != 128)) {
            // Exactly one center pair at v0:v1, optionally followed by position.xy.
            linear = (request.input_enable & 32) != 0;
            const unsigned mask = (linear ? 32u : 2u) | (out.position ? 0x300u : 0u);
            if (request.input_enable != mask || request.input_address != mask)
                throw std::runtime_error("unsupported_pixel_inputs");
        }
        if (smooth_inputs || out.flat_inputs) {
            out.source += "struct ArchivePixelIn {\n";
            for (unsigned a = 0; a < out.varyings.size(); ++a) {
                if (!out.varyings[a]) continue;
                const bool flat = out.flat_inputs & (1u << a);
                unsigned location = a;
                if (request.linked) {
                    const auto route = request.routes[a];
                    location = route & 31;
                    if (request.attributes > 32 || a >= request.attributes ||
                        route != (location | (flat ? 1024u : 0u)) ||
                        (out.varyings[a] & ~request.vertex_masks[location]))
                        throw std::runtime_error("unmatched_varying: invalid pixel interpolation route");
                    for (unsigned prev = 0; prev < a; ++prev)
                        if (out.varyings[prev] && (request.routes[prev] & 31) == location)
                            throw std::runtime_error("duplicate pixel interpolation route");
                }
                out.source += "    float4 attr" + std::to_string(a) + " [[user(locn" +
                              std::to_string(location) + "), " +
                              (flat ? "flat" : linear ? "center_no_perspective" : "center_perspective") + "]];\n";
            }
            out.source += "};\n";
            if (!args.empty()) args += ", ";
            args += "ArchivePixelIn in [[stage_in]]";
        }
        if (out.position) {
            if (!args.empty()) args += ", ";
            args += "float4 position [[position]]";
        }
        textures(out,args);
    }
};
}
