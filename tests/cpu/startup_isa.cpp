#include "ps5/cpu.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iostream>
#include <random>
#include <string_view>

#include "startup_isa.inc"

namespace {
using namespace ps5::cpu;
constexpr uint64_t code = 0x100000, data = 0x200000, edge = data + 4096;
using D = std::array<uint32_t,8>;
using Q = std::array<uint64_t,4>;
using B = std::array<uint8_t,32>;
using W = std::array<uint16_t,16>;
using State = std::array<D,5>;
template<class T> using Raw = std::array<uint8_t,sizeof(T)>;
template<class T> T read(Engine& e, uint64_t pc) {
    Raw<T> raw{};
    e.read(pc, raw);
    return std::bit_cast<T>(raw);
}
void require(bool ok, const char* s) {
    if (!ok) throw std::runtime_error(s);
}
Exit step(Engine& e, unsigned t) {
    auto x = e.run(t, 64, std::chrono::steady_clock::now() + std::chrono::seconds(3));
    if (x.reason != Reason::service)
        throw std::runtime_error(x.detail + " at guest offset " + std::to_string(x.state.rip - code));
    return x;
}

// Scalar oracle independent of either x86 backend. Compare all 256 bits,
// including upper-lane clearing, and the complete destination memory.
constexpr const char* cases[] = {
    "vpmovsxbq", "vpmovzxwq", "vpmaskmovd load", "vpmaskmovd store", "vpsignb",
    "vpermq", "vpmuludq", "vpcmpgtq", "vpackssdw", "vblendvps",
    "vpbroadcastq", "vpaddq", "vextracti128", "vpsllvd", "vpmovzxwd",
    "vpsllq", "vpslld", "vpxor", "vpor", "vpshufd",
    "vpcmpeqd", "vpbroadcastb", "vpbroadcastd", "vpcmpeqb", "vpunpckldq",
    "vpmovsxbq xmm mem", "vpmovzxwq xmm mem", "vpmaskmovd xmm load", "vpmaskmovd xmm store",
    "vpsignb xmm", "vpmovsxbq ymm mem", "vpmovzxwq ymm mem", "vextractf128",
    "vshufps", "vxorps", "vorps", "vpinsrd", "vmovdqa",
    "vsubpd", "vhaddpd", "vdivsd", "vdivss", "vaddss", "vmulss",
    "vmovss", "vmovsd", "vcvtsi2ss", "vptest", "vpmovmskb", "vmovmskps",
    "vpextrb", "vldmxcsr/vstmxcsr"
};

D expected(unsigned n, State& seed, D& memory) {
    auto& [a,b,mask,out,extra] = seed;
    auto x = std::bit_cast<Q>(a), y = std::bit_cast<Q>(b);
    auto u = std::bit_cast<B>(a), v = std::bit_cast<B>(b);
    auto w = std::bit_cast<W>(a);
    Q q{};
    D d{};
    B bytes{};
    W words{};
    switch (n) {
    case 0: case 25: case 30:
        for (unsigned i=0; i<(n==25?2u:4u); ++i)
            q[i] = uint64_t(int8_t(std::bit_cast<B>(n ? memory : a)[i]));
        return std::bit_cast<D>(q);
    case 1: case 26: case 31:
        for (unsigned i=0; i<(n==26?2u:4u); ++i)
            q[i] = std::bit_cast<W>(n==1 ? a : memory)[i];
        return std::bit_cast<D>(q);
    case 2: case 27:
        for (unsigned i=0; i<(n==2?8u:4u); ++i) if (mask[i]>>31) d[i]=memory[i];
        return d;
    case 3: case 28:
        for (unsigned i=0; i<(n==3?8u:4u); ++i) if (mask[i]>>31) memory[i]=a[i];
        return a;
    case 4: case 29:
        for (unsigned i=0; i<(n==4?32u:16u); ++i)
            bytes[i] = !v[i] ? 0 : v[i] < 128 ? u[i] : uint8_t(-u[i]);
        return std::bit_cast<D>(bytes);
    case 5: return std::bit_cast<D>(Q{x[1],x[2],x[3],x[0]});
    case 6: case 7: case 10: case 11: case 15:
        for (unsigned i=0; i<4; ++i) {
            if (n==6) q[i]=uint64_t(a[2*i])*b[2*i];
            if (n==7) q[i]=int64_t(x[i])>int64_t(y[i]) ? UINT64_MAX : 0;
            if (n==10) q[i]=x[0];
            if (n==11) q[i]=x[i]+y[i];
            if (n==15) q[i]=x[i]<<37;
        }
        return std::bit_cast<D>(q);
    case 8:
        for (unsigned i=0; i<16; ++i)
            words[i]=uint16_t(std::clamp(int32_t((i&4?b:a)[(i/8)*4+i%4]),-32768,32767));
        return std::bit_cast<D>(words);
    case 12: case 32: return D{a[4],a[5],a[6],a[7]};
    case 21: bytes.fill(u[0]); return std::bit_cast<D>(bytes);
    case 23:
        for (unsigned i=0; i<32; ++i) bytes[i]=u[i]==v[i]?255:0;
        return std::bit_cast<D>(bytes);
    case 36: return D{a[0],a[1],7,a[3]};
    case 37: return b;
    case 38: case 39: case 40: {
        // Exactly representable, nonzero operands under round-to-nearest.
        using F = std::array<double,4>;
        a=std::bit_cast<D>(F{12,-8,3,4});
        b=std::bit_cast<D>(F{4,-2,1,2});
        return std::bit_cast<D>(n==38?F{8,-6}:n==39?F{4,2}:F{3,-8});
    }
    case 41: case 42: case 43: case 46: {
        a[0]=std::bit_cast<uint32_t>(12.f);
        b[0]=std::bit_cast<uint32_t>(4.f);
        float z=n==41?3.f:n==42?16.f:n==43?48.f:7.f;
        return D{std::bit_cast<uint32_t>(z),a[1],a[2],a[3]};
    }
    case 44: return D{b[0],a[1],a[2],a[3]};
    case 45: return D{b[0],b[1],a[2],a[3]};
    case 47: {
        bool z=true, c=true;
        for (unsigned i=0; i<8; ++i) {
            z &= !(a[i]&b[i]);
            c &= !(~a[i]&b[i]);
        }
        return D{2u | unsigned(c) | (unsigned(z)<<6)};
    }
    case 48: case 49:
        for (unsigned i=0; i<(n==48?32u:8u); ++i)
            d[0] |= (n==48?uint32_t(u[i]>>7):a[i]>>31)<<i;
        return d;
    case 50: return D{u[7]};
    case 51: extra[0]=a[0]=0x1f80; return a;
    default:
        for (unsigned i=0; i<8; ++i) {
            switch (n) {
            case 9: d[i]=mask[i]>>31?b[i]:a[i]; break;
            case 13: d[i]=mask[i]<32?a[i]<<mask[i]:0; break;
            case 14: d[i]=w[i]; break;
            case 16: d[i]=a[i]<<13; break;
            case 17: case 34: d[i]=a[i]^b[i]; break;
            case 18: case 35: d[i]=a[i]|b[i]; break;
            case 19: d[i]=a[i^3]; break;
            case 20: d[i]=a[i]==b[i]?UINT32_MAX:0; break;
            case 22: d[i]=a[0]; break;
            case 24: d[i]=(i&1?b:a)[(i&4)+(i%4)/2]; break;
            case 33: d[i]=(i&2?b:a)[i^3]; break;
            default: throw std::runtime_error("missing oracle");
            }
        }
        return d;
    }
}

void memory_edges(Engine& e) {
    // Place only the actual operand bytes in the last mapped page.
    for (unsigned n : {25, 26, 30, 31}) {
        const unsigned width = n == 25 ? 2 : n == 31 ? 8 : 4;
        const auto t = e.create({.rip=code + 64*n, .rdi=data, .rsi=edge-width});
        State seed{};
        D memory{0xfe0180ff, 0xffffc3ab};
        e.write(data, std::bit_cast<Raw<State>>(seed));
        auto bytes = std::bit_cast<B>(memory);
        e.write(edge-width, std::span(bytes).first(width));
        step(e, t);
        require(read<D>(e, data+96)==expected(n,seed,memory), "widening operand size");
    }
    for (unsigned n : {2, 3, 27, 28}) {
        const auto t = e.create({.rip=code + 64*n, .rdi=data, .rsi=edge-4});
        State seed{};
        seed[0] = {1,2,3,4,5,6,7,8};
        seed[2][0] = UINT32_MAX;
        D memory{19};
        e.write(data, std::bit_cast<Raw<State>>(seed));
        e.write(edge-4, std::bit_cast<Raw<uint32_t>>(memory[0]));
        step(e,t);
        auto value = expected(n,seed,memory);
        require(read<D>(e,data+96)==value && read<uint32_t>(e,edge-4)==memory[0],
                "mask did not suppress disabled lanes");
        seed[2][1] = 0x80000000;
        e.write(data, std::bit_cast<Raw<State>>(seed));
        e.write(edge-4, std::bit_cast<Raw<uint32_t>>(uint32_t{19}));
        auto x = e.run(t,64,std::chrono::steady_clock::now()+std::chrono::seconds(3));
        require(x.reason==Reason::fault && x.fault_address==edge &&
                read<uint32_t>(e,edge-4)==19 && read<State>(e,data)==seed,
                "enabled lane fault or partial store");
    }
}

void vectors(Engine& e) {
    std::mt19937 random(0xa42);
    unsigned errors=0;
    for (unsigned n=0; n<std::size(cases); ++n) try {
        const auto t=e.create({.rip=code+64*n, .rsp=data+2048, .rdi=data, .rsi=data+257, .rdx=7});
        for (unsigned sample=0; sample<16; ++sample) {
            State seed{};
            for (auto& part:seed) for (auto& lane:part) lane=random();
            D bytes{};
            for (auto& lane:bytes) lane=random();
            if (sample==0) {
                seed[0]={0x7fff80ff,32767,32768,0x80000000,0xffff8000,0xffff7fff,0,1};
                seed[1]={0x00ff007f,32767,0,UINT32_MAX,0,0xffff7fff,1,0};
                seed[2]={0,1,31,32,255,UINT32_MAX,0x80000000,3};
            } else if (sample==1) seed[1]={};
            else if (sample==2) seed[1]=seed[0];
            D result=bytes;
            auto wanted=expected(n,seed,result);
            if (n==51) seed[4][0]=0;
            e.write(data,std::bit_cast<Raw<State>>(seed));
            e.write(data+257,std::bit_cast<B>(bytes));
            step(e,t);
            seed[3]=wanted;
            if (n==51) seed[4][0]=0x1f80;
            auto actual=read<State>(e,data);
            if (actual!=seed || read<D>(e,data+257)!=result) {
                for (unsigned i=0; i<8; ++i) if (actual[3][i]!=seed[3][i])
                    std::cerr << "lane " << i << " got=" << actual[3][i] << " expect=" << seed[3][i] << ' ';
                throw std::runtime_error("lane or memory mismatch");
            }
        }
    } catch (const std::exception& error) {
        std::cerr << cases[n] << ": " << error.what() << '\n';
        ++errors;
    }
    require(!errors,"vector differential failures");
    memory_edges(e);
    std::cout << std::size(cases) << " vector cases, 16 samples each\n";
}

void atomics(Engine& e) {
    using Pair=std::array<uint64_t,2>;
    constexpr unsigned workers=4;
    for (unsigned op=0; op<3; ++op) {
        std::array<unsigned,workers> ids{};
        for (unsigned i=0; i<workers; ++i)
            ids[i]=e.create({.rip=code+4096+op*128, .rsp=data+1024+i*512, .rdi=data});
        Pair expected{UINT64_MAX-4, 3};
        e.write(data,std::bit_cast<Raw<Pair>>(expected));
        for (unsigned round=0; round<32; ++round) {
            auto old=expected;
            for (unsigned phase=0; phase<3; ++phase) {
                for (unsigned i=0; i<workers; ++i) {
                    auto x=step(e,ids[(round+i)%workers]).state;
                    if (op==2) {
                        if (!phase) require(x.rax==expected[0],"xadd ticket");
                        expected[0]+=phase==0?1:phase==1?7:UINT64_MAX;
                    } else {
                        if (phase==1 && !i) {
                            ++expected[0];
                            if (op==1) --expected[1];
                        }
                        const auto& observed=(phase && i)?expected:old;
                        require(x.rax==observed[0] && (!op || x.rdx==observed[1]),"cmpxchg observation");
                        if (phase==2) require((x.r8&255)==unsigned(!i),"cmpxchg ZF after switch");
                    }
                    require(read<Pair>(e,data)==expected,"atomic memory");
                }
            }
        }
    }
    std::cout << "4 logical workers, 32 rotations, 5 locked forms\n";
}
}

int main(int argc, char** argv) try {
    require(argc==2 && fexcore_primary_available(),"checked FEX required");
    bool failed=false;
    for (bool fex:{false,true}) try {
        auto engine=fex?fexcore():unicorn();
        enable_scoped_vdivss(*engine);
        engine->map(code,8192,5);
        engine->map(data,4096,6);
        engine->write(code,startup_isa_bin);
        if (std::string_view(argv[1])=="vectors") vectors(*engine);
        else if (std::string_view(argv[1])=="atomics") atomics(*engine);
        else return 2;
    } catch (const std::exception& error) {
        std::cerr << (fex?"FEXCore":"Unicorn") << ": " << error.what() << '\n';
        failed=true;
    }
    return failed;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
