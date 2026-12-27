#pragma once

#include "../../experiments/gpu/indexed_shader.hpp"

#include <bit>
#include <stdexcept>

namespace ps5::gpu {
// Assemble a modulation program with separate UV, tint and sample registers.
// Schedule the transfer function one channel at a time to exercise data flow.
inline void indexed_fragment_case(IndexedVariant variant) {
    const bool masked = variant != IndexedVariant::modulation;
    const bool tint = variant == IndexedVariant::tint;
    const bool gradient = variant == IndexedVariant::gradient;
    const Word controls = masked ? 0 : 16;
    std::vector<Word> code;
    auto emit = [&](Word op) { code.push_back(op); };
    auto literal = [&](float f) { emit(std::bit_cast<Word>(f)); };
    auto v = [](Word reg) { return 256u + reg; };
    auto vop2 = [&](Word op, Word dst, Word src, Word rhs) {
        emit(op | (dst << 17) | (rhs << 9) | src);
    };
    auto vop3 = [&](Word op, Word dst, Word a, Word b, Word c) {
        emit(op | dst);
        emit(a | (b << 9) | (c << 18));
    };
    auto interpolate = [&](Word base, Word attr) {
        for (Word phase = 0; phase < 2; ++phase)
            for (Word i = 0; i < 4; ++i)
                emit(0xc8000000 | ((base+i) << 18) | (phase << 16) | (attr << 10) | (i << 8) | phase);
    };
    auto skip_if_one = [&](Word sgpr, Word count) {
        emit(0x7c1a00f9 | (sgpr << 9));
        emit(0x868600f2);
        emit(0xbf860000 | count);
    };
    constexpr Word mul = 0x10000000, pack = 0x5e000000, vcc = 106;
    emit(0xbfa00003); // prefetch
    emit(0xbefc0300 | (masked ? 20 : 16));
    auto load = [&](Word width, Word dst, Word base, Word offset) {
        emit(0xf4200000 | (width << 18) | (dst << 6) | (base >> 1));
        emit(0xfa000000 | offset);
    };
    if (gradient) {
        load(3, 20, 16, 32);
        load(3, 28, 16, 80);
    } else if (tint) {
        load(3, 20, 16, 16);
        load(0, vcc, 16, 48);
    } else if (masked) load(2, 20, 16, 8);
    if (masked) load(0, tint ? vcc+1 : vcc, 12, 16);
    else load(2, 16, 12, 0);
    emit(masked ? 0xbe90047e : 0xbe8c047e); // save EXEC
    emit(0xbefe0a7e);
    interpolate(8, 1);
    for (Word i = 0; i < 2; ++i) vop2(mul, 8+i, v(8+i), 10+i);
    const auto image = code.size();
    emit(0xf0800008 | ((!masked ? 15 : gradient ? 7 : 1) << 8));
    emit(0x00400000 | (4 << 8) | 8);
    interpolate(12, 0);
    emit(0xbf8cc07f); // lgkmcnt(0)
    emit(0xbf8c3f70); // vmcnt(0)
    const auto product = code.size();
    constexpr Word sub = 0x08000000, mac = 0x3e000000, mad = 0xd5410000;
    auto scalar_pair = [&](Word op, Word dst, Word a, Word b) {
        vop2(op, dst, 249, b);
        emit(0x86860600 | a);
    };
    auto clamped_product = [&](Word dst, Word a, Word b) {
        vop2(mul, dst, 249, b);
        emit(0x06062600 | a);
    };
    if (!masked) {
        for (Word i = 0; i < 4; ++i) vop2(mul, 4+i, v(4+i), 12+i);
    } else if (gradient) {
        // Wave coverage, then a blue/red two-step gradient.
        emit(0x7e0002ff); literal(6.283185482f);
        vop2(0x42000000, 0, v(0), 8); literal(4.712388992f);
        vop2(mul, 0, 255, 0); literal(0.15915493667f);
        emit(0x7e006b00);
        vop3(0xd54b0000, 0, v(0), 240, 240);
        vop2(0x20000000, 0, 255, 0); literal(1.e-6f);
        emit(0x7e004ef9); emit(0x00260600);
        vop2(mul, 0, 32, 0);
        emit(0x7e004b00);
        scalar_pair(sub, 1, 242, 33);
        vop3(mad, 0, v(1), v(0), 33);
        vop2(0x20000000, 1, v(4), 5);
        clamped_product(7, 1, 0);
        vop2(mul, 7, v(15), 7);
        for (Word i = 0; i < 3; ++i) {
            scalar_pair(sub, 0, 20+i, 24+i);
            vop3(mad, 0, v(6), v(0), 24+i);
            vop2(sub, 1, 28+i, 0);
            vop2(mac, 0, v(1), 4);
            vop2(0x20000000, 0, 128, 0);
            vop2(mul, 12+i, v(12+i), 0);
        }
    } else {
        const Word x = tint ? 26 : 20, z = tint ? vcc : 22;
        scalar_pair(sub, 0, x+1, z);
        vop3(mad, 0, 240, v(0), z);
        vop2(0x06000000, 1, x, 0);
        vop2(sub, 0, x, 0);
        vop2(0x06000000, 1, v(1), 0);
        emit(0x7e025501); // reciprocal
        vop2(0x06000000, 0, v(4), 0);
        if (tint) {
            vop2(mul, 7, v(1), 0);
            vop3(0xd5578000, 7, 242, v(7), 128);
            for (Word i = 0; i < 3; ++i) {
                scalar_pair(0x20000000, 0, 128, 20+i);
                vop2(mul, 12+i, v(12+i), 0);
            }
        } else {
            clamped_product(7, 1, 0);
            emit(0x7c0c12f9); emit(0x06868017);
            vop3(0xd5010000, 7, v(7), v(4), 0);
            vop2(0x20000000, 7, 249, 7); emit(0x06862680);
        }
        vop2(mul, 7, v(15), 7);
    }
    const auto effect = code.size();
    if (masked) {
        // Conditional luminance adjustment. Use V12:14 for input RGB.
        emit(0x7c1a00f9 | ((tint ? vcc+1 : vcc) << 9)); emit(0x86860080);
        emit(0xbf86001f);
        vop2(mul, 0, 255, 12); literal(0.30f);
        vop2(0x40000000, 0, v(13), 0); literal(0.59f);
        vop2(0x40000000, 0, v(14), 0); literal(0.11f);
        for (Word i = 0; i < 3; ++i) {
            vop2(sub, 1, v(0), 12+i);
            vop2(0x40000000, 12+i, v(1), 12+i); literal(0.8f);
            vop2(sub, 4+i, 255, 12+i); literal(0.1f);
            vop2(i ? mac : mul, 2, v(4+i), 4+i);
        }
        emit(0x7e046702);
        vop3(0xd5570000, 2, 255, v(2), 128); literal(0.8f);
        for (Word i = 0; i < 3; ++i) vop2(mac, 12+i, v(2), 4+i);
        load(2, 0, 12, 0);
        emit(0xbf8cc07f);
    }

    const Word rgb = masked ? 12 : 4;
    skip_if_one(controls+3, 14);
    const auto branch = code.size()-1;
    emit(0xbeea03ff); // VCC_LO = contrast pivot
    literal(0.25f);
    for (Word i = 0; i < 3; ++i) {
        vop2(0x06000000, 8+i, 255, rgb+i);
        literal(-0.25f);
        vop3(0xd5418000, rgb+i, controls+3, v(8+i), vcc); // clamped MAD
    }

    skip_if_one(controls+1, 48);
    constexpr float cutoff = -8.319313049f;
    emit(0x7e0002ff | (3 << 17));
    literal(1.055f);
    emit(0xbeea03ff);
    const auto threshold = code.size();
    literal(cutoff);
    for (Word i = 0; i < 3; ++i) {
        const Word c = rgb+i, power = 8+i, high = masked ? 4+i : 12+i;
        emit(0x7e004ef9 | (c << 17)); // log2(abs(channel))
        emit(0x00260600 | c);
        vop2(mul, power, controls, c);
        vop2(mul, high, 255, power);
        literal(1.f/2.4f);
        emit(0x7e004a00 | (high << 17) | v(high)); // exp2
        vop2(0x42000000, high, v(3), high); // MAD with literal addend
        literal(-0.055f);
        emit(0x7e004a00 | (c << 17) | v(power));
        vop2(mul, c, 255, c);
        literal(12.92f);
        if (i < 2) {
            emit(0x7c0800f9 | (power << 9)); // cutoff > power
            emit(0x06868000 | ((masked ? 2 : 2*i) << 8) | vcc);
            vop3(0xd5010000, c, v(high), v(c), masked ? 2 : 2*i);
        } else {
            emit(0x7c0800ff | (power << 9));
            literal(cutoff);
            vop2(0x02000000, c, v(high), c);
        }
    }
    if (!masked) {
        vop3(mad, 8, 245, v(7), 242); // 1 - 2 * alpha
        vop2(mac, 7, 18, 8);
    }
    vop2(pack, 0, v(rgb), rgb+1);
    vop2(pack, 1, v(rgb+2), 7);
    emit(masked ? 0xbefe0410 : 0xbefe040c);
    emit(0xf8001c0f);
    emit(1 << 8); // MRT0 packed RG, BA
    emit(0xbf810000);

    if (decode_indexed_fragment(code) != variant)
        throw std::logic_error("incorrect indexed fragment variant");
    auto reject = [](std::span<const Word> words) {
        try {
            (void)decode_indexed_fragment(words);
        } catch (const Error&) {
            return;
        }
        throw std::logic_error("accepted malformed indexed fragment");
    };
    auto mutate = [&](size_t pc, Word bits) {
        auto broken = code;
        broken.at(pc) ^= bits;
        reject(broken);
    };
    mutate(3, 16);            // controls outside the descriptor
    mutate(image+1, 1 << 21); // sampler
    if (masked) mutate(effect+2, 1);
    mutate(product, 1);       // wrong sample channel
    mutate(branch, 1);        // branch into a two-word instruction
    mutate(branch+2, 1);      // wrong contrast pivot
    mutate(threshold, 1);     // altered transfer function
    mutate(code.size()-2, 1); // duplicated BA
    for (size_t n = 0; n < code.size(); ++n) reject(std::span(code).first(n));
}

inline void indexed_fragment_cases() {
    for (auto variant : {IndexedVariant::modulation, IndexedVariant::coverage,
                         IndexedVariant::tint, IndexedVariant::gradient})
        indexed_fragment_case(variant);
}
}
