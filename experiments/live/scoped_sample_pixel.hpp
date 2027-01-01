#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace ps5::runtime::live_profile::scoped_detail {
// Five user SGPRs supply the sampler table pointer, image table pointer
// and sampler index. Return the T# byte offset only after proving the
// complete pixel expression. Descriptor reads belong to the caller.
inline uint32_t validate_sample_pixel(std::span<const uint8_t> ps) {
    using W = uint32_t;
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("unsupported_scoped_sample_pixel");
    };
    require(!(ps.size() & 3));
    auto next = [&] {
        require(ps.size() >= 4);
        W word;
        std::memcpy(&word,ps.data(),4);
        ps = ps.subspan(4);
        return word;
    };
    // Give every dword a distinct identity. A load may replace its own
    // source after the address is consumed, but no later reader may use it.
    enum : W { table=1, images=3, index=5, mask=6, buffer=8, sampler=12, image=16 };
    std::array<W,102> s{table,table+1,images,images+1,index,mask};
    auto expect = [&](W reg,W count,W tag) {
        require(reg+count <= s.size());
        for (W i=0; i<count; ++i) require(s[reg+i] == tag+i);
    };
    auto bind = [&](W reg,W count,W tag) {
        require(!(reg & 3) && reg+count <= s.size());
        for (W i=0; i<count; ++i) s[reg+i] = tag+i;
    };
    enum : W { bary_x=1, bary_y, partial=8, attr=16, sample=24, alpha=28, rg, ba };
    std::array<W,256> v{bary_x,bary_y};
    bool m0{}, shifted{}, have_buffer{}, have_sampler{}, have_image{};
    bool saved{}, quad{}, sampled{}, exported{};
    W offset{}, started{};
    for (unsigned step=0; step<128; ++step) {
        const W word = next(), op = word >> 16;
        if (word == 0xbf810000) {
            require(exported);
            return offset;
        }
        require(!exported);
        if (op == 0xbfa0 || op == 0xbf8c || op == 0xbf80) continue;
        if (word == 0xbefc0305) {
            require(!m0 && s[5] == mask);
            m0 = true;
        } else if (word == 0x8f6a8404) { // vcc_lo = s4 << 4
            require(!shifted && s[4] == index);
            shifted = true;
        } else if (op == 0xf408 || op == 0xf40c || op == 0xf428) {
            require(!quad && !sampled && !(word & 0xe000));
            const W args = next(), base = (word & 63)*2, dst = (word >> 6) & 127;
            if (op == 0xf408) {
                require(!have_buffer && args == 0xfa000000);
                expect(base,2,table);
                bind(dst,4,buffer);
                have_buffer = true;
            } else if (op == 0xf428) {
                require(shifted && !have_sampler && args == 0xd4000000); // vcc_lo
                expect(base,4,buffer);
                bind(dst,4,sampler);
                have_sampler = true;
            } else {
                require(!have_image && (args & 0xfff00003) == 0xfa000000);
                expect(base,2,images);
                bind(dst,8,image);
                offset = args & 0xfffff;
                have_image = true;
            }
        } else if (word == 0xbeea047e) { // VCC can now hold the saved EXEC.
            require(!saved && !sampled && have_sampler);
            saved = true;
        } else if (word == 0xbefe0a7e) {
            require(saved && !quad);
            quad = true;
        } else if (word == 0xbefe046a) {
            require(quad && sampled);
            saved = quad = false;
        } else if ((word & 0xfc0300ff) == 0xc8000000 || (word & 0xfc0300ff) == 0xc8010001) {
            const W dst = (word >> 18) & 255, component = (word >> 8) & 255;
            require(m0 && (component == 3 || (quad && (component == 4 || component == 5))));
            if (word & 1) {
                require(v[1] == bary_y && v[dst] == partial+component);
                v[dst] = attr+component;
            } else {
                require(v[0] == bary_x && !(started & (1u << component)));
                started |= 1u << component;
                v[dst] = partial+component;
            }
        } else if (word == 0xf0800f09) {
            // AnyPS5 7251c7a8 RdnaImageOpDecoder.cpp: bit 0 selects
            // IMAGE_SAMPLE_A (adjusted), normalized 2D, full RGBA.
            const W args = next(), uv = args & 255, dst = (args >> 8) & 255;
            require(quad && !sampled && !(args >> 26) && uv <= 254 && dst <= 252 &&
                    v[uv] == attr+4 && v[uv+1] == attr+5);
            expect(((args >> 16) & 31)*4,8,image);
            expect(((args >> 21) & 31)*4,4,sampler);
            for (W i=0; i<4; ++i) v[dst+i] = sample+i;
            sampled = true;
        } else if ((word >> 25) == 8 || (word >> 25) == 0x2f) {
            require(word & 256);
            const W lo = v[word & 255], hi = v[(word >> 9) & 255], dst = (word >> 17) & 255;
            if ((word >> 25) == 8) {
                require((lo == sample+3 && hi == attr+3) || (lo == attr+3 && hi == sample+3));
                v[dst] = alpha;
            } else {
                require((lo == sample && hi == sample+1) || (lo == sample+2 && hi == alpha));
                v[dst] = lo == sample ? rg : ba;
            }
        } else if (word == 0xf8001c0f) {
            const W args = next();
            require(!quad && !saved && !(args >> 16) && v[args & 255] == rg && v[args >> 8] == ba);
            exported = true;
        } else require(false);
    }
    throw std::runtime_error("unsupported_scoped_sample_pixel");
}
}
