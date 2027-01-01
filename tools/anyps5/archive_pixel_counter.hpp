#pragma once
#include "gpu/submission.hpp"
#include "gpu/buffer_view.hpp"
#include "RdnaDecoder/RdnaProgram.hpp"
#include <stdexcept>

namespace archive_graphics {
// Explicit output of one generated triangle. Its address is a binding
// identity only. Never read, mutate or borrow a captured allocation.
class PixelCounter {
    const uint64_t address;
public:
    uint32_t value = 0;

    PixelCounter(const ps5::gpu::SubmissionCapture& capture, uint64_t base) : address(base) {
        using namespace ps5::gpu;
        if (capture.origin != Origin::generated || !base || base % 4)
            throw Error{"invalid_counter_address",0,base};
        check_resource_range(base,4);
        auto disjoint = [&](Address start, size_t size) {
            if (size && start < base+4 && (start >= base || base-start < size))
                throw Error{"counter_alias",0,base};
        };
        for (const auto* b : {&capture.commands,&capture.vertex,&capture.fragment})
            disjoint(b->address,b->words.size()*4);
        for (const auto& r : capture.resources) disjoint(r.address,r.bytes.size());
    }

    // One immutable s[0:3] V#, one atomic instruction, no other memory,
    // EXEC changes, discards or control edges. The returned value may be
    // consumed only after a full VM drain. Completion orders host readback.
    void validate(const ShaderRecompiler::RdnaProgram& program,
                  std::span<const uint32_t> users) const {
        using enum ShaderRecompiler::RdnaOpcode;
        const auto view = ps5::gpu::describe_buffer(users,1);
        if (view.address != address || view.stride != 4 || view.records != 1)
            throw std::runtime_error("counter binding mismatch");
        bool seen = false, wait = false;
        for (const auto& i : program.instructions) {
            if (wait && i.rawWords[0] != 0xbf8c3f70u)
                throw std::runtime_error("missing counter return wait");
            wait = false;
            switch (i.op) {
            case VMovB32:
                if (i.source0.kind == ShaderRecompiler::RdnaOperandKind::IntegerInlineConstant ||
                    i.source0.kind == ShaderRecompiler::RdnaOperandKind::LiteralConstant)
                    continue;
                break;
            case BufferAtomicAdd:
                if (!seen && i.wordCount == 2 && i.unsupportedReason.empty() &&
                    i.rawWords[0] == (i.glc ? 0xe0c86000u : 0xe0c82000u) &&
                    (i.rawWords[1] >> 16) == 0x8000u) {
                    seen = true;
                    wait = i.glc;
                    continue;
                }
                break;
            case SWaitcnt: case Exp: case SEndpgm: continue;
            default: break;
            }
            throw std::runtime_error("unsupported counter program");
        }
        if (!seen || wait) throw std::runtime_error("incomplete counter program");
    }
};
}
