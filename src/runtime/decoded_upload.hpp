#pragma once
#include "runtime/native_startup.hpp"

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
                                       uint64_t ret, const auto& ngs2, auto word) const {
        if (!accepts(sites, ret) || exit.reason != cpu::Reason::service) return {};
        auto call = sites[queued_voice ? 1 : 0];
        const auto& r = exit.state;
        if (exit.trap_pc != call.trap_pc || r.rip != call.trap_pc + 1 || r.rsp != call.rsp ||
            r.rsi != call.output || !r.rdi || !ngs2.sampler_ready(r.rdi) || ngs2.voice_playing(r.rdi))
            return {};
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
                word(call.options + 24) != it->second.frames) return {};
        }
        call.source = r.rdi;
        return call;
    }

    void returned(const PlatformCall& call) {
        queued_voice = call.service == Service::sampler_block ? call.source : 0;
    }
};
}
