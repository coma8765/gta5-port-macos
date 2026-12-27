#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile {
// Prove the wave32 data flow from the three T#s and two scalar biases
// through the packed MRT0 export. Return the mask descriptor for each
// output channel. The binder checks the corresponding S#s and views.
inline std::array<unsigned,2> decode_feedback_fragment(std::span<const uint8_t> code) {
    using W = uint32_t;
    static_assert(std::endian::native == std::endian::little);
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_feedback_fragment");
    };
    require(code.size() % sizeof(W) == 0);
    auto next = [&] {
        require(code.size() >= sizeof(W));
        W word;
        std::memcpy(&word, code.data(), sizeof(word));
        code = code.subspan(sizeof(word));
        return word;
    };
    auto expect = [&](W word) { require(next() == word); };
    auto wait = [&](W count) {
        const W op = next();
        require(op == 0xbf8c0000 || (op >= 0xbf8c3f70 && op <= 0xbf8c3f70 + count));
    };
    auto scalar_wait = [&] {
        const W op = next();
        require(op == 0xbf8cc07f || op == 0xbf8c0000);
    };
    W first = next();
    if ((first & ~63u) == 0xbfa00000) first = next(); // optional prefetch
    require(first == (0xbefc0300 | 30)); // M0 = interpolation parameter
    // Resolve both samplers and the V# via S[28:29], in any order.
    W loaded = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const W load = next(), offset = next();
        const W slot = (offset >> 4) & 3;
        require(slot < 3 && offset == (0xfa000000 | (slot << 4)));
        require(load == (0xf4080000 | ((32 + 4*slot) << 6) | (28/2)));
        loaded |= 1u << slot;
    }
    require(loaded == 7);
    scalar_wait();
    expect(0xf4240000 | (28 << 6) | (40/2)); // S_BUFFER_LOAD_DWORDX2
    expect(0xfa000000);
    expect(0xbe80047e | (30 << 16)); // save EXEC before whole-quad mode
    expect(0xbefe0a7e);

    // P1 and P2 must both execute for each axis in dependency order.
    std::array<W,2> phase{};
    for (unsigned i = 0; i < 4; ++i) {
        const W op = next(), axis = (op >> 8) & 1;
        const W step = phase[axis]++;
        require(step < 2 && op == (0xc8000000 | ((4+axis)<<18) | (step<<16) | (axis<<8) | step));
    }
    std::array<unsigned,2> masks{};
    std::array<W,2> texel{};
    for (unsigned i = 0; i < 2; ++i) {
        expect(0xf0800108); // IMAGE_SAMPLE R, 2D
        const W fields = next();
        const W resource = (fields >> 16) & 31;
        require(resource == 2 || resource == 4);
        masks[i] = resource/2 - 1;
        texel[i] = (fields >> 8) & 255;
        require(texel[i] == 6 || texel[i] == 7);
        require(fields == (((8 + masks[i]) << 21) | (resource << 16) | (texel[i] << 8) | 4));
    }
    require(masks[0] != masks[1] && texel[0] != texel[1]);
    expect(0xf09c0f08); // IMAGE_SAMPLE_LZ RGBA, same interpolated UV
    expect((6 << 21) | 4);
    wait(2);
    expect(0x7c060000 | (texel[0] << 9) | 0xf0); // VCC = 0.5 <= mask.x
    wait(1);
    expect(0x7c0600f9 | (texel[1] << 9));
    expect(0x06868000 | 0xf0); // SDWA compare to S0
    wait(0);
    // B and A are saturated before packing, even on an RG attachment.
    auto saturate = [&](W dst, W src) {
        expect(0x200000f9 | (dst << 17) | (src << 9));
        expect(0x06862680);
    };
    saturate(4,2);
    saturate(3,3);
    scalar_wait();
    expect(0x020000f9 | (5 << 17) | (28 << 9)); // V5 = VCC ? S28 : 0
    expect(0x86860680);
    expect(0xd5010000 | 2); // V2 = S0 ? S29 : 0
    expect(0x80 | (29 << 9));
    auto pack = [&](W dst, W x, W y) {
        expect(0x5e000100 | (dst << 17) | (y << 9) | x);
    };
    pack(3,4,3);
    W written = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const W op = next(), axis = (op >> 17) & 1;
        const W bias = axis ? 2 : 5;
        require(op == (0x060000f9 | (axis << 17) | (bias << 9)));
        expect(0x06062600 | axis); // V_ADD_F32_SDWA clamp DWORD
        written |= 1u << axis;
    }
    require(written == 3);
    pack(0,0,1);
    expect(0xbefe0400 | 30); // restore EXEC
    expect(0xf8001c0f); // compressed MRT0 DONE VM
    expect(3 << 8);
    expect(0xbf810000); // ENDPGM, do not interpret allocation metadata
    return masks;
}
}
