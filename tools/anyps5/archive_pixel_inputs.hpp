#pragma once
#include "archive_vector_memory.hpp"
#include "archive_pixel_exports.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>
#include <bit>
#include <string>

namespace archive_graphics {
// P1 must reach a matching P2. P0 requires verified flat routing.
// Linked requests validate vertex masks and interpolation routes. The caller owns primitive order.
struct PixelInputs : VectorMemory {
    std::array<std::string,256> regs{};
    std::array<unsigned,256> partial{};
    std::array<unsigned,256> partial_region{};
    std::array<unsigned,256> packed{}; // reaching 16-bit conversion, cleared by every other write
    unsigned smooth_inputs{};
    unsigned center = 256, allocated{};
    std::array<char,256> position{};

    explicit PixelInputs(const PixelRequest& request) {
        // Raw analysis retains the archive's center + XY profile. Additional
        // components require draw state. Disabled address slots still count.
        const unsigned address = request.linked ? request.input_address : 0x302u;
        const unsigned enabled = request.linked ? request.input_enable : 0x302u;
        if ((enabled & ~address) || (address >> 16))
            throw std::runtime_error("unsupported_pixel_inputs");

        // AnyPS5 7251c7a PixelInputVgprCount, in SPI_PS_INPUT_ADDR order.
        // The archive decoder target does not depend on Recompiler.hpp.
        constexpr unsigned widths[]{2,2,2,3,2,2,2,1,1,1,1,1,1,1,1,1};
        for (unsigned n = 0; n < std::size(widths); ++n) {
            const auto bit = 1u << n;
            if (!(address & bit)) continue;
            if (enabled & bit) {
                if (n == 1 || n == 5) {
                    if (center != 256) throw std::runtime_error("unsupported_pixel_inputs");
                    center = allocated;
                }
                if (n >= 8 && n <= 10) position[allocated] = "xyz"[n-8];
            }
            allocated += widths[n];
        }
    }

    std::string get(unsigned r, auto require) const {
        require(r < regs.size() && !pending[r] && !partial[r] && !regs[r].empty());
        return regs[r];
    }

    void put(unsigned r, std::string value, auto require) {
        require(r < regs.size() && !partial[r] && !pending[r]);
        packed[r] = 0;
        regs[r] = std::move(value);
    }

    void interpolate(const ShaderRecompiler::RdnaInstruction& i, PixelStageBuilder& out, unsigned region, auto require) {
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
            require(i.source0.reg == center && regs[center].empty() && !partial[center] &&
                    reg != center+1 && !partial[reg]);
            partial[reg] = id;
            partial_region[reg] = region;
            return;
        } else {
            require(i.source0.reg == center+1 && regs[center+1].empty() && !partial[center+1] && partial[reg] == id);
            // P1 and P2 must execute under the very same guard.
            require(partial_region[reg] == region);
            partial[reg] = 0;
        }
        out.varyings[attr] |= 1u << lane;
        put(reg, "as_type<uint>(in.attr" + std::to_string(attr) + "." + "xyzw"[lane] + ")", require);
    }

    // The archive binding accepts only normalized clamp-to-edge, single
    // level RGBA8. Gather returns four neighbours of one channel in the
    // pinned frontend's order, irrespective of the sampler's min/mag filter.
    static void base_texels(std::string& body, const std::string& image, const std::string& uv,
                            const std::string& offset, const std::string& value, unsigned mask,
                            bool gathering, const std::string& active) {
        const auto size = value + "Size", origin = value + "Origin";
        body += "    int2 " + size + " = int2(" + image + ".get_width(), " + image + ".get_height());\n";
        body += "    int2 " + origin + " = int2(clamp(floor(" + uv + " * float2(" + size +
                ")" + (gathering ? " - 0.5f" : "") + "), float2(-64.0f), float2(" + size + ") + 64.0f));\n";
        if (!offset.empty()) {
            // Sign-extend the low six bits of each of the first two bytes.
            body += "    " + origin + " += int2((uint2(" + offset + ", " + offset +
                    " >> 8u) & 63u) ^ 32u) - 32;\n";
        }
        // The binder requires nearest XY. Apply the signed displacement in
        // integer texels before clamping, without rounding a UV adjustment.
        if (!gathering) {
            auto read = image + ".read(uint2(clamp(" + origin + ", int2(0), " + size + " - 1)), 0u)";
            if (!active.empty()) read = "(" + active + ") ? " + read + " : float4(0.0f)";
            body += "    float4 " + value + " = " + read + ";\n";
            return;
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
                bool wqm, ScalarMemory& sm, auto require, const std::string& active = {}) {
        using namespace ShaderRecompiler;
        const bool sample_offset = i.op == RdnaOpcode::ImageSampleLzO;
        const bool offset = sample_offset || i.op == RdnaOpcode::ImageGather4LzO;
        const bool gathering = i.op == RdnaOpcode::ImageGather4LzO || i.op == RdnaOpcode::ImageGather4Lz;
        const bool lz = i.imageSampleFlags == (RdnaImageSampleFlagLevelZero |
                                              (sample_offset ? RdnaImageSampleFlagOffset : 0u));
        const bool lod = i.imageSampleFlags == RdnaImageSampleFlagLod;
        const bool bias = i.imageSampleFlags == RdnaImageSampleFlagBias;
        const bool volume = i.imageDimension == RdnaImageDimension::Dim3D;
        const auto image = i.source1.reg, sampler = i.source2.reg;
        const auto mask = i.imageDmask, dst = i.destination.reg;
        if (i.imageDimension == RdnaImageDimension::Dim2DArray)
            unsupported(i,"unsupported array or cube sampling");
        // Bias adjusts an implicit derivative. A per-lane select around
        // the sample would lose helper participation.
        if (bias) require(i.op == RdnaOpcode::ImageSample && !volume && active.empty());
        if (!active.empty()) require(!gathering && (lz || lod || wqm));
        if ((sample_offset && (volume || !lz)) || (!offset && (i.imageSampleFlags & RdnaImageSampleFlagOffset)))
            unsupported(i,"unsupported offset sample mode");
        if (!gathering && !lz && !lod && !wqm) unsupported(i,"implicit derivatives require whole-quad mode");
        const auto opcode = sample_offset ? 0xf0dc0000u : offset ? 0xf15c0000u : gathering ? 0xf11c0000u :
                            bias ? 0xf0940000u : lod ? 0xf0900000u : lz ? 0xf09c0000u : 0xf0800000u;
        require(i.family == RdnaInstructionFamily::MIMG && mask &&
                (volume || i.imageDimension == RdnaImageDimension::Dim2D) &&
                (gathering ? (!volume && std::has_single_bit(mask)) : (lz || lod || wqm)) &&
                (i.rawWords[0] & ~0xf02u) == (opcode | (volume ? 16u : 8u)) &&
                !(i.rawWords[1] >> 26) && (image+8 <= sampler || sampler+4 <= image) &&
                dst + i.dataDwordCount <= regs.size());
        Sample pair{{},{},volume};
        try {
            pair.image = sm.reference(image,8);
        } catch (const ScalarMemory::DataflowError&) {
            unsupported(i,"unresolved or modified image descriptor");
        }
        try {
            pair.sampler = sm.composed(sampler,true);
        } catch (const ScalarMemory::DataflowError&) {
            unsupported(i,"unresolved or modified sampler descriptor");
        }
        const auto suffix = texture(out,pair,require);
        const auto value = "texel" + std::to_string(i.programCounter);
        // Bias or offset precedes U,V. Explicit LOD follows all coordinates and
        // may itself be non-contiguous in the NSA extension.
        const unsigned first = offset || bias;
        auto arg = [&](unsigned n) {
            return get(address(i,n,2+volume+lod+first,require),require);
        };
        const auto coords = std::string(volume ? "float3(" : "float2(") +
                "as_type<float>(" + arg(first) + "), as_type<float>(" + arg(first+1) + ")" +
                (volume ? ", as_type<float>(" + arg(2) + ")" : "") + ")";
        if (gathering || sample_offset) {
            base_texels(body,"image"+suffix,coords,offset ? arg(0) : "",value,mask,gathering,active);
        } else {
            const std::string level = lod ? ", level(as_type<float>(" + arg(2+volume) + "))" :
                                      bias ? ", bias(as_type<float>(" + arg(0) + "))" :
                                      lz ? ", level(0.0f)" : "";
            auto read = "image" + suffix + ".sample(state" + suffix + ", " + coords + level + ")";
            if (!active.empty()) read = "(" + active + ") ? " + read + " : float4(0.0f)";
            body += "    float4 " + value + " = " + read + ";\n";
        }
        issue(require);
        texel(dst,gathering ? 15u : mask,value,[&](unsigned r, auto x){ put(r,std::move(x),require); });
    }

    void finish(PixelStageBuilder& out, const PixelRequest& request, std::string& args, auto require) const {
        require(issued == retired && std::ranges::all_of(partial, [](unsigned n){ return !n; }));
        const bool linear = request.linked && (request.input_enable & 32u);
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
