#pragma once

#include "scoped_texel.hpp"
#include <bit>
#include <cmath>

namespace ps5::runtime::live_profile {
struct ScopedChainTriangle {
    std::array<std::array<float,4>,3> position{};
    uint32_t rgba{};
};

namespace scoped_detail {
// RDNA single primitive, one lane at a time. The caller binds the single
// byte-addressed buffer as s[8:9]. Every access verifies the
// reconstructed descriptor before indexing the supplied bounded snapshot.
class TriangleLane {
    using Quad = std::array<uint32_t,4>;
    std::array<uint32_t,128> s{}, v{};
    std::array<bool,128> scalar{}, vector{};
    std::span<const uint8_t> code, data;
    size_t pc{};
    uint64_t address{};
    bool allocated{};
    bool pixel{}, scc{}, compared{}, primitive{}, position{}, parameter{}, color{};

    static void require(bool valid) {
        if (!valid) throw std::runtime_error("unsupported_scoped_chain_shader");
    }
    static uint32_t read(std::span<const uint8_t> bytes, size_t offset) {
        require(offset <= bytes.size() && bytes.size()-offset >= 4 && !(offset & 3));
        uint32_t result;
        std::memcpy(&result,bytes.data()+offset,4);
        return result;
    }
    uint32_t next() {
        auto word=read(code,pc);
        pc+=4;
        return word;
    }
    uint32_t vg(unsigned i) const {
        require(i<v.size() && vector[i]);
        return v[i];
    }
    uint32_t src(unsigned i) {
        if (i<128) { require(scalar[i]); return s[i]; }
        if (i<=192) return i-128;
        if (i<=208) return 192-i;
        if (i==242) return 0x3f800000;
        if (i==255) return next();
        require(i>=256);
        return vg(i-256);
    }
    void put(unsigned i, uint32_t value) {
        require(i<v.size());
        v[i]=value;
        vector[i]=true;
    }
    void set(unsigned i, uint32_t value) {
        require(i<s.size() && (i<102 || i==106 || i==107 || i==124 || i>=126));
        s[i]=value;
        scalar[i]=true;
    }
    void descriptor() {
        require(!pixel && src(0)==uint32_t(address) && src(1)==(0x10000 | (address>>32)) &&
                src(2)==data.size() && src(3)==0x30005004);
    }
    void arithmetic(uint32_t word) {
        const unsigned op=word>>23, dst=(word>>16)&127, x=word&255, y=(word>>8)&255;
        require(x!=255 || y!=255);
        if (op==0x17d && y==3) { set(dst,src(x)); return; } // S_MOV_B32
        const uint32_t a=src(x), b=src(y);
        compared=false;
        switch(op) {
        case 0x103: set(dst,a-b); break;
        case 0x10e: set(dst,a&b); break;
        case 0x110: set(dst,a|b); break;
        case 0x11e: set(dst,a<<(b&31)); break;
        case 0x120: set(dst,a>>(b&31)); break;
        case 0x11f: case 0x121: {
            require(x<127 || x==193);
            uint64_t pair=a | (uint64_t(x==193 ? UINT32_MAX : src(x+1))<<32);
            pair=op==0x11f ? pair<<(b&63) : pair>>(b&63);
            set(dst,uint32_t(pair));
            set(dst+1,uint32_t(pair>>32));
            break;
        }
        case 0x127: { // S_BFE_U32
            const unsigned width=(b>>16)&127;
            require(width<=32);
            set(dst,(a>>(b&31)) & uint32_t((uint64_t{1}<<width)-1));
            break;
        }
        default: require(false);
        }
    }
    void export_values(uint32_t control, uint32_t regs) {
        if (control==0x941) { // PRIM with the original connectivity
            require(!pixel && allocated && src(126)==1 && !src(127) && !primitive && !regs && vg(0)==(1u<<10 | 2u<<20));
            primitive=true;
        } else if (control==0x8cf || control==0x20f) {
            require(!pixel && primitive && src(126)==7 && !src(127) && !parameter && (control==0x8cf)==!position);
            auto& output=position ? attribute : clip;
            for (unsigned i=0;i<4;++i) {
                output[i]=vg((regs>>(8*i))&255);
                require(std::isfinite(std::bit_cast<float>(output[i])));
            }
            if (position) parameter=true;
            else position=true;
        } else {
            require(pixel && control==0x1c0f && !color && !(regs>>16));
            for (unsigned i=0;i<4;++i) {
                const auto pair=vg((regs>>(8*(i/2)))&255);
                const auto half=uint16_t(pair>>(16*(i%2)));
                const unsigned exp=(half>>10)&31;
                require(exp!=31);
                // Binary16 subnormals all round to zero in UNORM8.
                const uint32_t bits=(!exp || (half&0x8000)) ? 0 :
                    ((exp+112)<<23) | ((half&1023u)<<13);
                rgba |= uint32_t(texel_unorm8(bits))<<(8*i);
            }
            color=true;
        }
    }
public:
    Quad clip{}, attribute{};
    uint32_t rgba{};
    TriangleLane(std::span<const uint8_t> program, std::span<const uint8_t> buffer, unsigned lane,uint64_t base)
        : code(program), data(buffer),address(base) {
        require(!buffer.empty() && buffer.size()<=0xfffff0 && !(buffer.size()&15) && lane<3);
        set(3,0x103); // one primitive, three vertices
        require(!(base&15) && base<=(1ull<<48)-buffer.size());
        set(8,uint32_t(base>>4));
        set(9,uint32_t(base>>36) | (uint32_t(buffer.size()>>4)<<12));
        put(0,1u<<10 | 2u<<20);
        put(5,lane);
    }
    TriangleLane(std::span<const uint8_t> program, Quad flat)
        : code(program), pixel(true), attribute(flat) { set(2,0); }

    void run() {
        for (unsigned steps=0;steps<256;++steps) {
            const auto word=next(), op=word>>16;
            const auto dest=(word>>17)&255;
            // A primitive export uses lane 0. Every subsequent vector
            // operation must execute for exactly the three active vertices.
            if (!pixel && ((word>>30)==0 || (word>>30)==1 || (word>>28)==0xd || (word>>28)==0xe))
                require(primitive && src(126)==7 && !src(127));
            if (word==0xbf810000) {
                require(pixel ? color : position && parameter);
                return;
            }
            if (op==0xbfa0 || op==0xbf80 || op==0xbf8c) continue; // prefetch, nop, waitcnt
            if (word==0xbf900009) {
                require(!pixel && !allocated && src(124)==0x1003);
                allocated=true;
            } else if (op==0xbf07) { // S_CMP_LG_U32
                const auto lhs=src(word&255);
                scc=lhs!=src((word>>8)&255);
                compared=true;
            } else if (op==0xbf85) {
                require(compared && !(word&0x8000));
                if (scc) pc+=4*(word&0xffff);
                compared=false;
            } else if (op==0xf800) {
                export_values(word&0xffff,next());
            } else if ((word&0xffffe03f)==0xf4200000) {
                descriptor();
                const auto address=next();
                require((address&0xffe00000)==0xfa000000);
                set((word>>6)&127,read(data,address&0x1fffff));
            } else if ((word&0xfe01fe00)==0x7e000200) { // V_MOV_B32
                put(dest,src(word&511));
            } else if ((word&0xffffff00)==0xd5690000) { // V_MUL_LO_U32
                const auto args=next();
                require(!(args>>18) && (args&511)!=255 && (args>>9)!=255);
                const auto a=src(args&511);
                put(word&255,a*src(args>>9));
            } else if ((word>>25)==0x25) { // V_ADD_NC_U32
                put(dest,src(word&511)+vg((word>>9)&255));
            } else if (word==0xe03c1000 || word==0xe0381000) {
                descriptor();
                const auto args=next();
                require((args>>16)==0x8000);
                const size_t offset=vg(args&255);
                for (unsigned i=0;i<(word==0xe03c1000 ? 3u : 4u);++i)
                    put(((args>>8)&255)+i,read(data,offset+4*i));
            } else if ((word&0xfc03fcff)==0xc8020002) {
                require(pixel && src(124)==0);
                put((word>>18)&255,attribute[(word>>8)&3]); // V_INTERP_MOV P0
            } else if ((word>>25)==0x2f) {
                require(pixel && (word&256));
                const auto lo=vg(word&255), hi=vg((word>>9)&255);
                put(dest,texel_half_rtz(lo) | (uint32_t(texel_half_rtz(hi))<<16));
            } else {
                require((word>>30)==2);
                arithmetic(word);
            }
        }
        require(false);
    }
};
}

inline ScopedChainTriangle run_scoped_chain_shader(std::span<const uint8_t> vs,
        std::span<const uint8_t> ps, std::span<const uint8_t> data, uint64_t address=0) {
    ScopedChainTriangle result;
    for (unsigned i=0;i<3;++i) {
        scoped_detail::TriangleLane vertex(vs,data,i,address);
        vertex.run();
        result.position[i]=std::bit_cast<std::array<float,4>>(vertex.clip);
        if (!i) {
            scoped_detail::TriangleLane pixel(ps,vertex.attribute);
            pixel.run();
            result.rgba=pixel.rgba;
        }
    }
    return result;
}
}
