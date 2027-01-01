#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {

// With no pixel user SGPRs the primitive mask is s0. Prove the center
// interpolated color and its final alpha modulation by attr1.w.
// A destination may alias a source on its last use.
inline void validate_chain_alpha_pixel(std::span<const uint8_t> ps, bool adjusted = false) {
    using W = uint32_t;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_chain_alpha_pixel");
    };
    require(!(ps.size() & 3));
    auto next = [&] {
        require(ps.size() >= 4);
        W word;
        std::memcpy(&word,ps.data(),4);
        ps = ps.subspan(4);
        return word;
    };
    enum : unsigned { bary_x=1, bary_y, partial=8, attr=24, clamped=40, alpha=44, rg, ba };
    const W color = adjusted ? clamped : attr;
    std::array<unsigned,256> v{bary_x,bary_y};
    bool m0{}, exported{};
    W started{};
    for (unsigned step=0; step<128; ++step) {
        const W word = next(), op = word >> 16;
        if (word == 0xbf810000) {
            require(exported);
            return;
        }
        require(!exported);
        if (op == 0xbfa0 || op == 0xbf8c || op == 0xbf80) continue;
        if (word == 0xbefc0300) m0 = true;
        else if ((word & 0xfc0300ff) == 0xc8000000 || (word & 0xfc0300ff) == 0xc8010001) {
            const W dst = (word >> 18) & 255, component = (word >> 8) & 255;
            require(m0 && (component < 4 || component == 7 || (adjusted && component >= 8 && component < 16)));
            if (word & 1) {
                require(v[1] == bary_y && v[dst] == partial+component);
                v[dst] = attr+component;
            } else {
                require(v[0] == bary_x && !(started & (1u << component)));
                started |= 1u << component;
                v[dst] = partial+component;
            }
        } else if (adjusted && (word & 0xffffff00) == 0xd51f8000) {
            // Legacy V_MAC_F32_e64 CLAMP reads its old destination. As in
            // tools/anyps5/archive_pixel.hpp, unused SRC2 is zero or inline 0.
            const W args = next(), dst = word & 255;
            require((args >> 18 == 0 || args >> 18 == 128) && (args & 0x20100) == 0x20100);
            const W a = v[args & 255], b = v[(args >> 9) & 255];
            const W channel = v[dst] - (attr+8);
            require(channel < 4 && ((a == attr+12+channel && b == attr+channel) ||
                                    (b == attr+12+channel && a == attr+channel)));
            v[dst] = clamped+channel;
        } else if ((word >> 25) == 8 || (word >> 25) == 0x2f) {
            require(word & 256); // VGPR source, no literal or modifiers
            const W lo = v[word & 255], hi = v[(word >> 9) & 255], dst = (word >> 17) & 255;
            if ((word >> 25) == 8) {
                require((lo == color+3 && hi == attr+7) || (lo == attr+7 && hi == color+3));
                v[dst] = alpha;
            } else {
                require((lo == color && hi == color+1) || (lo == color+2 && hi == alpha));
                v[dst] = lo == color ? rg : ba;
            }
        } else if (word == 0xf8001c0f) {
            const W args = next();
            require(!(args >> 16) && v[args & 255] == rg && v[args >> 8] == ba);
            exported = true;
        } else require(false);
    }
    throw std::runtime_error("unsupported_scoped_chain_alpha_pixel");
}

struct EffectPixel {
    std::array<float,4> factor{1,1,1,1};
    std::array<uint32_t,8> image{};
    bool textured{};
};

// Symbolically lower a straight-line GFX10 pixel program to the expression
// attr0.rgba * (constant.rgba or image(attr1.xy)). Keep register provenance
// through both interpolation phases, the two RTZ packs and the MRT0 export.
inline EffectPixel decode_effect_pixel(std::span<const uint8_t> ps, uint64_t user, auto&& input) {
    using W = uint32_t;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_effect_pixel");
    };
    require(!(ps.size() & 3));
    auto next = [&] {
        require(ps.size() >= 4);
        W word;
        std::memcpy(&word, ps.data(), 4);
        ps = ps.subspan(4);
        return word;
    };
    enum : unsigned { bary_x=1, bary_y, partial=10, attr=20, sample=30, product=40, packed=50 };
    std::array<unsigned,256> v{bary_x,bary_y};
    EffectPixel pixel;
    bool m0{}, pointer{}, constant{}, descriptor{}, sampler_lo{}, sampler_hi{}, sampler_pair{};
    bool saved{}, quad{}, exported{};
    uint64_t indirect{};
    for (unsigned step=0; step<128; ++step) {
        const W word = next(), op = word >> 16;
        if (word == 0xbf810000) {
            require(exported);
            return pixel;
        }
        require(!exported);
        if (op == 0xbfa0 || op == 0xbf8c || op == 0xbf80) continue;
        if (word == 0xbefc0302) m0 = true; // m0 from primitive mask
        else if (word == 0xbe8a04ff) { // normalized coordinates, linear min/mag
            require(next() == 0x0af00000 && !pixel.textured);
            sampler_pair = true;
        } else if (word == 0xb0080400) sampler_lo = true;
        else if (word == 0x92098c8c) sampler_hi = true;
        else if (word == 0xbeea047e) {
            require(!saved && !quad && !pointer);
            saved = true;
        } else if (word == 0xbefe0a7e) {
            require(saved && !quad && !pixel.textured);
            quad = true;
        } else if (word == 0xbefe046a) {
            require(quad && pixel.textured);
            quad = saved = false;
        } else if (word == 0xf4041a80 || word == 0xf4080035 || word == 0xf40c0000) {
            // s_load_dwordx2 vcc,[user], x4 s0,[vcc], or x8 s0,[user].
            const W args = next();
            const bool load_factor = word == 0xf4080035;
            require((args >> 20) == 0xfa0 && !saved && !constant && !descriptor &&
                    pointer == load_factor);
            const auto base = load_factor ? indirect : user;
            const size_t size = 4u << ((word >> 18) & 63);
            require(base && base < (uint64_t{1} << 48));
            const auto address = base + (args & 0xfffff);
            require(!(address & 3) && address <= (uint64_t{1} << 48) - size);
            const auto data = input(address,size);
            require(data.size() == size);
            if (size == 8) {
                std::memcpy(&indirect,data.data(),size);
                pointer = true;
            } else if (load_factor) {
                std::memcpy(pixel.factor.data(),data.data(),size);
                for (auto x : pixel.factor) require(std::isfinite(x));
                constant = true;
            } else {
                std::memcpy(pixel.image.data(),data.data(),size);
                descriptor = true;
            }
        } else if ((word & 0xfc0300ff) == 0xc8000000 || (word & 0xfc0300ff) == 0xc8010001) {
            const auto dst = (word >> 18) & 255, component = (word >> 8) & 255;
            require(m0 && component < 6);
            if (word & 1) {
                require(v[1] == bary_y && v[dst] == partial+component);
                v[dst] = attr+component;
            } else {
                require(v[0] == bary_x);
                v[dst] = partial+component;
            }
        } else if (word == 0xf0800f09) {
            const auto args = next(), uv = args & 255, dst = (args >> 8) & 255;
            require(quad && descriptor && !pixel.textured && sampler_lo && sampler_hi && sampler_pair &&
                    args >> 16 == 0x40 && uv <= 254 && dst <= 252 &&
                    v[uv] == attr+4 && v[uv+1] == attr+5);
            for (unsigned i=0; i<4; ++i) v[dst+i] = sample+i;
            pixel.textured = true;
        } else if (word >> 25 == 8) {
            const auto a = word & 511, b = v[(word >> 9) & 255];
            const auto left = a < 256 ? 0 : v[a-256];
            const bool swapped = b >= sample && b < sample+4;
            const auto color = swapped ? left : b;
            require(color >= attr && color < attr+4);
            const auto channel = color-attr;
            require((constant && a == channel) ||
                    (pixel.textured && (swapped ? b : left) == sample+channel));
            v[(word >> 17) & 255] = product+channel;
        } else if (word >> 25 == 0x2f) {
            require(word & 256);
            const auto lo = v[word & 255], hi = v[(word >> 9) & 255];
            require((lo == product || lo == product+2) && hi == lo+1);
            v[(word >> 17) & 255] = packed+(lo-product)/2;
        } else if (word == 0xf8001c0f) {
            const auto args = next();
            require(!quad && !saved && !(args >> 16) && v[args & 255] == packed && v[args >> 8] == packed+1);
            exported = true;
        } else require(false);
    }
    throw std::runtime_error("unsupported_scoped_effect_pixel");
}
}
