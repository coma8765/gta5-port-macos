#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code=0x190000, data=code+4096, end=data+4096;
using Bytes=std::array<uint8_t,32>;
using Words=std::array<uint32_t,8>;
using Singles=std::array<float,8>;
using Doubles=std::array<double,4>;
enum class Operand { reg, memory, split };

void check(Engine& cpu, uint64_t& pc, std::initializer_list<uint8_t> op,
           Bytes left, Bytes right, Bytes expected, Operand form=Operand::reg,
           unsigned width=16, uint32_t mode=0x1f80, uint32_t flags=0) {
    const bool fault=form==Operand::split;
    std::vector<uint8_t> program{
        0xc5,0xfe,0x6f,0x07,              // ymm0 = [rdi]
        0xc5,0xfe,0x6f,0x67,32,           // ymm4 = [rdi+32]
        0xc5,0xfe,0x6f,0x6f,96,           // ymm5 starts clear
        0x0f,0xae,0x57,64};               // ldmxcsr [rdi+64]
    const auto site=pc+program.size();
    program.insert(program.end(),op);
    const auto dst=uint8_t((*(op.end()-1)>>3)&7);
    program.insert(program.end(),{0xc5,0xfe,0x7f,uint8_t(dst*8+7),0xcc});
    cpu.write(pc,program);
    cpu.write(data,left);
    cpu.write(data+32,right);
    cpu.write(data+64,std::bit_cast<std::array<uint8_t,4>>(mode));
    const auto address=end-width+fault;
    if (form!=Operand::reg) cpu.write(address,{right.data(),width-fault});
    const auto id=cpu.create({.rip=pc,.rdi=data,.rsi=address});
    auto x=cpu.run(id,12,std::chrono::steady_clock::now()+3s);
    Bytes bytes{};
    cpu.read(data,bytes);
    const bool split_ps=*(op.end()-2)==0x7d && (*(op.end()-3)&3)==3;
    const bool ok=fault
        ? x.reason==Reason::fault && x.detail=="read_unmapped" && x.state.rip==site &&
          x.fault_address==(split_ps ? end : address) && bytes==left
        : x.reason==Reason::service && x.trap_pc==pc+program.size()-1 && bytes==expected &&
          cpu.jump_state(id).mxcsr==(mode|flags);
    if (!ok) {
        std::fprintf(stderr,"case=%llu op=%x rip=%llx %s mxcsr=%x got=%x expected=%x\n",
            (pc-code)/32,*(op.end()-2),x.state.rip,x.detail.c_str(),cpu.jump_state(id).mxcsr,
            std::bit_cast<Words>(bytes)[0],std::bit_cast<Words>(expected)[0]);
        throw std::runtime_error("horizontal or scalar vector mismatch");
    }
    pc+=32;
}

template<class Float,class Word>
void extrema(Engine& cpu, uint64_t& pc) {
    constexpr auto sign=Word{1}<<(8*sizeof(Word)-1);
    constexpr auto pos=std::bit_cast<Word>(Float{3}), neg=Word(pos|sign);
    constexpr auto qnan=Word(sizeof(Word)==4 ? 0xffc01357ull : 0xfff8000000001357ull);
    constexpr auto snan=Word(sizeof(Word)==4 ? 0x7f801357ull : 0x7ff0000000001357ull);
    using Lanes=std::array<Word,32/sizeof(Word)>;
    for (bool maximum : {true,false}) {
        const auto opcode=uint8_t(maximum ? 0x5f : 0x5d);
        auto run=[&](Word a,Word b,Word result,Operand form=Operand::reg,
                     uint32_t mode=0x1f84,uint32_t flags=0) {
            Lanes first{}, second{};
            first.fill(0x1212);
            first[0]=a;
            second.fill(0x3434);
            second[0]=b;
            auto expected=first;
            expected[0]=result;
            std::fill(expected.begin()+16/sizeof(Word),expected.end(),0);
            // Register form uses ymm4,ymm0; memory form uses ymm0,[rsi].
            const bool reg=form==Operand::reg;
            const auto vex=uint8_t((reg ? 0xda : 0xfa) | (sizeof(Word)==8));
            check(cpu,pc,{0xc5,vex,opcode,uint8_t(reg ? 0xe8 : 0x2e)},
                  std::bit_cast<Bytes>(reg ? second : first),std::bit_cast<Bytes>(reg ? first : second),
                  std::bit_cast<Bytes>(expected),form,sizeof(Word),mode,flags);
        };
        run(pos,neg,maximum ? pos : neg);
        run(neg,pos,maximum ? pos : neg,Operand::memory);
        run(neg,pos,0,Operand::split);
        run(0,sign,sign);
        run(sign,0,0);
        run(qnan,pos,pos,Operand::reg,0x1f84,1);
        run(pos,snan,snan,Operand::memory,0x1f84,1);
        run(maximum ? neg : pos,1,1,Operand::reg,0xff80,2); // FTZ, round toward zero
        run(maximum ? neg : pos,sign|1,sign,Operand::memory,0x1fc0);
    }
}

void horizontal(Engine& cpu, uint64_t& pc) {
    // The old destination is unrelated to both inputs, including its upper half.
    check(cpu,pc,{0xc5,0xfb,0x7d,0xe0},std::bit_cast<Bytes>(Singles{4,5,6,7}),
          std::bit_cast<Bytes>(Singles{1e-5f,0,0,0,1,2,3,4}),std::bit_cast<Bytes>(Singles{-1,-1,-1,-1}));
    for (bool wide : {false,true}) for (bool single : {true,false}) {
        auto left=single ? std::bit_cast<Bytes>(Singles{9,7,1,4,12,8,3,15})
                         : std::bit_cast<Bytes>(Doubles{9,7,12,8});
        auto right=single ? std::bit_cast<Bytes>(Singles{3,8,1,7,9,1,0,3})
                          : std::bit_cast<Bytes>(Doubles{3,8,9,1});
        auto expected=single ? std::bit_cast<Bytes>(Singles{2,-3,-5,-6,4,-12,8,-3})
                             : std::bit_cast<Bytes>(Doubles{2,-5,4,8});
        if (!wide) std::fill(expected.begin()+16,expected.end(),0);
        const auto vex=uint8_t((single?0xfb:0xf9)|(wide?4:0));
        for (auto reg : {0xc4,0xe4,0xec})
            check(cpu,pc,{0xc5,vex,0x7d,uint8_t(reg)},left,right,expected);
        for (auto form : {Operand::memory,Operand::split})
            check(cpu,pc,{0xc4,0xe1,vex,0x7d,0x26},left,right,expected,form,wide ? 32 : 16);
    }
    check(cpu,pc,{0xc5,0xfb,0x7d,0xe4},std::bit_cast<Bytes>(Words{0x7f801234}),{},
          std::bit_cast<Bytes>(Words{0x7fc01234}),Operand::reg,16,0x1f84,1);
}
}

int main(int argc,char** argv) try {
    auto cpu=argc==2 && std::string_view(argv[1])=="--fex" ? fexcore() : unicorn();
    enable_scoped_vdivss(*cpu);
    cpu->map(code,4096,5);
    cpu->map(data,4096,6);
    auto pc=code;
    horizontal(*cpu,pc);
    extrema<float,uint32_t>(*cpu,pc);
    extrema<double,uint64_t>(*cpu,pc);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what())=="unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr,"%s\n",error.what());
    return 1;
}
