#include "arm_flags.hpp"
#include <cstdio>
#include <random>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace {
using namespace ps5::cpu::integer;
static_assert(sizeof(ArmFlags) == sizeof(uint32_t));
static_assert(!std::is_convertible_v<ArmFlags, uint32_t>, "old typed locals must fail closed");

template<std::size_t... C>
bool conditions(ArmFlags actual, uint32_t expected, std::index_sequence<C...>) {
    return ((cond(actual, C) == cond(expected, C)) && ...);
}

// Exercise the generated CMP/Jcc shape with the arithmetic result dead.
template<unsigned Bits>
[[gnu::noinline]] bool less(uint64_t a, uint64_t b) {
    ArmFlags flags{0};
    add(flags, a, b, Bits, true);
    return cond(flags, 12);
}

template<unsigned Bits>
void check(uint64_t a, uint64_t b, uint32_t incoming) {
    uint32_t flags = incoming;
    ArmFlags actual{incoming};
    auto verify = [&](const char* op, uint64_t ref = 0, uint64_t got = 0) {
        const auto restored = (incoming & ~ArmFlags::mask) | uint32_t(actual);
        if (ref != got || flags != restored || !conditions(actual, flags, std::make_index_sequence<16>{})) {
            std::fprintf(stderr, "%s width=%u a=%llx b=%llx incoming=%x expected=%x got=%x\n",
                         op, Bits, (unsigned long long)a, (unsigned long long)b, incoming, flags, restored);
            throw std::runtime_error("native flag mismatch");
        }
    };
    verify("entry");
    // Each possible partial exit exposes the current flags, including when
    // the next narrower instruction replaces only part of its destination.
    const uint64_t changed = add(actual, a, b, Bits);
    verify("add before narrow inc", add(flags, a, b, Bits), changed);
    verify("narrow inc", add(flags, changed, 1, 8, false, true),
                         add(actual, changed, 1, 8, false, true));
    verify("narrow dec", add(flags, changed, 1, 16, true, true),
                         add(actual, changed, 1, 16, true, true));
    actual = flags = incoming;
    verify("inc", add(flags,a,1,Bits,false,true), add(actual,a,1,Bits,false,true));
    verify("dec", add(flags,b,1,Bits,true,true), add(actual,b,1,Bits,true,true));
    verify("add", add(flags,a,b,Bits), add(actual,a,b,Bits));
    verify("sub", add(flags,a,b,Bits,true), add(actual,a,b,Bits,true));
    verify("cmp/jl", cond(flags,12), less<Bits>(a,b));
    flags = (flags & ~1u) | (b & 1);
    actual = (actual & ~1u) | (b & 1);
    verify("bt");
    flags = (flags & ~0x841u) | (a ? 0u : 64u);
    actual = (actual & ~0x841u) | (a ? 0u : 64u);
    verify("bextr");
    verify("logic", logic(flags,a ^ b,Bits), logic(actual,a ^ b,Bits));
    flags |= 0x801u;
    actual |= 0x801u;
    verify("imul overflow");
    flags = (flags & ~0x8d5u) | 64u;
    actual = (actual & ~0x8d5u) | 64u;
    verify("fp equal");
}

template<unsigned Bits>
void exercise(std::mt19937_64& random) {
    constexpr auto sign = uint64_t{1} << (Bits-1);
    constexpr uint64_t edges[]{0,1,7,8,15,16,127,128,255,sign-1,sign,sign+1,mask(Bits)-1,mask(Bits),UINT64_MAX};
    for (auto a : edges)
        for (auto b : edges) {
            check<Bits>(a,b,0);
            check<Bits>(a,b,UINT32_MAX);
        }
    for (unsigned i = 0; i < 32768; ++i) {
        const auto a = random(), b = random();
        check<Bits>(a,b,uint32_t(random()));
    }
}
}

int main() try {
    std::mt19937_64 random(0xbaced);
    for (unsigned f = 0; f < 4096; ++f) check<8>(f,~f,f);
    exercise<8>(random);
    exercise<16>(random);
    exercise<32>(random);
    exercise<64>(random);
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_flags: %s\n",e.what());
    return 1;
}
