#pragma once
#include "runtime/native_startup.hpp"

#include <array>

namespace ps5::runtime {
struct PixelRebind {
    static constexpr size_t group_start(size_t site) {
        return site - site % sequence.size();
    }

    bool accepts(size_t site, Service op, uint64_t output) const {
        // Both caller layouts share the same services. The first checked
        // return pins one layout until its final context append returns.
        if (site >= 2 * sequence.size() || site % sequence.size() != step ||
            (pending() && group_start(site) != group) || op != sequence[step]) return false;
        // Only copies use output as a pair count. The caller checks the
        // live DCB address for additions and interpolant generation.
        if (op == Service::cx_copy || op == Service::sh_copy)
            return output == (step == 5 ? 32u : 0u);
        return true;
    }

    // A drawn SH list restarts between the shader's context addition
    // and its first SH copy. The restart itself consumes no binding step.
    uint64_t pixel_source(const std::vector<PlatformCall>& sites) const {
        return pending() && group < sites.size() ? sites[group].source : 0;
    }

    bool shader_restart(const PlatformCall& call, const std::vector<PlatformCall>& sites,
                        const cpu::Registers& args, uint64_t dcb, auto word) const {
        if (step != 2 || sites.size() < group + sequence.size() ||
            call.service != Service::sh_indirect || !dcb || call.output != dcb ||
            args.rdi != dcb || args.rsp != call.rsp || !call.callers) return false;
        const auto& copy = sites[group + step];
        return copy.service == Service::sh_copy && copy.callers && copy.source &&
               copy.source == sites[group].source && copy.rsp == call.rsp &&
               copy.length == call.length && copy.callers->matches(args, word) &&
               call.callers->matches(args, word) && copy.rsp <= UINT64_MAX - 0x1d7 &&
               word(copy.rsp + 0x178) == copy.rsp + 0x1c8 &&
               word(copy.rsp + 0x1a8) == word(copy.source);
    }

    // Advance only after the checked guest return.
    void advance(size_t site) {
        if (!pending()) group = group_start(site);
        step = (step + 1) % sequence.size();
    }
    bool pending() const { return step != 0; }

private:
    static constexpr std::array sequence{
        Service::cx_copy, Service::cx_add, Service::sh_copy, Service::sh_add,
        Service::interpolant, Service::cx_copy, Service::cx_add};
    size_t step{}, group{};
};
}
