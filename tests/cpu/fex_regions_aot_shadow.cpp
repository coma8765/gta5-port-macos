// Standalone fault injection for a build with the synthetic region image.
#include "fex_static_regions.hpp"
#include <array>
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;
using namespace ps5::cpu::aot;

namespace {
enum class Fault { none, pc, reg, flags, stack, output, short_count, long_count };
constexpr uint64_t code=0x1700000, base=code+0x10000, sp=base+2048;
using GPR = std::array<uint64_t,16>;
using Bytes = std::array<uint8_t,4096>;
void check(bool value) {
    if (!value) throw std::runtime_error("shadow isolation");
}

void trial(unsigned limit, unsigned retired, Fault fault, bool alias) {
    FexMemory memory;
    auto* image=memory.map(code,4096,5);
    auto* ram=memory.map(base,4096,6);
    auto initial = GPR{};
    initial[0]=0x83;
    initial[1]=64;
    initial[4]=sp;
    initial[6]=base;
    initial[7]=alias ? base+4 : base+512;
    Bytes seed{};
    for (unsigned i=4;i<128;i+=8) seed[i]=13+i;
    std::memcpy(ram,seed.data(),seed.size());
    for (auto span : regions[0].spans) {
        check(span.pc>=code && span.pc-code<=4096-span.bytes.size());
        std::memcpy(image+(span.pc-code),span.bytes.data(),span.bytes.size());
    }

    auto regs=initial;
    uint64_t pc=code;
    uint32_t flags=2;
    uint8_t cancel=0;
    Bridge shadow("shadow");
    auto* region=shadow.find(memory,pc);
    check(region && shadow.execute(*region,memory,regs.data(),flags,pc,limit,0,0,cancel)==limit);
    check(shadow.verifying() && regs==initial && flags==2 && pc==code &&
          std::memcmp(ram,seed.data(),seed.size())==0);

    Bridge native("native");
    if (retired)
        check(native.execute(*region,memory,regs.data(),flags,pc,retired,0,0,cancel)==retired);
    const auto interrupted=retired<limit;
    switch (fault) {
    case Fault::none: break;
    case Fault::pc: ++pc; break;
    case Fault::reg: ++regs[13]; break;
    case Fault::flags: flags^=64; break;
    case Fault::stack: ram[sp-base-16]^=1; break;
    case Fault::output: ram[512]^=1; break;
    case Fault::short_count: --retired; break;
    case Fault::long_count: ++retired; break;
    }
    try {
        shadow.verify(memory,retired,pc,regs.data(),flags,0,0,interrupted);
    } catch (const std::runtime_error& e) {
        auto why = (fault==Fault::stack || fault==Fault::output)
            ? "static_shadow_memory" : fault == Fault::pc ? "static_shadow_pc" :
              fault == Fault::reg ? "static_shadow_gprs" : fault == Fault::flags ? "static_shadow_flags" :
              "static_shadow_retired";
        check(fault!=Fault::none && std::string_view(e.what())==why && !shadow.checks);
        return;
    }
    check(fault==Fault::none && !shadow.verifying() && shadow.charges==retired &&
          shadow.checks==bool(retired) && shadow.partials==bool(retired && interrupted));
}
}

int main() {
    for (unsigned n=0; n<=128; ++n)
        for (bool alias : {false,true}) trial(128,n,Fault::none,alias);
    for (auto f : {Fault::pc,Fault::reg,Fault::flags,Fault::stack,Fault::output,
                   Fault::short_count,Fault::long_count})
        trial(128,128,f,false);
}
