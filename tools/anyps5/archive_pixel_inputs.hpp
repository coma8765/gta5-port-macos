#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <array>
#include <bit>
#include <string>

namespace archive_graphics {
// Pixel ABI: I,J initially occupy v0,v1. P1 is only meaningful as the
// reaching definition of a matching P2. P0 requires verified flat routing.
// The caller checks the vertex masks, interpolation mode and primitive order.
struct PixelInputs {
    std::array<std::string,256> regs{};
    std::array<unsigned,256> partial{};
    std::array<unsigned,256> pending{};
    unsigned issued{}, retired{};
    bool interpolated{};

    // Only homogeneous MIMG reads enter this counter. A partial wait can
    // release older reads while later texture destinations remain pending.
    void wait(unsigned remaining) {
        if (issued-retired <= remaining) return;
        retired = issued-remaining;
        for (auto& serial : pending) if (serial <= retired) serial = 0;
    }

    std::string get(unsigned r, auto require) const {
        require(r < regs.size() && !pending[r] && !partial[r] && !regs[r].empty());
        return regs[r];
    }

    void put(unsigned r, std::string value, auto require) {
        require(r < regs.size() && !partial[r] && !pending[r]);
        regs[r] = std::move(value);
    }

    void interpolate(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out, auto require) {
        using namespace ShaderRecompiler;
        const auto reg = i.destination.reg, attr = i.source1.value, lane = i.source2.value;
        const auto id = 1 + 4*attr + lane;
        require(i.family == RdnaInstructionFamily::VINTRP && attr < out.varyings.size() &&
                lane < 4 && reg < regs.size() && !pending[reg] && out.m0 != 128);
        const bool flat = i.op == RdnaOpcode::VInterpMovF32;
        require(!interpolated || out.flat == flat);
        interpolated = true;
        out.flat = flat;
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

    void sample(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out, std::string& body,
                bool wqm, auto& sm, auto require) {
        using namespace ShaderRecompiler;
        const bool lz = i.imageSampleFlags == RdnaImageSampleFlagLevelZero;
        const bool lod = i.imageSampleFlags == RdnaImageSampleFlagLod;
        const bool nsa = i.imageNsaDwordCount == 1;
        const bool volume = i.imageDimension == RdnaImageDimension::Dim3D;
        const auto image = i.source1.reg, sampler = i.source2.reg;
        const auto mask = i.imageDmask, dst = i.destination.reg, uv = i.source0.reg;
        // A non-sequential address (NSA) extension stores V in its low byte.
        // Explicit LOD uses a third contiguous VGPR, never an implicit derivative.
        // Remember the reaching definition before later scalar register reuse.
        const auto opcode = (lod ? 0xf0900000u : lz ? 0xf09c0000u : 0xf0800000u) |
                            (volume ? 16u : 8u);
        require(issued-retired < 63 && (lz || lod || wqm) && mask &&
                i.wordCount == 2u+nsa && (!nsa || (!volume && !lod && i.rawWords[2] <= 255)) &&
                (i.rawWords[0] & ~0xf00u) == (opcode | (nsa ? 2u : 0u)) &&
                !(i.rawWords[1] >> 26) &&
                (image+8 <= sampler || sampler+4 <= image) &&
                dst + std::popcount(mask) <= regs.size());
        const Sample pair{sm.reference(image,8),sm.reference(sampler,4),volume};
        const auto slot = std::ranges::find(out.samples,pair) - out.samples.begin();
        require(slot < 16);
        if (size_t(slot) == out.samples.size()) out.samples.push_back(pair);
        const auto suffix = std::to_string(slot);
        ++issued;
        const auto value = "texel" + std::to_string(i.programCounter);
        const auto v = nsa ? i.imageNsaVectorRegisters[0] : uv+1;
        const std::string level = lod ? ", level(as_type<float>(" + get(uv+2+volume,require) + "))" :
                                  lz ? ", level(0.0f)" : "";
        const auto depth = volume ? ", as_type<float>(" + get(uv+2,require) + ")" : "";
        body += "    float4 " + value + " = image" + suffix + ".sample(state" + suffix +
                (volume ? ", float3(" : ", float2(") + "as_type<float>(" +
                get(uv,require) + "), as_type<float>(" + get(v,require) + ")" + depth + ")" + level + ");\n";
        unsigned next = dst;
        for (unsigned lane = 0; lane < 4; ++lane) {
            if (!(mask & (1u << lane))) continue;
            put(next, "as_type<uint>(" + value + "." + "xyzw"[lane] + ")", require);
            pending[next++] = issued;
        }

    }

    void finish(MetalStage& out, std::string& args, auto require) const {
        require(issued == retired && std::ranges::all_of(partial, [](unsigned n){ return !n; }));
        if (interpolated) {
            out.source += "struct ArchivePixelIn {\n";
            for (unsigned a = 0; a < out.varyings.size(); ++a) {
                if (!out.varyings[a]) continue;
                const auto id = std::to_string(a);
                out.source += "    float4 attr" + id + " [[user(locn" + id +
                              (out.flat ? "), flat]];\n" : "), center_perspective]];\n");
            }
            out.source += "};\n";
            if (!args.empty()) args += ", ";
            args += "ArchivePixelIn in [[stage_in]]";
        }
        if (out.position) {
            if (!args.empty()) args += ", ";
            args += "float4 position [[position]]";
        }
        for (size_t slot = 0; slot < out.samples.size(); ++slot) {
            if (!args.empty()) args += ", ";
            const auto id = std::to_string(slot);
            args += (out.samples[slot].volume ? "texture3d<float> image" : "texture2d<float> image") +
                    id + " [[texture(" + id + ")]], sampler state" +
                    id + " [[sampler(" + id + ")]]";
        }
    }
};
}
