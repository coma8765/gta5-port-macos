#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <bit>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, data = 0x100008000, extent = 16384;
constexpr auto loop = code, handoff = code + 64, load = code + 128, store = code + 144;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto registers(const Registers& r) {
    return std::tie(r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Pair {
    std::unique_ptr<Engine> control = unicorn(), trial;
    unsigned a{}, b{};

    explicit Pair(bool aot) : trial(fexcore(aot)) {
        constexpr uint8_t counter[]{
            0x48,0x8b,0x07,       // mov rax,[rdi]
            0x48,0x01,0xd0,       // add rax,rdx
            0x48,0x89,0x07,       // mov [rdi],rax
            0x48,0x29,0xd1,       // sub rcx,rdx
            0x48,0x39,0xf1,       // cmp rcx,rsi
            0x75,0xef,            // jne loop
            0xeb,0x01,0xcc,       // jmp past first int3
            0x49,0x89,0xc0,0xcc,  // mov r8,rax ; int3
            0x4c,0x01,0xc0,0xcc,  // add rax,r8 ; int3
        };
        constexpr uint8_t mixed[]{
            0x4c,0x8d,0x4c,0xcf,0xf8, // lea r9,[rdi+rcx*8-8]
            0x49,0x89,0x01,           // mov [r9],rax
            0x48,0x0f,0xc8,           // bswap rax (unsupported)
            0x49,0x8b,0x11,           // mov rdx,[r9]
            0x48,0x01,0xd0,0xcc,      // add rax,rdx ; int3
        };
        for (auto* e : {control.get(), trial.get()}) {
            e->map(code, 4096, 5);
            e->map(data, extent, 6);
            e->protect_data(data, extent, 6);
            e->write(loop, counter);
            e->write(handoff, mixed);
            e->write(load, std::array<uint8_t, 4>{0x48,0x8b,0x07,0xcc});
            e->write(store, std::array<uint8_t, 4>{0x48,0x89,0x07,0xcc});
        }
    }

    void start(Registers state) {
        a = control->create(state);
        b = trial->create(state);
    }

    Exit step(uint64_t budget, Reason why, uint64_t stop = 0) {
        const auto limit = std::chrono::steady_clock::now() + 5s;
        auto x = control->run(a, budget, limit, stop);
        auto y = trial->run(b, budget, limit, stop);
        if (x.reason != why || y.reason != why || x.detail != y.detail ||
            x.fault_address != y.fault_address || x.trap_pc != y.trap_pc ||
            registers(x.state) != registers(y.state)) {
            std::fprintf(stderr, "budget=%llu rip=%llx/%llx details=%s/%s\\n",
                         budget, x.state.rip, y.state.rip, x.detail.c_str(), y.detail.c_str());
            throw std::runtime_error("region exit mismatch");
        }
        std::array<uint8_t, extent> left{}, right{};
        control->read(data, left);
        trial->read(data, right);
        check(left == right, "guest write mismatch");
        return y;
    }
};

void mixed_reentry(Pair& p) {
    // Alternate a short integer span and a VEX boundary for enough
    // iterations to revisit cooled entries. All handoffs are optional.
    constexpr auto entry = code + 3584;
    constexpr uint8_t ops[]{
        0x48,0x01,0xd0,       // add rax,rdx
        0xc5,0xf8,0x57,0xc0,  // vxorps xmm0,xmm0,xmm0
        0x48,0x29,0xf1,       // sub rcx,rsi
        0x75,0xf4,            // jne entry
        0xcc,
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, ops);
    p.start({.rip = entry, .rax = 2, .rsi = 1, .rdx = 3, .rcx = 300});
    for (int i = 0; i < 9; ++i) p.step(128, Reason::budget);
    auto stopped = p.step(128, Reason::stopped, entry + 3);
    check(stopped.state.rax == 869 && stopped.state.rcx == 12, "mixed stop state");
    p.step(1, Reason::budget);
    auto end = p.step(47, Reason::service);
    check(end.state.rax == 902 && !end.state.rcx, "mixed reentry budget");
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(entry + 1, std::array<uint8_t, 1>{0x29});
    p.start({.rip = entry, .rax = 100, .rsi = 1, .rdx = 3, .rcx = 2});
    check(p.step(128, Reason::service).state.rax == 94, "mixed entry code invalidation");

    // Train an unsupported first instruction, then change the checkpoint,
    // budget and faulting address while the same PC is still retained.
    constexpr uint8_t blocked[]{0x48,0x0f,0xc8, 0x48,0x8b,0x17, 0xcc}; // bswap rax; mov rdx,[rdi]; int3
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, blocked);
    p.start({.rip = entry, .rax = 1, .rdi = data});
    p.step(128, Reason::service);
    p.start({.rip = entry, .rax = 2, .rdi = data});
    p.step(128, Reason::stopped, entry);
    check(p.step(1, Reason::budget).state.rax == 2ULL << 56, "retained primary budget");
    p.step(2, Reason::service);
    p.start({.rip = entry, .rax = 3, .rdi = data + extent});
    auto fault = p.step(128, Reason::fault);
    check(fault.state.rax == 3ULL << 56 && fault.state.rip == entry + 3 &&
          fault.fault_address == data + extent, "retained primary fault");
}

void stack_and_services(Pair& p) {
    constexpr auto entry = code + 384, callee = entry + 13, top = data + extent;
    constexpr uint8_t program[]{
        0x41,0x50,             // push r8
        0xe8,6,0,0,0,          // call callee
        0x41,0x59,             // pop r9
        0x4c,0x01,0xc8,0xcc,   // add rax,r9 ; int3
        0x52,0x58,0xc3,        // callee: push rdx ; pop rax ; ret
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    constexpr Registers start{.rip = entry, .rsp = top, .rdx = 23, .r8 = 0x100000002};
    for (unsigned split = 0; split < 8; ++split) {
        p.start(start);
        if (split) p.step(split, Reason::budget);
        auto out = p.step(8 - split, Reason::service);
        check(out.state.rsp == top && out.state.rax == start.r8 + start.rdx &&
              out.state.r9 == start.r8 && out.trap_pc == entry + 12, "call stack or return value");
    }

    // A previously linked call must stop before the first callee instruction.
    p.start(start);
    p.control->set_service_stop(p.a, callee);
    p.trial->set_service_stop(p.b, callee);
    auto service = p.step(2, Reason::stopped);
    check(service.state.rip == callee && service.state.rsp == top - 16, "service stop");
    p.control->service_ret(p.a, callee, top - 16, callee + 2, 31);
    p.trial->service_ret(p.b, callee, top - 16, callee + 2, 31);
    p.step(1, Reason::stopped, entry + 7);
    check(p.step(3, Reason::service).state.rax == start.r8 + 31, "service return");

    constexpr auto jump = entry + 32;
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(jump, std::array<uint8_t, 8>{0xe9,1,0,0,0,0xcc,0xcc,0xcc});
    p.start({.rip = jump});
    check(p.step(2, Reason::service).trap_pc == jump + 6, "rel32 jump");
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(jump + 1, std::array<uint8_t, 1>{2});
    p.start({.rip = jump});
    p.step(1, Reason::stopped, jump + 7);
    check(p.step(1, Reason::service).trap_pc == jump + 7, "stale direct link");

    // Reuse the warmed code with inaccessible stack slots. No speculative
    // stack adjustment or branch may survive a fault.
    for (auto pc : {entry, entry + 2, entry + 7, callee + 2}) {
        const bool pushes = pc < entry + 7;
        const auto sp = pushes ? data : top;
        p.start({.rip = pc, .rsp = sp});
        auto fault = p.step(8, Reason::fault);
        check(fault.fault_address == (pushes ? sp - 8 : sp) && fault.state.rip == pc &&
              fault.state.rsp == sp, "stack fault");
    }
    // Mixed PUSH and POP operations alias the same slots. Check both
    // use-after-pop and the case where R14 is a genuine guest operand.
    constexpr auto saves = entry + 64;
    constexpr uint8_t sequence[]{
        0x41,0x50, 0x52, 0x58, 0x41,0x59, // push r8, push rdx, pop rax, pop r9
        0x50, 0x41,0x5e, 0x41,0x56, 0x59, // push rax, pop r14, push r14, pop rcx
        0xcc,
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(saves, sequence);
    auto saved = start;
    saved.rip = saves;
    for (unsigned split = 0; split <= 8; ++split) {
        p.start(saved);
        if (split) p.step(split, Reason::budget);
        auto out = p.step(9 - split, Reason::service);
        check(out.state.rax == start.rdx && out.state.r9 == start.r8 &&
              out.state.rcx == start.rdx && out.state.rsp == top, "stack group");
    }
    p.start(saved);
    p.step(10, Reason::stopped, saves + 3);
    p.step(7, Reason::service);
    saved.rsp = data + 8;
    p.start(saved);
    auto bad = p.step(10, Reason::fault);
    check(bad.state.rip == saves + 2 && bad.state.rsp == data &&
          bad.fault_address == data - 8, "later stack store fault");
}

void linked_branches(Pair& p) {
    constexpr auto entry = code + 640;
    constexpr uint8_t program[]{
        0x48,0x39,0xf7,       // cmp rdi,rsi
        0x74,0x08,            // je service
        0x48,0x29,0xd0,       // sub rax,rdx
        0x75,0x03,            // jne service
        0x48,0x01,0xd0,       // add rax,rdx
        0xcc,
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    const Registers hot{.rip = entry, .rax = 8, .rdi = 1, .rdx = 2};
    for (int i = 0; i < 10; ++i) {
        p.start(hot);
        check(p.step(10, Reason::service).state.rax == 6, "linked fall-through");
    }
    p.start({.rip = entry, .rax = 8, .rdx = 2});
    check(p.step(10, Reason::service).state.rax == 8, "linked head side exit");
    p.start({.rip = entry, .rax = 2, .rdi = 1, .rdx = 2});
    check(p.step(10, Reason::service).state.rax == 2, "linked tail side exit");
    p.start(hot);
    p.step(3, Reason::budget);
    p.step(2, Reason::service);
    p.start(hot);
    p.step(10, Reason::stopped, entry + 8);
    p.step(2, Reason::service);
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(entry + 6, std::array<uint8_t, 1>{0x01}); // sub -> add
    p.start(hot);
    check(p.step(10, Reason::service).state.rax == 10, "stale native successor");
}
void linked_third(Pair& p) {
    // Exercise both polarities of the second conditional. The first
    // two fragments load and update RAX. The third consumes RAX and a
    // fresh input (R9), writes R8, and produces new arithmetic flags.
    constexpr auto entry = code + 2304;
    for (bool taken : {false, true}) {
        std::array<uint8_t, 23> op{
            0x48,0x8b,0x07,  // mov rax,[rdi]
            0x48,0x85,0xc9,  // test rcx,rcx
            0x74,0x0e,       // jz service at +22
            0x48,0x29,0xd0,  // sub rax,rdx
            0x75,0x01,       // jnz third (or jz service at +22)
            0xcc,            // side exit or NOP
            0x4c,0x01,0xc8,  // add rax,r9
            0x49,0x31,0xc0,  // xor r8,rax
            0x90,0x90,0xcc,
        };
        if (!taken) {
            op[11] = 0x74;
            op[12] = 9;
            op[13] = 0x90;
        }
        for (auto* e : {p.control.get(), p.trial.get()}) {
            e->write(entry, op);
            e->write(data, std::array<uint8_t, 8>{14});
        }
        const Registers hot{.rip = entry, .rdi = data, .rdx = 2, .rcx = 1, .r8 = 7, .r9 = 10};
        const unsigned count = taken ? 10 : 11;
        for (int i = 0; i < 12; ++i) {
            p.start(hot);
            auto out = p.step(count + 3, Reason::service);
            check(out.state.rax == 22 && out.state.r8 == 17, "third successor state");
        }
        auto cold = hot;
        cold.rcx = 0;
        p.start(cold);
        check(p.step(20, Reason::service).state.rax == 14, "third head side exit");
        cold = hot;
        cold.rdx = 14;
        p.start(cold);
        check(p.step(20, Reason::service).state.r8 == 7, "third tail side exit");
        for (unsigned split = 1; split < count; ++split) {
            p.start(hot);
            p.step(split, Reason::budget);
            p.step(count - split, Reason::service);
        }
        p.start(hot);
        p.step(20, Reason::stopped, entry + 17);
        p.step(4, Reason::service);
        for (auto* e : {p.control.get(), p.trial.get()})
            e->write(entry + 15, std::array<uint8_t, 1>{0x29}); // add -> sub
        p.start(hot);
        check(p.step(20, Reason::service).state.rax == 2, "stale third successor");
    }
}

void dependent_lea(Pair& p) {
    constexpr auto entry = code + 512;
    constexpr uint8_t program[]{
        0x8d,0x47,0x08,                // lea eax,[rdi+8] (truncate to 32 bits)
        0x4c,0x8d,0x04,0x80,           // lea r8,[rax+rax*4]
        0x4a,0x89,0x14,0x41,           // mov [rcx+r8*2],rdx
        0x4c,0x8b,0x49,0x50,0xcc,      // mov r9,[rcx+80] ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    for (unsigned split = 0; split < 5; ++split) {
        p.start({.rip = entry, .rdi = 1ULL << 32, .rdx = 71 + split, .rcx = data});
        if (split) p.step(split, Reason::budget);
        auto out = p.step(5 - split, Reason::service);
        check(out.state.rax == 8 && out.state.r8 == 40 && out.state.r9 == 71 + split,
              "dependent LEA truncation or scaled address");
    }
    p.start({.rip = entry, .rdi = 1ULL << 32, .rdx = 87, .rcx = data + extent - 80});
    auto bad = p.step(5, Reason::fault);
    check(bad.fault_address == data + extent && bad.state.r8 == 40 && bad.state.rip == entry + 7,
          "dependent LEA fault prefix");
}

void dependent_load(Pair& p) {
    constexpr auto entry = code + 576;
    constexpr uint8_t program[]{
        0x48,0x8b,0x07,            // mov rax,[rdi]
        0x48,0x89,0x50,0x08,       // mov [rax+8],rdx
        0x4c,0x8b,0x49,0x08,0xcc,  // mov r9,[rcx+8] ; int3
        0x8b,0x07,                 // mov eax,[rdi]
        0x4c,0x8b,0x04,0x01,0xcc,  // mov r8,[rcx+rax] ; int3
    };
    auto pointer = [&](uint64_t value) {
        for (auto* e : {p.control.get(), p.trial.get()})
            e->write(data, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    pointer(data + 24);
    for (unsigned split = 0; split < 4; ++split) {
        p.start({.rip = entry, .rdi = data, .rdx = 51 + split, .rcx = data + 24});
        if (split) p.step(split, Reason::budget);
        auto out = p.step(4 - split, Reason::service);
        check(out.state.rax == data + 24 && out.state.r9 == 51 + split, "dependent MOV store");
    }
    pointer((1ULL << 32) + 32);
    p.start({.rip = entry + 12, .rax = UINT64_MAX, .rdi = data, .rcx = data});
    auto narrow = p.step(3, Reason::service);
    check(narrow.state.rax == 32 && narrow.state.r8 == 54, "dependent MOV zero extension");
    pointer(data + extent - 8);
    p.start({.rip = entry, .rdi = data, .rdx = 42, .rcx = data});
    auto fault = p.step(4, Reason::fault);
    check(fault.state.rax == data + extent - 8 && fault.state.rip == entry + 3 &&
          fault.fault_address == data + extent, "dependent MOV fault prefix");
    pointer(data + 24);
    p.start({.rip = entry, .rdi = data, .rdx = 55, .rcx = data + 24});
    auto at = p.step(4, Reason::stopped, entry + 3);
    check(at.state.rax == data + 24, "dependent MOV checkpoint");
    pointer(data + extent);
    check(p.step(3, Reason::service).state.r9 == 55, "captured MOV was reread");
}

void memory_traces(Pair& p) {
    constexpr auto entry = code + 768;
    constexpr uint8_t program[]{
        0x48,0x89,0x17,           // mov [rdi],rdx
        0x48,0x8b,0x07,           // mov rax,[rdi]
        0x48,0x89,0x47,0x08,      // mov [rdi+8],rax
        0x48,0x8b,0x47,0x08,      // mov rax,[rdi+8] (end of head)
        0xc5,0xf8,0x10,0x07,      // vmovups xmm0,[rdi]
        0xc5,0xf8,0x11,0x06,      // vmovups [rsi],xmm0
        0x4c,0x8b,0x46,0x08,0xcc, // mov r8,[rsi+8] ; int3
    };
    constexpr auto branch = entry + 64;
    constexpr uint8_t dependent[]{
        0x48,0x39,0xd1,           // cmp rcx,rdx
        0x48,0x8d,0x47,0x08,      // lea rax,[rdi+8]
        0x75,0x06,                // jne service
        0x48,0x89,0x10,           // mov [rax],rdx
        0x4c,0x8b,0x00,0xcc,      // mov r8,[rax] ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) {
        e->write(entry, program);
        e->write(branch, dependent);
    }
    for (unsigned i = 0; i < 11; ++i) {
        p.start({.rip = entry, .rdi = data, .rsi = data + 32, .rdx = i + 42});
        check(p.step(10, Reason::service).state.r8 == i + 42, "fused vector access");
        p.start({.rip = branch, .rdi = data, .rdx = i, .rcx = i});
        check(p.step(10, Reason::service).state.r8 == i, "fused address forwarding");
    }
    p.start({.rip = branch, .rdi = data, .rdx = 42});
    check(p.step(10, Reason::service).state.r8 == 0, "side exit executed tail store");
    p.start({.rip = branch, .rdi = data + extent - 8, .rdx = 42});
    p.step(10, Reason::service); // untaken tail with an invalid address
    p.start({.rip = branch, .rdi = data + extent - 8});
    auto fault = p.step(10, Reason::fault);
    check(fault.state.rax == data + extent && fault.state.rip == branch + 9 &&
          fault.fault_address == data + extent, "fault prefix after fused branch");
    p.start({.rip = entry, .rdi = data, .rsi = data + 32, .rdx = 85});
    p.step(10, Reason::stopped, entry + 18);
    check(p.step(3, Reason::service).state.r8 == 85, "vector tail checkpoint");
}
void dynamic_moves(Pair& p) {
    constexpr auto entry = code + 1152;
    constexpr uint8_t program[]{
        0x48,0x01,0xf8,              // add rax,rdi
        0x4c,0x8b,0x00,              // mov r8,[rax]
        0x48,0x89,0xf9,              // mov rcx,rdi
        0x4c,0x89,0x41,0x08,         // mov [rcx+8],r8
        0x49,0x89,0xf9,              // mov r9,rdi
        0x45,0x8b,0x4c,0x51,0xf8,    // mov r9d,[r9+rdx*2-8]
        0x75,0x03,                   // jnz service (preserve ADD flags)
        0x4d,0x31,0xc9,0xcc,
    };
    for (auto* e : {p.control.get(), p.trial.get()}) {
        e->write(entry, program);
        e->write(data, std::array<uint8_t, 8>{1,2,3,4,5,6,7,8});
    }
    constexpr Registers initial{.rip = entry, .rdi = data, .rdx = 8};
    for (unsigned split = 0; split < 8; ++split) {
        p.start(initial);
        if (split) p.step(split, Reason::budget);
        auto ok = p.step(8 - split, Reason::service);
        check(ok.state.r8 == 0x0807060504030201 && ok.state.r9 == 0x04030201, "dependent MOV result");
    }
    p.start({.rip = entry, .rax = extent, .rdi = data, .r8 = 124});
    auto fault = p.step(8, Reason::fault);
    check(fault.state.rip == entry + 3 && fault.state.rax == data + extent &&
          fault.state.r8 == 124 && fault.fault_address == data + extent, "load fault replayed prefix");
    for (auto* e : {p.control.get(), p.trial.get()}) e->protect_data(data, extent, 4);
    p.start(initial);
    auto denied = p.step(8, Reason::fault);
    check(denied.state.rip == entry + 9 && denied.fault_address == data + 8 &&
          denied.detail == "write_protected", "dependent store bypassed protection");
    for (auto* e : {p.control.get(), p.trial.get()}) e->protect_data(data, extent, 6);
    p.step(5, Reason::service);
    p.start({.rip = entry, .rax = 4093, .rdi = data, .rdx = 8});
    p.step(8, Reason::service);
}

void insert_ps(Pair& p) {
    constexpr auto entry = code + 1408;
    using Words = std::array<uint32_t, 8>;
    using Bytes = std::array<uint8_t, 32>;
    constexpr Words x{1,2,3,4,5,6,7,8}, y{11,12,13,14,15,16,17,18};
    for (const uint8_t dst : {8, 9}) {
        for (const uint8_t selector : {0x00, 0xe1, 0x52, 0x3f, 0x93}) {
            const uint8_t program[]{
                0xc5,0x7e,0x6f,0x07,            // vmovdqu ymm8,[rdi]
                0xc5,0x7e,0x6f,0x4f,0x20,       // vmovdqu ymm9,[rdi+32]
                0xc4,0x43,0x39,0x21,uint8_t(0xc1 | (dst & 1) << 3),selector,
                0xc5,0x7e,0x7f,uint8_t(0x47 | (dst & 1) << 3),0x40,0xcc,
            };
            for (auto* e : {p.control.get(), p.trial.get()}) {
                e->write(entry, program);
                e->write(data, std::bit_cast<Bytes>(x));
                e->write(data + 32, std::bit_cast<Bytes>(y));
            }
            Words expected{1,2,3,4};
            expected[(selector >> 4) & 3] = y[selector >> 6];
            for (unsigned i = 0; i < 4; ++i)
                if (selector & (1u << i)) expected[i] = 0;
            for (unsigned split : {0u, 2u, 3u}) {
                p.start({.rip = entry, .rdi = data});
                if (split) p.step(split, Reason::budget);
                p.step(5 - split, Reason::service);
                Bytes result{};
                p.trial->read(data + 64, result);
                check(std::bit_cast<Words>(result) == expected, "VINSERTPS alias, mask or YMMH");
            }
        }
    }
    constexpr auto truncated = code + 4091;
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(truncated, std::array<uint8_t, 5>{0xc4,0xe3,0x71,0x21,0xc8});
    p.start({.rip = truncated});
    check(p.step(2, Reason::fault).state.rip == truncated, "missing VINSERTPS immediate");
}

// Exercise a four-marker pointer chase whose penultimate access is a
// store. Every fault must observe the preceding writes exactly once.
void chained_moves(Pair& p) {
    constexpr auto entry = code + 1808;
    constexpr uint8_t program[]{
        0x48,0x89,0xf8,              // mov rax,rdi
        0x48,0x8b,0x08,              // mov rcx,[rax]       marker 1
        0x48,0x83,0xc1,0x08,         // add rcx,8
        0x48,0x8b,0x11,              // mov rdx,[rcx]       marker 2
        0x48,0x83,0xc2,0x08,         // add rdx,8
        0x4c,0x89,0x02,              // mov [rdx],r8        marker 3
        0x4c,0x8b,0x4a,0x08,         // mov r9,[rdx+8]      marker 4
        0x75,0x03,                   // jnz service         use ADD flags
        0x4d,0x31,0xc9,0xcc,         // xor r9,r9 ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    auto put = [&](uint64_t address, uint64_t value) {
        for (auto* e : {p.control.get(), p.trial.get()})
            e->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
    };
    put(data, data + 8);
    put(data + 16, data + 24);
    put(data + 40, 1234);
    constexpr Registers start{.rip = entry, .rdi = data, .r8 = 4567, .r9 = 99};
    for (unsigned split = 0; split < 9; ++split) {
        p.start(start);
        if (split) p.step(split, Reason::budget);
        auto result = p.step(9 - split, Reason::service);
        check(result.state.r9 == 1234, "inline MOV flags lost");
    }
    constexpr unsigned offsets[]{3,10,17,20};
    constexpr auto bad = data + extent;
    for (unsigned i = 0; i < 4; ++i) {
        auto state = start;
        if (!i) state.rdi = bad;
        put(data, i == 1 ? bad - 8 : data + 8);
        put(data + 16, i == 2 ? bad - 8 : i == 3 ? bad - 16 : data + 24);
        p.start(state);
        auto fault = p.step(9, Reason::fault);
        check(fault.state.rip == entry + offsets[i] && fault.fault_address == bad &&
              fault.state.r9 == 99, "inline MOV committed past a fault");
    }
    put(data + 16, data + 24);
    put(data + 32, 0);
    p.start(start);
    p.step(9, Reason::stopped, entry + offsets[2]);
    std::array<uint8_t,8> bytes{};
    p.trial->read(data + 32, bytes);
    check(std::bit_cast<uint64_t>(bytes) == 0, "inline store crossed checkpoint");
    p.step(4, Reason::service);
}

void unaligned_read_only(Pair& p) {
    constexpr auto entry = code + 2048;
    constexpr uint8_t ops[]{
        0x8b,0x07,0xcc,                      // mov eax,[rdi] ; int3
        0xc5,0xfa,0x10,0x07,                 // vmovss xmm0,[rdi]
        0xc5,0xf9,0x7e,0xc0,0xcc,            // vmovd eax,xmm0 ; int3
        0xc5,0xfb,0x10,0x07,                 // vmovsd xmm0,[rdi]
        0xc4,0xe1,0xf9,0x7e,0xc0,0xcc,       // vmovq rax,xmm0 ; int3
    };
    constexpr auto at = data + 61; // crosses a cache line within one page
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, ops);
    for (auto value : {0x1020304050607080ULL, 0x90807060f0403021ULL}) {
        for (auto* e : {p.control.get(), p.trial.get()}) {
            e->write(at, std::bit_cast<std::array<uint8_t, 8>>(value));
            e->protect_data(data, extent, 4);
        }
        auto read = [&](uint64_t pc, unsigned budget, uint64_t expected) {
            p.start({.rip = pc, .rax = UINT64_MAX, .rdi = at});
            check(p.step(budget, Reason::service).state.rax == expected, "stale or wide unaligned read");
        };
        read(entry, 2, uint32_t(value));
        read(load, 2, value);
        read(entry + 3, 3, uint32_t(value));
        read(entry + 12, 3, value);
        p.start({.rip = store, .rax = 1, .rdi = at});
        auto denied = p.step(2, Reason::fault);
        check(denied.detail == "write_protected" && denied.fault_address == at,
              "unaligned read-only store");
        for (auto* e : {p.control.get(), p.trial.get()}) e->protect_data(data, extent, 6);
        read(load, 2, value);
    }
}

void logical_flags(Pair& p) {
    constexpr auto entry = code + 3200;
    // ADD 15 + 1 sets AF, then a logical op must clear it to match the
    // reference. Include results with both bit 4 values because the raw
    // AF representation is coupled to the lazy parity register.
    constexpr uint8_t operations[][3]{
        {0x31,0xc0,0x90}, {0x33,0xc2,0x90}, {0x21,0xd0,0x90},
        {0x23,0xc2,0x90}, {0x09,0xd0,0x90}, {0x0b,0xc2,0x90},
        {0x85,0xc0,0x90}, {0x83,0xc8,1}, {0x83,0xe0,0}, {0x83,0xf0,1},
        {0x33,0x07,0x90}, {0x85,0x07,0x90},
    };
    for (auto& op : operations) {
        const uint8_t program[]{
            0x01,0xd0,                // add eax,edx
            op[0],op[1],op[2],
            0x48,0x89,0xc6,           // mov rsi,rax, preserve flags
            0x9c,0x59,0xcc,           // pushfq, pop rcx, service
        };
        for (auto* e : {p.control.get(), p.trial.get()}) {
            e->write(entry, program);
            e->write(data, std::array<uint8_t, 4>{1});
        }
        for (unsigned split : {0u, 2u}) {
            p.start({.rip = entry, .rsp = data + extent, .rax = 15, .rdi = data, .rdx = 1});
            if (split) p.step(split, Reason::budget);
            const auto out = p.step(100, Reason::service);
            check(!(out.state.rcx & 0x10), "logical AF survived side exit");
        }
    }
}

void accumulator_immediates(Pair& p) {
    constexpr auto entry = code + 2304;
    constexpr uint64_t value = 0x8877665580000081ULL;
    for (unsigned family : {0x04u, 0x0cu, 0x24u, 0x2cu, 0x34u, 0x3cu, 0xa8u}) {
        for (unsigned width : {1u, 2u, 4u, 8u}) {
            std::array<uint8_t, 9> ops{};
            unsigned n = 0;
            if (width == 2) ops[n++] = 0x66;
            if (width == 8) ops[n++] = 0x48;
            ops[n++] = uint8_t(family | (width != 1));
            const unsigned bytes = width == 8 ? 4 : width;
            ops[n] = 1;
            n += bytes;
            ops[n - 1] |= 0x80;
            ops[n] = 0x9c; // pushfq after native exit
            ops[n + 1] = 0x59; // pop rcx
            ops[n + 2] = 0xcc;
            for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, ops);
            p.start({.rip = entry, .rsp = data + extent, .rax = value});
            const auto out = p.step(4, Reason::service);
            check(out.trap_pc == entry + n + 2, "accumulator immediate length");
            if (family == 0x3c || family == 0xa8)
                check(out.state.rax == value, "CMP or TEST wrote RAX");
        }
    }
    constexpr uint8_t branch[]{
        0x35,0x81,0,0,0x80,         // xor eax,0x80000081
        0x3d,0,0,0,0,               // cmp eax,0
        0x74,0x03,                  // je service
        0x49,0x89,0xc0,0xcc,        // mov r8,rax ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, branch);
    for (unsigned split = 0; split < 4; ++split) {
        p.start({.rip = entry, .rax = value, .r8 = 123});
        if (split) p.step(split, Reason::budget);
        auto out = p.step(4 - split, Reason::service);
        check(!out.state.rax && out.state.r8 == 123, "XOR zero extension or CMP flags");
    }
    constexpr auto truncated = code + 4091;
    for (auto* e : {p.control.get(), p.trial.get()})
        e->write(truncated, std::array<uint8_t, 5>{0x48,0x35,1,2,3});
    p.start({.rip = truncated, .rax = value});
    auto fault = p.step(2, Reason::fault);
    check(fault.state.rip == truncated && fault.state.rax == value, "truncated accumulator immediate");
}

void linked_moves(Pair& p) {
    constexpr auto entry = code + 2688, end = data + extent;
    constexpr uint8_t program[]{
        0x4c,0x8b,0x1f,         // mov r11,[rdi] (ordinary load warms data TLB)
        0x48,0x89,0xf0,         // mov rax,rsi
        0x48,0x8b,0x10,         // mov rdx,[rax] (head marker)
        0x48,0x85,0xc9,         // test rcx,rcx
        0x75,0x01,0xcc,         // jnz tail ; int3
        0x49,0x89,0xd0,         // mov r8,rdx
        0x4d,0x89,0x18,         // mov [r8],r11 (tail store)
        0x4d,0x8b,0x48,0x08,    // mov r9,[r8+8] (tail load)
        0x49,0x01,0xc1,0xcc,    // add r9,rax ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    auto put = [&](uint64_t at, uint64_t value) {
        for (auto* e : {p.control.get(), p.trial.get()})
            e->write(at, std::bit_cast<std::array<uint8_t,8>>(value));
    };
    constexpr Registers hot{.rip = entry, .rdi = data, .rsi = data + 8, .rcx = 1, .r9 = 99};
    put(data, 12);
    put(data + 8, data + 16);
    put(data + 24, 41);
    for (unsigned i = 0; i < 12; ++i) {
        p.start(hot);
        check(p.step(10, Reason::service).state.r9 == hot.rsi + 41, "linked marker load");
    }
    for (unsigned split = 1; split < 10; ++split) {
        p.start(hot);
        p.step(split, Reason::budget);
        p.step(10 - split, Reason::service);
    }
    p.start(hot);
    p.step(10, Reason::stopped, entry + 18);
    p.step(4, Reason::service);
    auto cold = hot;
    cold.rsi = end;
    p.start(cold);
    check(p.step(10, Reason::fault).state.rip == entry + 6, "linked head miss");
    put(data + 8, end);
    cold = hot;
    cold.rcx = 0;
    p.start(cold);
    check(p.step(10, Reason::service).trap_pc == entry + 14, "speculative tail store");
    p.start(hot);
    auto fault = p.step(10, Reason::fault);
    check(fault.state.rip == entry + 18 && fault.state.r8 == end, "linked tail store miss");
    put(data + 8, end - 8);
    put(end - 8, 0);
    // Warm the final data page so the first tail marker can commit
    // before the second one misses at the unmapped page boundary.
    p.start({.rip = load, .rdi = end - 8});
    p.step(2, Reason::service);
    p.start(hot);
    fault = p.step(10, Reason::fault);
    std::array<uint8_t, 8> saved{};
    p.trial->read(end - 8, saved);
    check(fault.state.rip == entry + 21 && fault.state.r9 == 99 &&
          std::bit_cast<uint64_t>(saved) == 12, "linked tail load lost prefix");
}

void linked_stack_miss(Pair& p) {
    constexpr auto entry = code + 2816, top = data + extent;
    constexpr uint8_t program[]{
        0x52,0x57,0x58,        // push rdx ; push rdi ; pop rax
        0x49,0x89,0xc0,        // mov r8,rax (tail prefix)
        0x4d,0x8b,0x08,        // mov r9,[r8] (dependent checked MOV)
        0x4c,0x01,0xc9,0xcc,   // add rcx,r9 ; int3
    };
    for (auto* e : {p.control.get(), p.trial.get()}) e->write(entry, program);
    constexpr Registers hot{.rip = entry, .rsp = top, .rdi = top - 8, .rdx = 23, .rcx = 5, .r9 = 99};
    // The eighth visit links the stack head to the tail. Subsequent
    // executions have room for both regions and the head preflight warms
    // the checked TLB entry for the just-pushed value.
    for (unsigned i = 0; i < 12; ++i) {
        p.start(hot);
        const auto out = p.step(7, Reason::service);
        check(out.state.rsp == top - 8 && out.state.r9 == hot.rdx &&
              out.state.rcx == hot.rcx + hot.rdx, "linked stack load");
    }
    // Retain the link. Change only guest inputs so the marker misses
    // after the pushes, pop and tail prefix have already executed.
    auto cold = hot;
    cold.rdi = top;
    cold.rdx = 41;
    p.start(cold);
    const auto fault = p.step(7, Reason::fault);
    check(fault.fault_address == top && fault.state.rip == entry + 6 &&
          fault.state.rsp == top - 8 && fault.state.rax == top && fault.state.r8 == top &&
          fault.state.r9 == cold.r9 && fault.state.rcx == cold.rcx, "linked stack tail miss");
    std::array<uint8_t, 16> slots{};
    p.trial->read(top - 16, slots);
    check(std::bit_cast<std::array<uint64_t, 2>>(slots) == std::array<uint64_t, 2>{top, cold.rdx},
          "linked stack stores lost on tail miss");
}

void regions(bool aot) {
    Pair p(aot);
    mixed_reentry(p);
    stack_and_services(p);
    linked_branches(p);
    linked_third(p);
    memory_traces(p);
    dependent_lea(p);
    dependent_load(p);
    dynamic_moves(p);
    chained_moves(p);
    linked_moves(p);
    linked_stack_miss(p);
    insert_ps(p);
    accumulator_immediates(p);
    logical_flags(p);
    unaligned_read_only(p);
    // Exercise hot backedges, then split on every instruction of the same loop.
    for (unsigned split = 0; split <= 20; ++split) {
        for (auto* e : {p.control.get(), p.trial.get()})
            e->write(data, std::array<uint8_t, 8>{7});
        p.start({.rip = loop, .rdi = data, .rdx = 1, .rcx = 3});
        if (split) p.step(split, Reason::budget);
        auto service = p.step(21 - split, Reason::service);
        check(service.trap_pc == loop + 23 && service.state.rip == loop + 24 &&
              service.state.r8 == 10, "incorrect native branch or service");
        p.control->set_rax(p.a, 11);
        p.trial->set_rax(p.b, 11);
        check(p.step(2, Reason::service).state.rax == 21, "service result lost");
    }
    p.start({.rip = loop, .rdi = data, .rdx = 1, .rcx = 300});
    p.step(1803, Reason::stopped, loop + 15);
    p.step(1798, Reason::service);

    p.start({.rip = handoff, .rax = 0x0102030405060708, .rdi = data, .rcx = 2});
    auto mixed = p.step(6, Reason::service);
    check(mixed.state.r9 == data + 8 && mixed.state.rax == 0x0909090909090909, "fallback handoff");

    constexpr auto arithmetic = code + 256;
    for (auto* e : {p.control.get(), p.trial.get()}) {
        constexpr uint8_t ops[]{
            0x48,0x0f,0xbe,0x07,       // movsx rax, byte [rdi]
            0x44,0x0f,0xb7,0x4f,0x02,  // movzx r9d, word [rdi+2]
            0x48,0x63,0x57,0x04,       // movsxd rdx, dword [rdi+4]
            0x48,0x03,0x07,            // add rax, [rdi]
            0x48,0x3b,0x07,0x74,0x03,  // cmp rax,[rdi] ; je
            0x49,0x89,0xc0,0xcc,       // mov r8,rax ; int3
        };
        e->write(arithmetic, ops);
        e->write(data, std::array<uint8_t, 8>{0x80,1,2,3,4,5,6,0x80});
        e->write(code + 4094, std::array<uint8_t, 2>{0xeb,0x00});
    }
    p.start({.rip = arithmetic, .rdi = data});
    auto sum = p.step(8, Reason::service);
    check(sum.state.r9 == 0x302 && sum.state.rdx == 0xffffffff80060504 &&
          sum.state.r8 == 0x8006050403020100, "extended load or memory arithmetic");
    p.start({.rip = code + 4094});
    p.step(1, Reason::fault);
    p.start({.rip = code + 4094});
    p.step(2, Reason::fault, code + 4096);

    for (auto* e : {p.control.get(), p.trial.get()}) e->protect_data(data, extent, 4);
    p.start({.rip = store, .rax = 42, .rdi = data});
    auto denied = p.step(2, Reason::fault);
    check(denied.detail == "write_protected" && denied.fault_address == data, "store protection");
    for (auto* e : {p.control.get(), p.trial.get()}) e->protect_data(data, extent, 6);
    p.step(2, Reason::service);
    p.start({.rip = load, .rdi = data + extent});
    check(p.step(2, Reason::fault).fault_address == data + extent, "unmapped address lost");
    p.start({.rip = load, .rdi = data + 4093});
    p.step(2, Reason::service);

    for (auto* e : {p.control.get(), p.trial.get()}) {
        std::array<GpuWriteRange, 1> fence{{{data, 8}}};
        check(e->defer_gpu_writes(fence, [e] { e->write(data, std::array<uint8_t, 8>{99}); }),
              "GPU fence rejected");
    }
    p.start({.rip = load, .rdi = data});
    check(p.step(2, Reason::service).state.rax == 99, "guest read preceded GPU retirement");
}
}

int main() try {
    regions(false);
    regions(true);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
