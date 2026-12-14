#pragma once
#include "runtime/agc_rebind.hpp"

#include <stdexcept>

inline void test_agc_rebind() {
    using ps5::runtime::PixelRebind;
    using ps5::runtime::Service;
    constexpr uint64_t dcb = 0x20000;
    struct Call { Service op; uint64_t output; };
    constexpr std::array<Call, 7> calls{{
        {Service::cx_copy, 0}, {Service::cx_add, dcb}, {Service::sh_copy, 0},
        {Service::sh_add, dcb}, {Service::interpolant, dcb},
        {Service::cx_copy, 32}, {Service::cx_add, dcb}}};
    PixelRebind bind;
    for (size_t i = 0; i < calls.size(); ++i) {
        for (size_t j = 0; j < calls.size(); ++j) {
            const auto& call = calls[j];
            const bool matches = i == j;
            if (bind.accepts(j, call.op, call.output) != matches)
                throw std::runtime_error("incorrect pixel rebind sequence");
        }
        if (bind.accepts(i, Service::prim, dcb) || bind.accepts(i, Service::cx_copy, 1) ||
            bind.accepts(i, Service::sh_copy, 32) || bind.pending() != (i != 0))
            throw std::runtime_error("invalid pixel rebind step");
        bind.advance();
    }
    if (bind.pending() || !bind.accepts(0, Service::cx_copy, 0) || bind.accepts(0, Service::cx_copy, 32))
        throw std::runtime_error("pixel rebind did not reset");
}
