#pragma once
#include "runtime/native_startup.hpp"

#include <array>
#include <map>
#include <stdexcept>

namespace ps5::runtime {
// After the worker joins, the guest chooses among configured voices. Only
// the checked block RET pins a voice for the following PLAY command.
class DecodedUpload {
    struct Extent { uint64_t bytes, frames; };
    std::map<uint64_t, Extent> decoded;
    uint64_t queued_voice{};

public:
    void record(uint64_t address, uint64_t bytes, uint64_t frames) {
        if (!decoded.emplace(address, Extent{bytes, frames}).second)
            throw std::runtime_error("duplicate_decoder_output");
    }

    bool accepts(std::span<const PlatformCall> sites, uint64_t ret) const {
        return sites.size() == 2 && ret == sites[queued_voice ? 1 : 0].return_pc;
    }

    std::optional<PlatformCall> select(std::span<const PlatformCall> sites, const cpu::Exit& exit,
                                       uint64_t ret, const auto& ngs2, auto word,
                                       const char** rejection = nullptr) const {
        if (!accepts(sites, ret) || exit.reason != cpu::Reason::service) return {};
        auto call = sites[queued_voice ? 1 : 0];
        const auto& r = exit.state;
        if (exit.trap_pc != call.trap_pc || r.rip != call.trap_pc + 1 || r.rsp != call.rsp ||
            r.rsi != call.output)
            return {};
        if (!r.rdi || !ngs2.sampler_ready(r.rdi) || ngs2.voice_playing(r.rdi)) {
            if (rejection) *rejection = "invalid_continuing_sampler_voice";
            return {};
        }
        if (queued_voice) {
            if (call.service != Service::sampler_play || r.rdi != queued_voice || r.rdx != call.length)
                return {};
        } else {
            if (call.service != Service::sampler_block || word(call.output + 24) != call.options)
                return {};
            const auto it = decoded.find(word(call.output + 8));
            // The direct mapping is padded. Match the actual decoder output,
            // including the frame count so mono and stereo cannot be swapped.
            if (it == decoded.end() || word(call.options + 8) != it->second.bytes ||
                word(call.options + 24) != it->second.frames) {
                if (rejection) *rejection = "invalid_continuing_sampler_extent";
                return {};
            }
        }
        call.source = r.rdi;
        return call;
    }

    // The block and play wrappers share the same parent frame at any depth.
    // The owning session supplies the active stack range and pins the block
    // frame only after its checked RET.
    std::optional<PlatformCall> select_continuing(std::span<const PlatformCall> sites, const cpu::Exit& exit,
            uint64_t ret, uint64_t stack_begin, uint64_t stack_end, uint64_t block_frame,
            const auto& ngs2, auto word, const char** rejection = nullptr) const {
        if (!accepts(sites, ret) || bool(block_frame) != bool(queued_voice)) return {};
        const auto base = block_frame ? block_frame : exit.state.rsp;
        if (base < stack_begin || base >= stack_end || stack_end - base < 224 || (base & 15) != 8)
            return {};
        constexpr uint64_t wrapper_frame_offset = 88, parent_frame_offset = 200;
        const auto wrapper = base + wrapper_frame_offset;
        const auto& site = sites[block_frame ? 1 : 0];
        if (exit.state.rbp != wrapper || word(wrapper) != base + parent_frame_offset ||
            word(wrapper + 8) != site.parent_return) return {};

        std::array shifted{sites[0], sites[1]};
        for (auto& call : shifted) {
            call.rsp = base + (call.rsp - sites.front().rsp);
            call.output = base + (call.output - sites.front().rsp);
        }
        shifted.front().options = base + (sites.front().options - sites.front().rsp);
        return select(shifted, exit, ret, ngs2, word, rejection);
    }

    void returned(const PlatformCall& call) {
        queued_voice = call.service == Service::sampler_block ? call.source : 0;
    }
};
}
