#pragma once
#include "alpha_fixture.hpp"
#include "observed_fixture.hpp"

#include <algorithm>
#include <stdexcept>

// Replace only the first registered entry in observed_fixture. It shares
// the original PARAM1 route but reads three textures with a shared sampler.
inline void set_alpha_submission(ps5::gpu::SubmissionCapture& capture) {
    using namespace ps5::gpu;
    auto bytes = [&](Address address) -> auto& {
        auto it = std::ranges::find(capture.resources, address, &Resource::address);
        if (it == capture.resources.end()) throw std::runtime_error("missing alpha fixture resource");
        return it->bytes;
    };
    auto& code = bytes(0x300040000);
    if (code.size() < sizeof(batch_shaders::alpha_composite)) throw std::runtime_error("short alpha entry");
    std::memcpy(code.data(), batch_shaders::alpha_composite, sizeof(batch_shaders::alpha_composite));

    auto& sh = bytes(0x30000);
    auto& words = capture.commands.words;
    auto packet = std::ranges::find(words, 0xc0036300);
    if (words.end()-packet < 5 || packet[1] != 0x30000 || sh.size() < 12*8 || packet[4]*8 != sh.size())
        throw std::runtime_error("invalid alpha fixture table");
    // Rewrite the trailing S# and two V#s as T#1, T#2 and S#.
    const Word values[]{
        0x2002000, 0xc3800000, 0x2cc04f, 0x91b00fac, 0, 0x700000, 0, 0,
        0x2003000, 0xc3800000, 0x2cc04f, 0x91b00fac, 0, 0x700000, 0, 0,
        0x92, 0xfff000, 0x05000000, 0
    };
    const auto start = sh.size() - 12 * 8;
    sh.resize(start + std::size(values)*8);
    for (Word i = 0; i < std::size(values); ++i) {
        const Word pair[]{0x14+i, values[i]};
        std::memcpy(sh.data()+start+i*8, pair, sizeof(pair));
    }
    packet[4] = sh.size()/8;
}
