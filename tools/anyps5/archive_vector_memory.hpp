#pragma once
#include "archive_bindings.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <bit>

namespace archive_graphics {
// Both graphics stages use VM_CNT. Partial waits establish issue order
// within a class only. After mixing classes require a full drain.
struct VectorMemory {
    enum class Kind { sample, image, buffer, mixed };
    Kind kind{};
    std::array<unsigned,256> pending{};
    unsigned issued{}, retired{};

    void wait(unsigned remaining) {
        if (issued-retired <= remaining || (remaining && kind == Kind::mixed)) return;
        retired = issued-remaining;
        for (auto& serial : pending) if (serial <= retired) serial = 0;
    }

    void issue(Kind next, auto require) {
        require(issued-retired < 63);
        if (issued == retired) kind = next;
        else if (kind != next) kind = Kind::mixed;
        ++issued;
    }

    static std::string texture(MetalStage& out, Sample pair, auto require) {
        const auto slot = std::ranges::find(out.samples,pair) - out.samples.begin();
        require(slot < 16);
        if (size_t(slot) == out.samples.size()) out.samples.push_back(pair);
        return std::to_string(slot);
    }

    static void textures(const MetalStage& out, std::string& args) {
        for (size_t slot = 0; slot < out.samples.size(); ++slot) {
            if (!args.empty()) args += ", ";
            const auto id = std::to_string(slot);
            const auto& sample = out.samples[slot];
            args += (sample.volume ? "texture3d<float> image" : "texture2d<float> image") +
                    id + " [[texture(" + id + ")]]";
            if (!sample.load) args += ", sampler state" + id + " [[sampler(" + id + ")]]";
        }
    }

    // The first address VGPR is in word 1. NSA supplies each remaining
    // register as one byte. Require zero padding and exactly one extension.
    static unsigned address(const ShaderRecompiler::RdnaInstruction& i, unsigned lane,
                            unsigned count, auto require) {
        require(count >= 2 && count <= 4 && i.imageAddressComponents == count && lane < count &&
                i.imageNsaDwordCount <= 1 && i.wordCount == 2+i.imageNsaDwordCount);
        if (!i.imageNsaDwordCount) return i.source0.reg + lane;
        require(!(i.rawWords[2] >> (8*(count-1))));
        return lane ? i.imageNsaVectorRegisters[lane-1] : i.source0.reg;
    }

    void texel(unsigned dst, unsigned mask, const std::string& value, auto put) {
        for (unsigned lane = 0; lane < 4; ++lane) {
            if (!(mask & (1u << lane))) continue;
            put(dst, "as_type<uint>(" + value + "." + "xyzw"[lane] + ")");
            pending[dst++] = issued;
        }
    }

    void image_load(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                    std::string& body, ScalarMemory& sm, auto get, auto put, auto require) {
        using namespace ShaderRecompiler;
        require(i.family == RdnaInstructionFamily::MIMG &&
                i.imageDimension == RdnaImageDimension::Dim2D && i.imageDmask &&
                (i.rawWords[0] & ~0xf02u) == 0xf0000008u && !(i.rawWords[1] >> 21));
        const auto x = get(address(i,0,2,require)), y = get(address(i,1,2,require));
        const auto id = std::to_string(i.programCounter);
        const auto image = "image" + texture(out, {sm.reference(i.source1.reg,8),{},false,true}, require);
        const auto xy = "xy" + id;
        const auto value = "texel" + id;
        body += "    uint2 " + xy + " = uint2(" + x + ", " + y + ");\n";
        body += "    float4 " + value + " = all(" + xy + " < uint2(" + image +
                ".get_width(), " + image + ".get_height())) ? " + image + ".read(" + xy +
                ", 0u) : float4(0.0f);\n";
        issue(Kind::image,require);
        texel(i.destination.reg,i.imageDmask,value,put);
    }

    void buffer_load(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                     std::string& body, ScalarMemory& sm, auto get, auto put, auto require) {
        using namespace ShaderRecompiler;
        const auto count = i.dataDwordCount, dst = i.destination.reg;
        // Index only, zero inline SOFFSET, aligned immediate byte offset.
        require(i.family == RdnaInstructionFamily::MUBUF && i.wordCount == 2 &&
                (i.rawWords[0] & 0x3f003u) == 0x2000 && (i.rawWords[1] >> 21) == 0x400 &&
                count && count <= 4 && dst+count <= pending.size());
        const bool formatted = i.op == RdnaOpcode::BufferLoadFormatX ||
                               i.op == RdnaOpcode::BufferLoadFormatXyzw;
        const auto source = sm.reference(i.source1.reg,4);
        auto it = std::ranges::find(out.buffers,source,&IndexedBuffer::descriptor);
        const auto id = std::to_string(it-out.buffers.begin());
        if (it == out.buffers.end()) it = out.buffers.insert(it, {source,0,0});
        it->extent = std::max(it->extent,i.memoryOffset+4*count);
        if (formatted) {
            it->formatted_words = std::max(it->formatted_words,count);
            it->formatted_offset = std::max(it->formatted_offset,i.memoryOffset);
        }

        const auto index = get(i.source0.reg);
        const auto shape = "shape" + id;
        const auto name = "word" + std::to_string(i.programCounter) + "_";
        issue(Kind::buffer,require);
        // Evaluate the index before writing a possibly overlapping VDATA.
        // The binder proves stride, in-record extent and 32-bit arithmetic.
        for (unsigned n = 0; n < count; ++n) {
            const auto word = name + std::to_string(n);
            body += "    uint " + word + " = " + index + " < " + shape + ".y ? data" + id +
                    "[" + index + " * " + shape + ".x + " + std::to_string(i.memoryOffset/4+n) +
                    "u] : 0u;\n";
            put(dst+n,word);
            pending[dst+n] = issued;
        }
    }

    // Allocate only after all scalar requests and direct user data are known.
    static void buffers(MetalStage& out, std::string& args, auto require) {
        std::array<bool,31> used{};
        for (auto& read : out.reads) used.at(read.slot) = true;
        if (out.user_words) used.at(out.user_slot) = true;
        auto free_slot = [&] {
            const auto slot = std::ranges::find(used,false)-used.begin();
            require(size_t(slot) < used.size());
            used[slot] = true;
            return unsigned(slot);
        };
        for (size_t n = 0; n < out.buffers.size(); ++n) {
            const auto id = std::to_string(n);
            auto& b = out.buffers[n];
            b.slot = free_slot();
            b.shape_slot = free_slot();
            if (!args.empty()) args += ", ";
            args += "const device uint* data" + id + " [[buffer(" + std::to_string(b.slot) +
                    ")]], constant uint2& shape" + id + " [[buffer(" + std::to_string(b.shape_slot) + ")]]";
        }
    }
};
}
