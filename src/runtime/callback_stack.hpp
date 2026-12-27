#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <span>
#include <stdexcept>

namespace ps5::runtime {
// One stack per guest context. Only the ABI adapter knows where a return
// must land and which guest links need checking before consuming a frame.
class CallbackStack {
public:
    struct Frame {
        uint64_t pc, rsp, fs, caller;
    };

    bool active() const { return depth != 0; }
    std::span<const Frame> frames() const { return {entries.data(), depth}; }
    void push(Frame frame) {
        if (depth == entries.size()) throw std::runtime_error("scoped_callback_depth");
        entries[depth++] = frame;
    }
    bool finish(const cpu::Registers& regs, auto valid_return) {
        if (!active()) return false;
        const auto& frame = frames().back();
        if (regs.rsp != frame.rsp || regs.fs != frame.fs || !valid_return(frame)) return false;
        --depth;
        return true;
    }

    // Preserve the wire order of the existing guest trampoline checkpoints.
    template<class A> void checkpoint(A& ar) {
        ar(depth);
        if (depth > entries.size()) throw std::runtime_error("checkpoint_callback_depth");
        for (size_t i = 0; i < depth; ++i) ar(entries[i]);
    }

private:
    std::array<Frame, 16> entries{};
    size_t depth{};
};
}
