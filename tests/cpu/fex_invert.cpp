#include "ps5/cpu.hpp"
#include "instruction_pattern.hpp"
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x1700000, stack = code+0x8000, sp=stack+2048;
constexpr uint64_t src=code+0x10000, dst=code+0x20000;
using Page = std::array<uint8_t, 4096>;
constexpr unsigned steps[] = {0,5,11,17,22,27,31,34,36,41,48,51,55,58,62};

auto observation(const Exit& e) {
    const auto& s = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, s.rip, s.rsp, s.fs, s.rax, s.rdi,
                    s.r11, s.rsi, s.rdx, s.rcx, s.r8, s.r9, s.rbp);
}

auto program(uint64_t pc, uint64_t out, int32_t count, bool mutate) {
    Pattern<68> p;
    constexpr uint8_t counter = uint8_t(-44), pointer = uint8_t(-40);
    p.emit({0x48,0x63,0x44,0x24,counter,0x48,0x3d});
    p.word(count);
    p.emit({0x0f,0x83}); p.branch(67);
    p.emit({0x48,0x8b,0x44,0x24,pointer,0x48,0x63,0x4c,0x24,counter,
            0x0f,0xb6,0x04,0x08,0x83,0xf0,0xff,0x88,0xc2,0x48,0x63,0x4c,0x24,counter});
    p.emit({0x48,0x8d,0x05}); p.word(int32_t(out-pc-p.cursor-4));
    p.emit({0x88,0x14,0x08,0x8b,0x44,0x24,counter,0x83,0xc0,1,0x89,0x44,0x24,counter,0xe9});
    p.branch(0);
    p.emit({0xcc});
    if (mutate) p.code[33] = 0x55;
    return p.code;
}
}

int main() {
    constexpr uint64_t gpu = code + 0x30000;
    auto ref = unicorn(), trial = fexcore();
    for (auto cpu : {ref.get(), trial.get()}) {
        cpu->map(code,8192,5);
        cpu->map(gpu,16384,6);
        cpu->protect_data(gpu,16384,6);
        for (auto base : {src,dst,stack}) cpu->map(base,4096,6);
    }
    int cases=0;
    unsigned cut=0;
    auto check = [&](unsigned budget, uint64_t from=src, uint64_t to=dst,
                     unsigned count=138, uint64_t stop=0, bool service=false,
                     uint64_t pc=code, bool mutate=false, bool lead=false) {
        ++cases;
        auto run = [&](Engine& cpu) {
            Page input{}, output{}, locals{};
            for (unsigned i=0; i<input.size(); ++i) input[i]=uint8_t(51*i+3);
            output.fill(0x55);
            std::memcpy(locals.data()+(sp-stack)-40, &from, 8);
            cpu.write(src,input);
            cpu.write(dst,output);
            cpu.write(stack,locals);
            if (lead) cpu.write(pc-3,std::array<uint8_t,3>{0x83,0xc1,1});
            cpu.write(pc,program(pc,to,count,mutate));
            const auto id=cpu.create({.rip=pc-(lead?3:0),.rsp=sp,.rax=0x1111,.rdx=0xfedcba9876543210ULL,.rcx=0xdead});
            if (service) cpu.set_service_stop(id,stop);
            auto deadline = std::chrono::steady_clock::now()+3s;
            if (cut && cpu.run(id,cut,deadline).reason != Reason::budget)
                throw std::runtime_error("expected budget before continuation");
            unsigned joins=0;
            if (from == gpu) {
                cpu.write(gpu,input);
                if (!cpu.defer_gpu_writes(std::array{GpuWriteRange{gpu+13,1}}, [&] {
                    ++joins;
                    cpu.write(gpu+13,std::array<uint8_t,1>{0xa3});
                })) throw std::runtime_error("GPU fence unavailable");
            }
            auto exit=cpu.run(id,budget,deadline,service?0:stop);
            if (from == gpu && joins != 1) throw std::runtime_error("missing GPU publication");
            return exit;
        };
        auto x=run(*ref),y=run(*trial);
        if (observation(x)!=observation(y)) throw std::runtime_error("state "+std::to_string(cases));
        Page expected{},actual{};
        for (auto base : {src,dst,stack}) {
            ref->read(base,expected);
            trial->read(base,actual);
            if (expected!=actual) throw std::runtime_error("memory "+std::to_string(cases));
        }
        return y.reason;
    };
    // Include partial slices and both sides of a complete 68-element chunk.
    for (auto budget : {1,14,15,16,1019,1020,1021,1023,1024,1025,2048,2049,4096})
        check(budget);
    trial->profile_frame(1);
    // Neither kind of stop permits an interior fast-path crossing.
    for (auto offset : steps)
        for (bool service : {false,true}) check(4096,src,dst,138,code+offset,service);
    trial->profile_frame(2);
    check(4096,src,dst,138,code+67);
    // Read and write faults must retain the completed prefix.
    check(4096,src+4081);
    check(4096,src,dst+4090);
    check(4096,src,src+1);
    check(4096,src,dst,138,0,false,code+4070);
    trial->profile_frame(3);
    // Reuse this PC with a changed XOR immediate and then restore it.
    check(4096,src,dst,138,0,false,code,true);
    trial->profile_frame(4);
    check(4096,src,dst,138,0,false,code+32,false,true);
    check(4096,src,dst,138);
    trial->profile_frame(5);
    // Resume from each interior instruction after a full 68-element chunk.
    for (cut=1020; cut<1035; ++cut)
        if (check(4096) != Reason::service) throw std::runtime_error("continuation");
    cut=0;
    if (check(4096,gpu) != Reason::service) throw std::runtime_error("GPU copy");
    uint8_t value{};
    trial->read(dst+13,{&value,1});
    if (value != 0x5c) throw std::runtime_error("stale input");
    trial->profile_frame(6);
    // With automatic discovery, the next full header must supersede the old one.
    check(4096,src,dst,138,0,false,code+512);
    trial->profile_frame(7);
    check(4096,src,dst,138);
    trial->profile_frame(8);
    ref->cancel();
    trial->cancel();
    if (check(4096) != Reason::cancelled) throw std::runtime_error("cancelled entry");
    trial->profile_frame(9);
}
