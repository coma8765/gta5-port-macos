#pragma once
// Private diagnostic stream. No literals, program addresses, shader source or memory bytes.
// Keep the real lowering and both IR passes independent of this approximation.
#include "gpu/submission.hpp"
#include <algorithm>
#include <string_view>
#include <vector>

namespace shader_steps {
using namespace ShaderRecompiler;
using K = RdnaOperandKind;
using F = RdnaInstructionFamily;
using O = RdnaOpcode;

std::string indexed_plan(const ps5::gpu::SubmissionCapture& capture);

// Keep a command-stream failure separate from independent shader decoding.
// A successful reduction here does not establish a particular shader binding.
inline void check_submission() {
    using namespace ps5::gpu;
    std::vector<uint8_t> bytes(max_submission_bytes+1);
    std::cin.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    bytes.resize(std::cin.gcount());
    std::string plan;
    try {
        const auto capture = decode_submission(bytes);
        plan = indexed_plan(capture);
        const auto& commands = capture.commands;
        if (commands.words.empty()) throw std::runtime_error("empty submission");
        std::vector<Snapshot> snapshots;
        for (const auto& r : capture.resources) snapshots.push_back({r.address, r.bytes});
        CommandReducer reducer;
        const Submission input{commands.words, snapshots};
        const auto first = commands.words.front();
        const auto events = first == 0xc0001200 || first == 0xc004105c
            ? reducer.reduce_frame(input, commands.address, FramePolicy::generic).events
            : reducer.reduce_generic_ordered(input, commands.address);
        size_t draws = 0;
        for (const auto& item : events)
            if (const auto* event = std::get_if<CommandEvent>(&item); event && event->is_reduced_draw())
                ++draws;
        std::cout << "reduced\t" << draws << '\n';
    } catch (const Error& error) {
        std::cout << "blocked\t" << error.offset << '\t' << clean(error.reason) << '\n';
    }
    if (!plan.empty()) std::cout << plan << '\n';
}

struct Registers {
    std::vector<std::string> words;
    void word(std::string value) {
        if (std::ranges::find(words, value) == words.end()) words.push_back(std::move(value));
    }
    void range(char bank, unsigned first, unsigned count) {
        const unsigned limit = bank == 'v' ? 256 : 108;
        if (first >= limit || count > limit - first) {
            word("unknown");
            return;
        }
        for (unsigned i = 0; i < count; ++i) word(bank + std::to_string(first+i));
    }
    void add(const RdnaOperand& operand, unsigned width = 1) {
        switch (operand.kind) {
        case K::VectorRegister: range('v', operand.reg, width); break;
        case K::ScalarRegister: range('s', operand.reg, width); break;
        case K::VccLo: range('s', 106, width); break;
        case K::VccHi: range('s', 107, width); break;
        case K::VccZ: range('s', 106, 2); break;
        case K::Scc: word("scc"); break;
        case K::ExecLo: case K::ExecHi: case K::ExecZ: word("exec"); break;
        case K::M0: word("m0"); break;
        default: break;
        }
    }
    void print() const {
        for (size_t n = 0; n < words.size(); ++n) std::cout << (n ? "," : "") << words[n];
    }
};

inline void describe(const RdnaInstruction& i, bool pixel) {
    const std::string_view op = name(i.op);
    const auto f = i.family;
    const bool image = f == F::MIMG;
    const bool buffer = f == F::MUBUF || f == F::MTBUF;
    const bool memory = image || buffer || f == F::SMEM || f == F::FLAT || f == F::DS;
    const bool store = op.find("Store") != op.npos || op.starts_with("DSWrite");
    const bool atomic = op.find("Atomic") != op.npos;
    const bool pair = op.ends_with("B64") || op.ends_with("U64") || op.ends_with("I64");
    const bool cmp = f == F::SOPC || op.starts_with("SCmp");
    const bool vcmp = op.starts_with("VCmp");
    const bool guarded = op.find("Saveexec") != op.npos;
    const bool branch = op.starts_with("SCbranch");
    Registers reads, writes;
    if (f == F::EXP) {
        const RdnaOperand src[]{i.source0, i.source1, i.source2, i.source3};
        for (unsigned k = 0; k < 4; ++k)
            if (i.exportEnableMask & (1u << k)) reads.add(src[i.exportIsCompressed ? k/2 : k]);
    } else if (image || buffer) {
        if (image) {
            const auto n = std::clamp(i.imageAddressComponents, 1u, 13u);
            if (i.imageNsaDwordCount) {
                reads.add(i.source0);
                if (n-1 > i.imageNsaVectorRegisters.size()) reads.word("unknown");
                else for (unsigned k = 1; k < n; ++k) reads.range('v', i.imageNsaVectorRegisters[k-1], 1);
            } else reads.add(i.source0, n);
            reads.add(i.source1, i.imageR128 ? 4 : 8);
            if (i.imageSampler) reads.add(i.source2, 4);
        } else {
            if (i.idxen || i.offen) reads.add(i.source0, unsigned(i.idxen) + i.offen);
            reads.add(i.source1, 4);
            reads.add(i.source2);
        }
        if (store || atomic) reads.add(i.destination, i.dataDwordCount);
    } else if (f == F::SMEM) {
        reads.add(i.source0, op.starts_with("SBuffer") ? 4 : 2);
        reads.add(i.source1);
        if (store) reads.add(i.destination, i.dataDwordCount);
    } else {
        reads.add(i.source0, pair ? 2 : 1);
        const bool field = op.starts_with("SBfe") || op.starts_with("SLsh") || op.starts_with("SAshr");
        reads.add(i.source1, pair && !field ? 2 : 1);
        reads.add(i.source2, i.op == O::VCndmaskB32 ? 2 : 1);
        reads.add(i.source3);
    }
    if (f == F::VINTRP) {
        reads.word("m0");
        if (i.op == O::VInterpP2F32) reads.add(i.destination);
    }
    if (op.starts_with("VMac") || op.starts_with("VFmac") || i.op == O::VWritelaneB32 ||
        (i.destination.explicitSdwaDst && i.destination.sdwaSel != 6 && i.destination.sdwaDstUnused == 2))
        reads.add(i.destination);
    if (op.starts_with("SCselect") || op.starts_with("SCbranchScc") ||
        op.starts_with("SAddc") || op.starts_with("SSubb")) reads.word("scc");
    if (op.starts_with("SCbranchVcc") || (i.op == O::VCndmaskB32 && f == F::VOP2))
        reads.range('s', 106, 2);
    if (op.starts_with("SCbranchExec") || op.starts_with('V') || guarded ||
        f == F::EXP || image || buffer) reads.word("exec");
    if (guarded || op.starts_with("VCmpx")) writes.word("exec");
    if (cmp || guarded || (f == F::SOP2 && !op.starts_with("SCselect") &&
                           !op.starts_with("SMul"))) writes.word("scc");
    if (!cmp && !store && f != F::EXP) {
        writes.add(i.destination, memory ? i.dataDwordCount : (pair || vcmp ? 2 : 1));
        writes.add(i.destination2, i.destination2.kind == K::VccLo ? 2 : 1);
    }
    const bool mentioned = pixel ? step_pixel(i.op) : step_vertex(i.op);
    std::cout << "T\t" << i.programCounter << '\t' << 4*i.wordCount << '\t'
              << name(f) << '\t' << op << '\t' << mentioned << '\t';
    reads.print();
    std::cout << '\t';
    writes.print();
    std::cout << '\t';
    if (branch || i.op == O::SBranch) std::cout << i.branchTarget;
    std::cout << '\t';
    if (image) {
        switch (i.imageDimension) {
        case RdnaImageDimension::Dim1D: std::cout << "1d"; break;
        case RdnaImageDimension::Dim1DArray: std::cout << "1d_array"; break;
        case RdnaImageDimension::Dim2D: std::cout << "2d"; break;
        case RdnaImageDimension::Dim3D: std::cout << "3d"; break;
        case RdnaImageDimension::Dim2DArray: std::cout << "2d_array"; break;
        case RdnaImageDimension::Dim2DMsaa: std::cout << "2d_msaa"; break;
        case RdnaImageDimension::Dim2DMsaaArray: std::cout << "2d_msaa_array"; break;
        default: std::cout << "unknown";
        }
    }
    std::cout << '\t' << signature(i);
    if (i.op == O::SWaitcnt) {
        const auto control = i.rawWords[0];
        std::cout << ", vmcnt=" << ((control & 15u) | ((control >> 10) & 48u))
                  << ", lgkmcnt=" << ((control >> 8) & 63u);
    }
    if (image) std::cout << ", dmask=" << i.imageDmask;
    if (image && i.imageSampler && i.source2.kind == K::ScalarRegister)
        std::cout << ", sampler=s" << i.source2.reg;
    if (buffer && i.source1.kind == K::ScalarRegister) std::cout << ", buffer=s" << i.source1.reg;
    if (f == F::EXP) std::cout << ", target=" << i.exportTarget;
    std::cout << '\n';
}
}
