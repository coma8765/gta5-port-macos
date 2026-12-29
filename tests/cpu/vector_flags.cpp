#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Words = std::array<uint32_t, 8>;
using Bytes = std::array<uint8_t, 32>;
enum class Source { self, reg, memory, crossing };

void probe(Engine& cpu, uint64_t& pc, uint8_t op, bool wide, Source form,
           unsigned signs, unsigned expected, uint8_t modifier = 0) {
    constexpr uint32_t sign = 0x80000000;
    const unsigned width = wide ? 32 : 16;
    const unsigned first = op == 0x0f ? 1 : 0, last = width / 4 - 1;
    Words left{}, right{};
    // Non-sign bits, including bit 31 of each double, must not participate.
    for (unsigned i = 0; i < 8; ++i) {
        left[i] = 0x7f800001;
        right[i] = 0x7fffffff;
        if ((first && !(i & 1)) || i >= width / 4) right[i] |= sign;
    }
    left[first] |= sign;
    if (signs & 1) right[first] |= sign;
    if (signs & 2) right[last] |= sign;
    const bool fault = form == Source::crossing;
    const bool memory = fault || form == Source::memory;
    const uint8_t vex = (wide ? 0x7d : 0x79) ^ modifier;
    const uint8_t modrm = memory ? 0x0e : form == Source::self ? 0xc9 : 0xc8;
    const std::array<uint8_t, 26> bytes{
        0xc5, 0xfe, 0x6f, 0x0f,     // vmovdqu ymm1, [rdi]
        0xc5, 0xfe, 0x6f, 0x47, 32, // vmovdqu ymm0, [rdi+32]
        0xb0, 0x7f, 0x04, 2,        // 0x7f + 2 sets OF, SF, AF, PF
        0xc4, 0xe2, vex, op, modrm,
        0xc5, 0xfe, 0x7f, 0x4f, 64, // vmovdqu [rdi+64], ymm1
        0x9c, 0x58, 0xcc            // pushfq; pop rax; int3
    };
    const auto address = end - width + fault;
    cpu.write(pc, bytes);
    const auto rhs = std::bit_cast<Bytes>(right);
    cpu.write(data, std::bit_cast<Bytes>(left));
    cpu.write(data + 32, rhs);
    cpu.write(address, {rhs.data(), width - fault});
    const auto id = cpu.create({.rip=pc, .rsp=data+512, .rdi=data, .rsi=address});
    const auto result = cpu.run(id, 16, std::chrono::steady_clock::now() + 3s);
    Bytes after{};
    cpu.read(data + 64, after);
    const bool ok = fault || modifier
        ? result.reason == Reason::fault && result.state.rip == pc + 13 &&
          result.detail == (fault ? "read_unmapped" : "invalid_instruction") &&
          (!fault || result.fault_address == end)
        : result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
          (result.state.rax & 0x8d5) == expected && after == std::bit_cast<Bytes>(left);
    if (!ok) {
        std::fprintf(stderr, "op=%x vex=%x form=%d signs=%u flags=%llx expected=%x %s rip=%llx\n",
                     op, vex, int(form), signs, result.state.rax, expected, result.detail.c_str(), result.state.rip);
        throw std::runtime_error("vector flag test failed");
    }
    pc += 64;
}

void string_results(Engine& cpu, uint64_t& pc) {
    // An ordered prefix at byte 15 of a full register must set bit 15.
    // Alias the mask destination with the right input, including dirty YMMH.
    Bytes left{1,2,3}, right, expected{}, actual{};
    right.fill(0xff);
    right[15] = 1;
    expected[1] = 0x80;
    const uint8_t program[]{
        0xc5,0xfe,0x6f,0x0f,            // vmovdqu ymm1,[rdi]
        0xc5,0xfe,0x6f,0x47,32,         // vmovdqu ymm0,[rdi+32]
        0xc4,0xe3,0x79,0x61,0xc8,12,    // vpcmpestri xmm1,xmm0,12
        0x49,0x89,0xc8,                 // mov r8,rcx
        0xc4,0xe3,0x79,0x63,0xc8,12,    // vpcmpistri xmm1,xmm0,12
        0xc4,0xe3,0x79,0x62,0xc8,12,    // vpcmpistrm xmm1,xmm0,12
        0xc5,0xfe,0x7f,0x47,64,         // vmovdqu [rdi+64],ymm0
        0x9c,0x58,0xcc                  // pushfq, pop rax, int3
    };
    cpu.write(pc, program);
    cpu.write(data, left);
    cpu.write(data + 32, right);
    const auto id = cpu.create({.rip=pc, .rsp=data+512, .rax=3, .rdi=data, .rdx=16, .rcx=UINT64_MAX});
    const auto result = cpu.run(id, 16, std::chrono::steady_clock::now() + 3s);
    cpu.read(data + 64, actual);
    if (result.reason != Reason::service || result.trap_pc != pc + sizeof(program) - 1 ||
        result.state.r8 != 15 || result.state.rcx != 15 || (result.state.rax & 0x8d5) != 0x81 ||
        actual != expected) throw std::runtime_error("packed string indices, mask or flags");
    pc += 64;
}

void wide_logical(Engine& cpu) {
    // VPTEST must retain the two input banks, and must clear PF/AF/SF/OF
    // left by ADD even when just one non-sign bit decides the result.
    constexpr uint64_t text=0x200000, readonly=end+4096, writeonly=readonly+4096;
    cpu.map(text,4096,5);
    cpu.map(readonly,4096,4);
    cpu.map(writeonly,4096,2);
    const Words left{0x00010000,2,4,8,0x80000000,0x02000000,0x40000000,16};
    const Words right{1,0x40000000,0x80000000,0x8000,2,4,8,0x20000000};
    Words combined{};
    for (unsigned i=0; i<8; ++i) combined[i]=left[i]|right[i];
    constexpr uint64_t src=data+128, mask=data+160, out=data+192, argument=data+321;
    cpu.write(src,std::bit_cast<Bytes>(left));
    cpu.write(argument,std::bit_cast<Bytes>(right));
    cpu.write(readonly,std::bit_cast<Bytes>(right));
    auto deadline=[] { return std::chrono::steady_clock::now()+3s; };
    auto check=[](bool ok,int line=__builtin_LINE()) {
        if (!ok) throw std::runtime_error("wide logical mismatch at " + std::to_string(line));
    };
    auto read=[&](uint64_t at) {
        Bytes bytes{};
        cpu.read(at,bytes);
        return std::bit_cast<Words>(bytes);
    };
    uint64_t pc=text;
    for (bool alias : {false,true}) {
        const uint8_t reg = alias ? 1 : 2;
        const uint8_t program[]{
            0xb0,0x7f,0x04,2,              // mov al,127; add al,2
            0xc5,0x7d,0x6f,0x4f,32,        // ymm9 = [rdi+32]
            0xc5,0x7d,0x6f,0x5f,64,        // ymm11 = [rdi+64]
            0xc5,0x34,0x56,uint8_t(6+8*reg), // ymm9/10 = ymm9 OR [rsi]
            0xc5,0x7d,0x7f,uint8_t(2+8*reg), // [rdx] = ymm9/10
            0xc4,0x42,0x7d,0x17,uint8_t(0xc3+8*reg), // vptest ymm9/10,ymm11
            0xc5,0x7d,0x7f,0x4a,32,        // [rdx+32] = ymm9
            0xc5,0x7d,0x7f,0x5a,64,        // [rdx+64] = ymm11
            0x9c,0x58,0xcc
        };
        cpu.write(pc,program);
        const auto start=[&] {return cpu.create({.rip=pc,.rsp=data+1024,.rdi=src-32,.rsi=argument,.rdx=out});};
        for (auto lane : {0,7}) for (unsigned bits=0;bits<4;++bits) {
            Words test{};
            if (bits&1) test[lane]=lane ? 0x20000000 : 1;
            if (bits&2) test[7-lane]|=0x80;
            cpu.write(mask,std::bit_cast<Bytes>(test));
            const auto expected=((bits&1) ? 0 : 0x40) | ((bits&2) ? 0 : 1);
            auto verify=[&](const Exit& x) {
                check(x.reason==Reason::service && x.trap_pc==pc+sizeof(program)-1 &&
                      (x.state.rax&0x8d5)==expected && read(out)==combined &&
                      read(out+32)==(alias ? combined : left) && read(out+64)==test);
            };
            verify(cpu.run(start(),32,deadline()));
            constexpr unsigned ends[]{9,14,18,22,27};
            for (unsigned i=0; i<5; ++i) {
                const auto id=start();
                cpu.write(out,Bytes{});
                const auto x=cpu.run(id,i+3,deadline());
                check(x.reason==Reason::budget && x.state.rip==pc+ends[i] &&
                      read(out)==(i>=3 ? combined : Words{}));
                verify(cpu.run(id,32,deadline()));
            }
        }
        pc+=64;
    }
    // A self-test must use all bits when the two source banks coincide.
    // Exercise scaled addressing and an aligned read from a read-only page.
    const uint8_t self[]{
        0xc5,0xfd,0x6f,0x4c,0x8f,0xe0, // vmovdqa ymm1,[rdi+rcx*4-32]
        0xc4,0xe2,0x7d,0x17,0xc9,      // vptest ymm1,ymm1
        0xc5,0xfd,0x7f,0x4c,0xca,0xc0, // vmovdqa [rdx+rcx*8-64],ymm1
        0x9c,0x58,0xcc
    };
    cpu.write(pc,self);
    for (unsigned lane : {0,7,8}) {
        Words test{};
        if (lane<8) test[lane]=1;
        cpu.write(readonly,std::bit_cast<Bytes>(test));
        const auto id=cpu.create({.rip=pc,.rsp=data+1024,.rdi=readonly,.rdx=out,.rcx=8});
        const auto x=cpu.run(id,16,deadline());
        check(x.reason==Reason::service && read(out)==test && (x.state.rax&0x8d5)==(lane<8 ? 1 : 0x41));
    }
    cpu.write(readonly,std::bit_cast<Bytes>(right));
    pc+=64;
    auto reject=[&](std::initializer_list<uint8_t> op,uint64_t address,std::string_view detail) {
        std::vector<uint8_t> program(op);
        program.push_back(0xcc);
        cpu.write(pc,program);
        const auto id=cpu.create({.rip=pc,.rdi=address});
        const auto fault=cpu.run(id,16,deadline());
        if (fault.reason!=Reason::fault || fault.detail!=detail || fault.state.rip!=pc ||
            (detail!="invalid_instruction" && fault.fault_address!=address)) {
            std::fprintf(stderr,"pc=%llx at=%llx rip=%llx detail=%s fault=%llx\n",pc,address,
                         fault.state.rip,fault.detail.c_str(),fault.fault_address.value_or(0));
            throw std::runtime_error("wide logical rejection");
        }
        pc+=32;
    };
    for (uint8_t move : {0x6f,0x7f}) {
        reject({0xc5,0xfd,move,7},end-16,"unaligned_vmovdqa");
        reject({0xc5,0xfd,move,7},src+1,"unaligned_vmovdqa");
        reject({0xc5,0xfd,move,7},end,move==0x6f ? "read_unmapped" : "write_unmapped");
        reject({0xc5,0xf5,move,7},src,"invalid_instruction");
    }
    reject({0xc5,0xfd,0x7f,7},readonly,"write_protected");
    reject({0xc5,0xfd,0x6f,7},writeonly,"read_protected");
    reject({0xc5,0xfc,0x56,7},writeonly,"read_protected");
    reject({0xc5,0xfc,0x56,7},end-16,"read_unmapped");
    reject({0xc4,0xe2,0x75,0x17,0xc1},src,"invalid_instruction");
    reject({0xc4,0xe2,0x7c,0x17,0xc1},src,"invalid_instruction");
    check(read(readonly)==right && read(src)==left);
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    wide_logical(*cpu);
    auto pc = code;
    string_results(*cpu, pc);
    for (uint8_t op : {0x0e, 0x0f}) {
        for (bool wide : {false, true}) {
            probe(*cpu, pc, op, wide, Source::self, 0, 1);
            probe(*cpu, pc, op, wide, Source::reg, 0, 0x41);
            probe(*cpu, pc, op, wide, Source::reg, 1, 1);
            probe(*cpu, pc, op, wide, Source::memory, 2, 0x40);
            probe(*cpu, pc, op, wide, Source::memory, 3, 0);
            probe(*cpu, pc, op, wide, Source::crossing, 0, 0);
            for (uint8_t invalid : {0x80, 8, 1}) // W, reserved vvvv, missing 66
                probe(*cpu, pc, op, wide, Source::reg, 0, 0, invalid);
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
