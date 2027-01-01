#pragma once
#include "archive_bindings.hpp"
#include "archive_multisample.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <bit>
#include <unordered_set>
#include <vector>

namespace archive_graphics {
// AMD RDNA 2 ISA, S_WAITCNT, PDF p. 37. All supported VMEM reads,
// including MIMG and MUBUF, retire VM_CNT in issue order. Individual
// VGPR writes may arrive earlier. No store or atomic is tracked here.
struct ReadQueue {
    std::array<unsigned,256> pending{};
    unsigned issued{}, retired{};

    void wait(unsigned remaining) {
        if (issued-retired <= remaining) return;
        retired = issued-remaining;
        for (auto& serial : pending) if (serial <= retired) serial = 0;
    }

    void issue(auto require) {
        require(issued-retired < 63);
        ++issued;
    }
};

struct VectorMemory : ReadQueue {
    // Key facts by immutable emitted value. Reusing a VGPR, merging
    // different definitions or entering a loop with a carried value
    // produces a different name and cannot inherit a proof.
    std::unordered_set<std::string> aligned_64, zero_offsets, vertex_bytes;

    struct Split {
        ReadQueue entry;
        unsigned first_retired{};
    };
    std::vector<Split> skipped;

    void guard(size_t depth, auto require) {
        require(depth <= 32);
        while (skipped.size() > depth) {
            const auto& split = skipped.back();
            // Local issues must have finished before selecting results.
            // Only the common retired prefix survives both alternatives.
            require(issued == split.entry.issued || issued == retired);
            const unsigned common = std::min(retired,split.first_retired);
            static_cast<ReadQueue&>(*this) = split.entry;
            if (common > retired) wait(issued-common);
            skipped.pop_back();
        }
        while (skipped.size() < depth) skipped.push_back({*this});
    }

    void alternate(size_t depth, auto require) {
        guard(depth,require);
        require(depth != 0);
        auto& split = skipped.back();
        require(issued == split.entry.issued || issued == retired);
        split.first_retired = std::min(retired,split.entry.issued);
        static_cast<ReadQueue&>(*this) = split.entry;
    }

    // Third or final fallthrough of a direct x4 VCCZ chain. Admission
    // check only. The ordinary SWaitcnt handler retires the current edge,
    // alternate() restores its bypass and guard() intersects retirements.
    bool third_vote_wait(const ShaderRecompiler::RdnaProgram& program,
                         const ShaderRecompiler::RdnaInstruction& i,
                         const auto& guards, unsigned no_restore, const auto& vgpr) const {
        using enum ShaderRecompiler::RdnaOpcode;
        const auto depth = guards.size();
        if (i.op != SWaitcnt || i.wordCount != 1 || i.rawWords[0] != 0xbf8c3f70u ||
            (depth != 3 && depth != 4) || skipped.size() != depth || issued != retired+1)
            return false;
        const auto& outer = guards.front();
        const auto& current = guards.back();
        const auto& read = outer.target_read;
        if (!outer.alternate_start || outer.alternate_start != read.start ||
            !read.nested(program,read.start+40) || current.alternate_start) return false;

        // The third branch jumps over a fallthrough to its alternate.
        // The fourth skips directly to the common join. For this terminal
        // VCCZ the branch handler checks uniform VCC but saves only the
        // condition (LaneMask{bit}). Require its exact reaching vote below.
        if (depth == 3) {
            if (!current.mask.uniform || current.alternate_end != outer.target) return false;
        } else if (current.alternate_end || current.target != outer.target) return false;

        // nested() proves the retired payload comparisons and second VCCZ.
        // Follow each taken edge to EXEC & payload[2], then payload[3].
        // Each pair was checked as uniform by nested_vote. No instruction
        // may intervene between that intersection, VCCZ and the VM drain.
        auto at = [&](unsigned pc) { return FindInstructionAtProgramCounter(program,pc); };
        const auto* branch = at(read.start+36);
        for (unsigned n = 1; n+1 < depth; ++n) {
            const auto& edge = guards[n];
            const auto start = edge.alternate_start;
            if (!start || !edge.clobbers_vcc || !edge.clobbers_scc ||
                !branch || branch->branchTarget != start) return false;
            const auto* drain = at(branch->programCounter+4);
            const auto* vote = at(start);
            const unsigned pair = read.data + 2*(n-1);
            if (!drain || drain->op != SWaitcnt || drain->wordCount != 1 ||
                drain->rawWords[0] != 0xbf8c3f70u ||
                !vote || vote->op != SAndB64 || vote->wordCount != 1 ||
                vote->rawWords[0] != (0x87ea007eu | (pair << 8))) return false;
            branch = at(start+4);
            if (!branch || branch->op != SCbranchVccz || branch->wordCount != 1) return false;
        }
        if (branch->branchTarget != current.target || branch->programCounter+4 != i.programCounter)
            return false;

        // All preceding fallthroughs retired this read. Each taken
        // edge must have restored its exact serial and destination set.
        for (unsigned n = 0; n < depth; ++n) {
            const auto& g = guards[n];
            const auto& split = skipped[n];
            if (g.mask.condition.empty() || g.restore != no_restore ||
                split.entry.issued != issued || split.entry.retired != retired ||
                split.entry.pending != pending) return false;
            if (n+1 < depth && (!g.mask.uniform || g.target != outer.target ||
                                split.first_retired != issued)) return false;
        }
        unsigned words = 0, first = 0;
        for (unsigned n = 0; n < pending.size(); ++n) {
            if (!pending[n]) continue;
            if (!words) first = n;
            if (pending[n] != issued || n != first+words || vgpr[n].empty() ||
                vgpr[n] != current.before[n]) return false;
            ++words;
        }
        return words == 4;
    }

    [[noreturn]] static void unsupported(const ShaderRecompiler::RdnaInstruction& i, const char* reason) {
        throw std::runtime_error(std::string(reason) + " at byte " + std::to_string(i.programCounter));
    }

    // An empty EXEC suppresses vector stores and the atomic return even
    // without a branch. Admit only index-only buffer ops with zero offset
    // and a full, unmodified 2D image store. No snapshot can authorize
    // even one active writer, including a non-returning atomic.
    static bool masked_write(const ShaderRecompiler::RdnaInstruction& i, bool empty_exec) {
        using enum ShaderRecompiler::RdnaOpcode;
        const auto first = i.rawWords[0], second = i.rawWords[1];
        const bool suppressed = empty_exec && i.wordCount == 2 && i.unsupportedReason.empty();
        const bool indexed = suppressed && (second & 0xffe00000u) == 0x80000000u;
        switch (i.op) {
        case BufferAtomicAdd:
            if (indexed && (first == 0xe0c82000u || first == 0xe0c86000u)) return true;
            unsupported(i,"unproven writable buffer and atomic ordering");
        case BufferStoreFormatX:
            if (indexed && first == 0xe0102000u) return true;
            unsupported(i,"unproven writable formatted buffer and store ordering");
        case ImageStore:
            if (suppressed && first == 0xf0200f08u && !(second >> 21)) return true;
            unsupported(i,"unproven writable image and store ordering");
        default: return false;
        }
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

    void image_dimensions(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                          ScalarMemory& sm, auto put, auto require) {
        using namespace ShaderRecompiler;
        // Plain 2D GET_RESINFO, X/Y only. Use the samplerless load
        // binding so resolve_image_load checks the actual single-level view.
        require(i.family == RdnaInstructionFamily::MIMG && i.wordCount == 2 &&
                i.imageDimension == RdnaImageDimension::Dim2D && i.imageAddressComponents == 1 &&
                (i.rawWords[0] & ~0x300u) == 0xf0380008u && i.imageDmask &&
                !(i.rawWords[1] >> 21) && i.destination.reg+i.dataDwordCount <= pending.size());
        const auto image = "image" + texture(out,{sm.reference(i.source1.reg,8),{},false,true},require);
        issue(require);
        unsigned dst = i.destination.reg;
        for (unsigned lane = 0; lane < 2; ++lane) {
            if (!(i.imageDmask & (1u << lane))) continue;
            put(dst,image + (lane ? ".get_height(0u)" : ".get_width(0u)"));
            pending[dst++] = issued;
        }
    }

    static MultisampleLoad multisample_load(const ShaderRecompiler::RdnaInstruction& i,
                                             ScalarMemory& sm, auto require) {
        using namespace ShaderRecompiler;
        require(i.family == RdnaInstructionFamily::MIMG && i.op == RdnaOpcode::ImageLoad &&
                i.imageDimension == RdnaImageDimension::Dim2DMsaa && i.imageDmask && i.imageDmask <= 15 &&
                i.rawWords[0] == (0xf0000030u | (i.imageDmask << 8) | (i.imageNsaDwordCount << 1)) &&
                !(i.rawWords[1] >> 21) && i.dataDwordCount == unsigned(std::popcount(i.imageDmask)) &&
                i.destination.reg + i.dataDwordCount <= 256);
        const auto image = sm.reference(i.source1.reg,8);
        require(image.load == -1);
        const auto sample = address(i,2,3,require);
        require(sample < 256);
        return {image,address(i,0,3,require),address(i,1,3,require),sample,i.imageDmask};
    }

    void image_load(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                    std::string& body, ScalarMemory& sm, auto get, auto put, auto require,
                    const std::string& active = {}) {
        using namespace ShaderRecompiler;
        if (i.imageDimension == RdnaImageDimension::Dim2DMsaa) {
            const auto load = multisample_load(i,sm,require);
            get(load.x_reg);
            get(load.y_reg);
            get(load.sample_reg);
            // Static translation has no verified draw surface or selector bound.
            unsupported(i,"unsupported multisample image load");
        }
        const bool volume = i.imageDimension == RdnaImageDimension::Dim3D;
        const unsigned dims = volume ? 3u : 2u;
        require(i.family == RdnaInstructionFamily::MIMG &&
                (volume || i.imageDimension == RdnaImageDimension::Dim2D) && i.imageDmask &&
                (i.rawWords[0] & ~0xf02u) == (volume ? 0xf0000010u : 0xf0000008u) &&
                !(i.rawWords[1] >> 21) && i.destination.reg+i.dataDwordCount <= pending.size());
        const auto x = get(address(i,0,dims,require)), y = get(address(i,1,dims,require));
        const auto id = std::to_string(i.programCounter);
        const auto image = "image" + texture(out, {sm.reference(i.source1.reg,8),{},volume,true}, require);
        const auto xy = "xy" + id;
        const auto value = "texel" + id;
        const std::string type = volume ? "uint3" : "uint2";
        const auto z = volume ? ", " + get(address(i,2,dims,require)) : "";
        const auto depth = volume ? ", " + image + ".get_depth()" : "";
        body += "    " + type + " " + xy + " = " + type + "(" + x + ", " + y + z + ");\n";
        const auto enabled = active.empty() ? "" : "(" + active + ") && ";
        body += "    float4 " + value + " = " + enabled + "all(" + xy + " < " + type + "(" + image +
                ".get_width(), " + image + ".get_height()" + depth + ")) ? " + image + ".read(" + xy +
                ", 0u) : float4(0.0f);\n";
        issue(require);
        texel(i.destination.reg,i.imageDmask,value,put);
    }

    // Vertex requests have no implicit derivatives. Accept only an explicit
    // level or encoded level zero. Volume samples require level zero and RGB.
    void vertex_sample(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                       std::string& body, ScalarMemory& sm, auto get, auto put, auto require) {
        using namespace ShaderRecompiler;
        const bool lod = i.imageSampleFlags == RdnaImageSampleFlagLod;
        const unsigned image = i.source1.reg, sampler = i.source2.reg;
        const bool volume = i.imageDimension == RdnaImageDimension::Dim3D;
        const bool zero = i.imageSampleFlags == RdnaImageSampleFlagLevelZero;
        const bool planar = i.imageDimension == RdnaImageDimension::Dim2D;
        require(i.family == RdnaInstructionFamily::MIMG &&
                ((volume && zero && i.rawWords[0] == 0xf09c0710u && i.dataDwordCount == 3) ||
                 (planar && (lod || zero) &&
                  (i.rawWords[0] & ~0xf02u) == (lod ? 0xf0900008u : 0xf09c0008u))) &&
                !(i.rawWords[1] >> 26) && i.imageDmask && i.destination.reg+i.dataDwordCount <= pending.size() &&
                (image+8 <= sampler || sampler+4 <= image));
        const auto slot = texture(out,{sm.reference(image,8),sm.composed(sampler,true),volume},require);
        auto arg = [&](unsigned n) {
            return "as_type<float>(" + get(address(i,n,2+volume+lod,require)) + ")";
        };
        const auto coords = std::string(volume ? "float3(" : "float2(") + arg(0) + ", " + arg(1) +
                            (volume ? ", " + arg(2) : "") + ")";
        const auto level = lod ? arg(2) : "0.0f";
        const auto value = "texel" + std::to_string(i.programCounter);
        body += "    float4 " + value + " = image" + slot + ".sample(state" + slot +
                ", " + coords + ", level(" + level + "));\n";
        issue(require);
        texel(i.destination.reg,i.imageDmask,value,put);
    }

    void buffer_load(const ShaderRecompiler::RdnaInstruction& i, MetalStage& out,
                     std::string& body, ScalarMemory& sm, auto get, auto put, auto require,
                     const std::string& active = {}, bool paired_x = false) {
        using namespace ShaderRecompiler;
        const auto count = i.dataDwordCount, dst = i.destination.reg;
        // Bind any proven scalar offset against the current snapshot.
        require(i.wordCount == 2 && count && count <= 4 && dst+count <= pending.size());
        TypedFormat typed = TypedFormat::none;
        const bool wide = i.op == RdnaOpcode::TbufferLoadFormatXy ||
                          i.op == RdnaOpcode::TbufferLoadFormatXyz ||
                          i.op == RdnaOpcode::TbufferLoadFormatXyzw;
        const bool bytes = wide && i.offen && !i.idxen;
        if (bytes) {
            if (!vertex_bytes.contains(get(i.source0.reg)))
                unsupported(i,"unproven typed buffer byte offset");
            require(i.family == RdnaInstructionFamily::MTBUF &&
                    i.op == RdnaOpcode::TbufferLoadFormatXy && count == 2 &&
                    (i.rawWords[0] & 0xfffff003u) == 0xea011000u &&
                    (i.rawWords[1] & 0xffe00000u) == 0x80000000u);
            typed = TypedFormat::float_xy;
        } else if (i.op == RdnaOpcode::TbufferLoadFormatX) {
            typed = TypedFormat::float_x;
            // RDNA 2 MTBUF format 22 (32_FLOAT). Preserve the float bits.
            // One aligned word with IDXEN, no SOFFSET, cache flags or TFE.
            require(i.family == RdnaInstructionFamily::MTBUF && count == 1 &&
                    (i.rawWords[0] & 0xfffff003u) == 0xe8b02000u &&
                    (i.rawWords[1] & 0xffe00000u) == 0x80000000u);
        } else if (wide) {
            // IDXEN + OFFEN reads the offset from VADDR+1. Only discard
            // it after checking readiness and proving zero for this value.
            if (i.offen && (!i.idxen || !zero_offsets.contains(get(i.source0.reg+1))))
                unsupported(i,"unproven typed buffer byte offset");
            // Formats 64 and 77 preserve the leading float words. Bind
            // the complete identity view even for a partial float4 read.
            const bool pair = (i.rawWords[0] & 0xfffff003u) == 0xea013000u;
            typed = pair ? TypedFormat::float_xy : TypedFormat::float_xyzw;
            const unsigned lanes = i.op == RdnaOpcode::TbufferLoadFormatXy ? 2 :
                                   i.op == RdnaOpcode::TbufferLoadFormatXyz ? 3 : 4;
            const auto expected = (pair ? 0xea002000u : 0xea682000u) |
                                  ((lanes-1) << 16) | (i.offen ? 0x1000u : 0u);
            require(i.family == RdnaInstructionFamily::MTBUF && count == lanes &&
                    (i.rawWords[0] & 0xfffff003u) == expected &&
                    (i.rawWords[1] & 0xffe00000u) == 0x80000000u);
        } else {
            require(i.family == RdnaInstructionFamily::MUBUF &&
                    (i.rawWords[0] & 0x3f003u) == 0x2000 && !(i.rawWords[1] & 0x00e00000u));
        }
        const bool formatted = i.op == RdnaOpcode::BufferLoadFormatX ||
                               i.op == RdnaOpcode::BufferLoadFormatXy ||
                               i.op == RdnaOpcode::BufferLoadFormatXyz ||
                               i.op == RdnaOpcode::BufferLoadFormatXyzw;
        ScalarOffset offset;
        if ((i.rawWords[1] >> 24) != 128) {
            require(formatted);
            using K = RdnaOperandKind;
            const bool vcc = i.source2.kind == K::VccLo || i.source2.kind == K::VccHi;
            require(i.source2.kind == K::ScalarRegister || vcc);
            try {
                offset = sm.defined_value(i.rawWords[1] >> 24);
            } catch (const ScalarMemory::DataflowError&) {
                unsupported(i,vcc ? "unproven formatted buffer VCC offset" : "unproven formatted buffer scalar offset");
            }
        }
        auto source = bytes ? sm.program_xy(i.source1.reg) :
                      formatted && !paired_x ? sm.composed(i.source1.reg) : sm.reference(i.source1.reg,4);
        if (paired_x) {
            // Each arm has a distinct retired definition. Share one indexed
            // view only for identical raw x4 reads of the same user table.
            require(i.op == RdnaOpcode::BufferLoadFormatX && count == 1 && !active.empty());
            require(source.load >= 0 && !source.word);
            const auto& r = out.reads.at(source.load);
            require(r.raw && r.parent == -1 && r.bytes == 16 && !r.soffset && !r.program);
            for (int n = 0; n < source.load; ++n) {
                const auto& other = out.reads[n];
                if (other.slot == r.slot && other.sgpr == r.sgpr && other.offset == r.offset &&
                    other.raw && other.parent == -1 && other.bytes == r.bytes && !other.soffset && !other.program) {
                    source.load = n;
                    break;
                }
            }
        }
        auto it = std::ranges::find_if(out.buffers,[&](const auto& b) {
            return b.descriptor == source && b.base_offset == offset && b.typed == typed;
        });
        const auto id = std::to_string(it-out.buffers.begin());
        if (it == out.buffers.end()) {
            it = out.buffers.insert(it,{source,0,0});
            it->base_offset = std::move(offset);
            it->typed = typed;
        }
        it->extent = std::max(it->extent,i.memoryOffset+4*count);
        if (formatted || wide) {
            it->formatted_words = std::max(it->formatted_words,count);
            it->formatted_offset = std::max(it->formatted_offset,i.memoryOffset);
        }

        const auto index = get(i.source0.reg);
        const auto shape = "shape" + id;
        const auto name = "word" + std::to_string(i.programCounter) + "_";
        issue(require);
        // For OFFEN, shape.y is bytes. The binder proves the subtraction
        // safe for every load in this view, including the largest immediate.
        const auto enabled = bytes ?
            index + " <= " + shape + ".y - " + std::to_string(i.memoryOffset+8) + "u" :
            (active.empty() ? "" : "(" + active + ") && ") + index + " < " + shape + ".y";
        const auto first = bytes ? "(" + index + " >> 2u)" : index + " * " + shape + ".x";
        // Evaluate the index before writing a possibly overlapping VDATA.
        // The binder proves stride, in-record extent and 32-bit arithmetic.
        for (unsigned n = 0; n < count; ++n) {
            const auto word = name + std::to_string(n);
            body += "    uint " + word + " = " + enabled + " ? data" + id +
                    "[" + first + " + " + std::to_string(i.memoryOffset/4+n) +
                    "u] : 0u;\n";
            put(dst+n,word);
            pending[dst+n] = issued;
        }
    }

    // Allocate only after all scalar requests and direct user data are known.
    static void buffers(MetalStage& out, std::string& args, std::string& body, auto require) {
        if (out.buffers.empty()) return;
        std::array<bool,31> used{};
        for (auto& read : out.reads) used.at(read.slot) = true;
        if (out.user_words) {
            require(out.user_slot < used.size() && !used[out.user_slot]);
            used[out.user_slot] = true;
        }
        require(out.buffers.size()+1 <= size_t(std::ranges::count(used,false)));
        auto free_slot = [&] {
            const auto slot = std::ranges::find(used,false)-used.begin();
            require(size_t(slot) < used.size());
            used[slot] = true;
            return unsigned(slot);
        };
        // One uint2 per validated view, in the same order as dataN.
        const auto shapes = free_slot();
        if (!args.empty()) args += ", ";
        args += "constant uint2* shapes [[buffer(" + std::to_string(shapes) + ")]]";
        std::string aliases;
        for (size_t n = 0; n < out.buffers.size(); ++n) {
            const auto id = std::to_string(n);
            auto& b = out.buffers[n];
            b.slot = free_slot();
            b.shape_slot = shapes;
            args += ", const device uint* data" + id + " [[buffer(" + std::to_string(b.slot) + ")]]";
            aliases += "    const uint2 shape" + id + " = shapes[" + id + "];\n";
        }
        body.insert(0,aliases);
    }
};
}
