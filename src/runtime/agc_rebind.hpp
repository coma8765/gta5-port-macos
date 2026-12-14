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
