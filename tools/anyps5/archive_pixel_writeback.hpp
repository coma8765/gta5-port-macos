#pragma once
#include "archive_replay.hpp"
#include "gpu/buffer_view.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <string>

namespace archive_graphics {
// Explicit output of one generated triangle. Its address is a binding
// identity only. Never read, mutate or borrow a captured allocation.
class PixelWriteback {
    const uint64_t address;

    // Keep padding in the image output range. Snapshot storage may be
    // replaced between requests, so compare guest byte intervals.
    unsigned extent() const { return kind == OutputKind::image ? 256 : 4; }

    void disjoint(ps5::gpu::Address start, size_t size) const {
        using namespace ps5::gpu;
        if (!size) return;
        if (size-1 > UINT64_MAX-start)
            throw Error{"range_overflow",0,start,size,"resource"};
        if (start <= address ? address-start < size : start-address < extent())
            throw Error{"output_alias",0,address};
    }
public:
    const OutputKind kind;
    uint32_t value = 0;

    PixelWriteback(const ps5::gpu::SubmissionCapture& capture, uint64_t base, OutputKind output)
        : address(base), kind(output) {
        using namespace ps5::gpu;
        if (capture.origin != Origin::generated || !base || base % extent())
            throw Error{"invalid_output_address",0,base};
        check_resource_range(base,extent());
        for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
            disjoint(b->address,b->words.size()*4);
        for (const auto& r : capture.resources) disjoint(r.address,r.bytes.size());
    }

    // One immutable descriptor, one write, no other memory, EXEC changes,
    // discards or control edges. Completion orders host readback.
    unsigned validate(const ShaderRecompiler::RdnaProgram& program,
                      std::span<const uint32_t> users,
                      std::span<const ps5::gpu::Snapshot> memory) const {
        for (const auto& r : memory) disjoint(r.address,r.data.size());
        using enum ShaderRecompiler::RdnaOpcode;
        using K = ShaderRecompiler::RdnaOperandKind;
        std::optional<unsigned> write;
        std::array<std::optional<uint32_t>,256> values{};
        bool wait = false;
        for (const auto& i : program.instructions) {
            if (wait && i.rawWords[0] != 0xbf8c3f70u)
                throw std::runtime_error("missing counter return wait");
            wait = false;
            if (i.op == SWaitcnt || i.op == Exp || i.op == SEndpgm) continue;
            // Only full-word immediate moves. A subword selection or
            // destination modifier would invalidate the RGBA8 proof.
            if (i.op == VMovB32 && (i.rawWords[0] & 0xfe01fe00u) == 0x7e000200u &&
                ((i.wordCount == 1 && (i.source0.kind == K::IntegerInlineConstant ||
                                       i.source0.kind == K::FloatInlineConstant)) ||
                 (i.wordCount == 2 && (i.rawWords[0] & 511u) == 255 && i.source0.kind == K::LiteralConstant))) {
                values.at(i.destination.reg) = i.source0.value;
                continue;
            }
            // Plain V_CVT_I32_F32 from the generated texel center (+0.5).
            // Track the result before the source VGPR is reused for color.
            if (kind == OutputKind::image && i.op == VCvtI32F32 && i.wordCount == 1 &&
                (i.rawWords[0] & 0xfe01ff00u) == 0x7e001100u &&
                i.source0.kind == K::VectorRegister && values.at(i.source0.reg) == 0x3f000000u) {
                values.at(i.destination.reg) = 0;
                continue;
            }
            if (write || i.wordCount != 2 || !i.unsupportedReason.empty())
                throw std::runtime_error("unsupported output program");
            const auto first = i.rawWords[0], binding = i.rawWords[1] >> 16;
            if (kind != OutputKind::image) {
                // Only SRSRC may vary above VADDR/VDATA. Require inline
                // zero SOFFSET and the complete group in this draw's bank.
                const unsigned base = (binding & 31u) * 4;
                if ((binding & ~31u) != 0x8000u || i.source1.kind != K::ScalarRegister ||
                    i.source1.reg != base || users.size() > 32 || base + 4 > users.size())
                    throw std::runtime_error("unsupported output binding");
                const auto view = ps5::gpu::describe_buffer(users.subspan(base,4),1);
                if (view.address != address || view.stride != 4 || view.records != 1)
                    throw std::runtime_error("buffer binding mismatch");
            }
            if (kind == OutputKind::counter && i.op == BufferAtomicAdd &&
                first == (i.glc ? 0xe0c86000u : 0xe0c82000u)) {
                wait = i.glc;
            } else if (kind == OutputKind::image && i.op == ImageStore && first == 0xf0200f08u) {
                // SRSRC counts groups of four, but a 2D T# consumes eight words.
                const unsigned base = (binding & 31u) * 4;
                if ((binding & ~31u) || i.source1.kind != K::ScalarRegister || i.source1.reg != base ||
                    users.size() > 32 || base + 8 > users.size())
                    throw std::runtime_error("unsupported image binding");
                // Linear 1x1 RGBA8Unorm, identity channels, one mip, pitch 64.
                const uint32_t expected[]{uint32_t(address >> 8),uint32_t(address >> 40) | (56u << 20),
                                          1u << 31,0x90000fac,63,0,0,0};
                if (!std::ranges::equal(users.subspan(base,8),expected))
                    throw std::runtime_error("image binding mismatch");
                const unsigned xy = i.source0.reg, rgba = i.destination.reg;
                if (xy > 254 || rgba > 252 || values[xy] != 0 || values[xy+1] != 0)
                    throw std::runtime_error("unsupported image registers or coordinates");
                for (unsigned c = 0; c < 4; ++c)
                    if (values[rgba+c] != 0 && values[rgba+c] != 0x3f800000u)
                        throw std::runtime_error("unsupported RGBA8 value");
            } else if (kind != OutputKind::buffer || i.op != BufferStoreFormatX ||
                       first != 0xe0102000u) {
                throw std::runtime_error("unsupported output instruction");
            }
            write = i.programCounter;
        }
        if (!write || wait) throw std::runtime_error("incomplete output program");
        return *write;
    }

    std::string argument() const {
        if (kind == OutputKind::image) return "texture2d<float, access::write> destination [[texture(0)]]";
        if (kind == OutputKind::buffer) return "device uint* destination [[buffer(0)]]";
        return "device atomic_uint* counter [[buffer(0)]]";
    }

    void emit(const ShaderRecompiler::RdnaInstruction& i, auto& inputs, std::string& body, auto require) const {
        const auto address_reg = i.source0.reg, data = i.destination.reg;
        if (kind != OutputKind::image) require(inputs.zero_offsets.contains(inputs.get(address_reg,require)));
        const auto x = inputs.get(data,require);
        const std::string covered = "    if (!simd_is_helper_thread()) ";
        if (kind == OutputKind::image) {
            const auto u = inputs.get(address_reg,require), v = inputs.get(address_reg+1,require);
            body += covered + "destination.write(as_type<float4>(uint4(" + x;
            for (unsigned c = 1; c < 4; ++c) body += ", " + inputs.get(data+c,require);
            body += ")), uint2(" + u + ", " + v + "));\n";
        } else if (kind == OutputKind::buffer) {
            body += covered + "destination[0] = " + x + ";\n";
        } else {
            if (i.glc) body += "    uint old_count = " + x + ";\n";
            body += covered;
            if (i.glc) body += "old_count = ";
            body += "atomic_fetch_add_explicit(counter, " + x + ", memory_order_relaxed);\n";
            if (i.glc) inputs.put(data,"old_count",require);
        }
    }
};
}
