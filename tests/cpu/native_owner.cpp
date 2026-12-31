// Exercise the production ARM owner with and without profile gaps.
#include "cpu/native_session.hpp"
#include "cpu/arm_native.hpp"
#include "cpu/comparator_code.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace ps5::cpu {
bool resident_thread_for_test(const Engine&, unsigned);
}

using namespace ps5::cpu;
namespace {
#include PS5_TEST_OWNER_IMAGE
using Clock = std::chrono::steady_clock;
constexpr auto unlimited = Clock::time_point::max();
constexpr uint64_t data = code+16384, output = data+128, hole = data+32768;
using Lanes = std::array<uint8_t,32>;

void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void check_loop(const Exit& e, uint64_t start, uint64_t eax=0x69) {
    check(e.reason == Reason::service && e.trap_pc == start+10 && e.state.rip == start+11 &&
          e.state.rax == eax && !e.state.rcx, "unexpected loop result");
}

Registers seed(uint64_t pc, uint64_t count) {
    return {.rip=pc, .rsp=data+8192, .fs=data+4096, .rax=0xffffffff, .rdi=data,
            .r11=0xabcdef, .rsi=output, .rdx=1, .rcx=count, .r8=hole, .r9=55, .rbp=data+1024};
}

void map_image(Engine& cpu, bool split=false) {
    cpu.map(code,split ? 4096 : 8192,5);
    if (split) cpu.map(code+4096,4096,5);
    cpu.write(code,image);
    cpu.map(data,16384,6);
    Lanes input;
    for (unsigned j=0; j<input.size(); ++j) input[j] = uint8_t(1+3*j);
    cpu.write(data,input);
}

void create_main(Engine& cpu) {
    check(cpu.create(seed(code,rounds)) == 0, "main guest");
}

auto observe(const Exit& e) {
    const auto& s = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, s.rip, s.rsp, s.fs, s.rax,
                    s.rdi, s.r11, s.rsi, s.rdx, s.rcx, s.r8, s.r9, s.rbp);
}

auto banks(Engine& cpu) {
    const auto j = cpu.jump_state(0);
    Lanes out;
    cpu.read(output,out);
    return std::tuple{j.rbx,j.r12,j.r13,j.r14,j.r15,j.fpcw,j.mxcsr,
                      std::bit_cast<uint64_t>(cpu.double_arg(0)),out};
}

constexpr uint64_t stub_page = code+0x20000, stub = stub_page+123, near_stub = stub+256;

void map_comparators(Engine& cpu) {
    cpu.map(stub_page,4096,5);
    // Read SUB flags in the callback (PUSHFQ, POP R9, RET), ADD flags after RET (LAHF, INT3).
    cpu.write(stub_page,std::array<uint8_t,6>{0x9c,0x41,0x59,0xc3,0x9f,0xcc});
    cpu.write(stub,comparator_code);
    auto changed = comparator_code;
    changed.back() = 0xcc;
    cpu.write(near_stub,changed);
}

void comparator(Engine& cpu) {
    auto ref = unicorn();
    map_image(*ref);
    map_comparators(*ref);
    create_main(*ref);
    auto initial = seed(stub,0);
    initial.rax = code+96; // The static fixture's INC R11, RET.
    using Stack = std::array<uint64_t,5>;
    using Bytes = std::array<uint8_t,sizeof(Stack)>;
    Stack frame{0x55,0x1234,0x5678,0,code+10};
    auto reset = [&](uint64_t pc) {
        initial.rip = pc;
        for (auto* engine : {ref.get(), &cpu}) {
            engine->reset_thread(0,initial);
            engine->write(initial.rsp-sizeof(Stack),std::bit_cast<Bytes>(frame));
        }
    };
    unsigned sequence{};
    auto compare = [&](unsigned budget, Reason reason, uint64_t link, uint64_t stop=0) {
        const auto a = ref->run(0,budget,unlimited,stop);
        const auto b = cpu.run(0,budget,unlimited,stop);
        cpu.profile_frame(++sequence);
        check(b.reason == reason && observe(a) == observe(b) && banks(*ref) == banks(cpu),
              "comparator state");
        auto expected = frame;
        expected[0] = link;
        for (auto* engine : {ref.get(), &cpu}) {
            Bytes bytes{};
            engine->read(initial.rsp-sizeof(Stack),bytes);
            check(std::bit_cast<Stack>(bytes) == expected, "comparator stack");
        }
        return b.state;
    };
    reset(stub);
    const auto call = compare(8,Reason::service,stub+15);
    check(call.rip == stub+20 && call.rsp == initial.rsp-8 && call.r11 == initial.r11+1 &&
          call.rdi == frame[1] && call.rsi == frame[2], "comparator callback");
    check(compare(2,Reason::service,stub+15).rsp == initial.rsp, "comparator RET");
    reset(stub);
    check(compare(3,Reason::budget,frame[0]).rip == stub+13, "comparator cut before CALL");
    reset(near_stub);
    compare(4,Reason::budget,near_stub+15);
    reset(stub);
    const auto paused = compare(8,Reason::stopped,frame[0],stub+8);
    check(paused.rip == stub+8 && paused.rdi == frame[1] && paused.rsi == initial.rsi,
          "comparator stop between loads");

    initial.rax = stub_page;
    initial.rsp += 0x38; // SUB yields low byte 0x18 (PF), ADD yields 0x30 (PF and AF).
    frame[4] = stub_page+4;
    reset(stub);
    check((compare(9,Reason::service,stub+15).r9 & 0x8d5) == 4, "comparator SUB flags");
    check(((compare(3,Reason::service,stub+15).rax >> 8) & 0xff) == 0x16, "comparator ADD flags");

    // Both loads fit. The following CALL must fault on its push without changing RSP.
    initial.rax = code+96;
    initial.rsp = data+32;
    for (auto* engine : {ref.get(),&cpu}) {
        engine->reset_thread(0,initial);
        engine->write(data,std::bit_cast<Lanes>(std::array<uint64_t,4>{frame[1],frame[2],0,code+10}));
    }
    const auto a = ref->run(0,8,unlimited);
    const auto b = cpu.run(0,8,unlimited);
    cpu.profile_frame(++sequence);
    check(observe(a) == observe(b) && b.reason == Reason::fault && b.fault_address == data-8 &&
          b.state.rip == stub+13 && b.state.rsp == data && b.state.rdi == frame[1] &&
          b.state.rsi == frame[2], "comparator CALL fault");
}

void budget_cuts(Engine& cpu) {
    // Both fixtures start with ADD, XOR, SUB, JNZ, INT3. The trained
    // profile publishes only ADD. Never index a mid-byte PC or the trap.
    constexpr unsigned offsets[]{0,2,5,8};
    arm_native::Dispatcher table;
    for (unsigned i=0; i<=10; ++i) {
        const bool entry = !i || (loop_only && std::ranges::any_of(offsets, [i](auto pc) { return i == pc; }));
        check(bool(table.lookup(code+i)) == entry, "wrong public loop entry");
    }
    auto ref = unicorn();
    map_image(*ref);
    create_main(*ref);
    unsigned frame{};
    auto compare = [&](uint64_t budget) {
        const auto a = ref->run(0,budget,unlimited);
        const auto b = cpu.run(0,budget,unlimited);
        cpu.profile_frame(++frame);
        check(observe(a) == observe(b), "budget cut state mismatch");
        return b;
    };
    // Resume the same thread without reseeding. The final cut takes the
    // graph backedge repeatedly and leaves ZF set for the untaken JNZ.
    for (auto cut : std::array<uint64_t,4>{1,2,3,4*rounds-1}) {
        for (auto* engine : {ref.get(), &cpu}) engine->reset_thread(0,seed(code,rounds));
        const auto paused = compare(cut);
        check(paused.reason == Reason::budget && paused.state.rip == code+offsets[cut%4], "wrong cut PC");
        if (cut == 1) {
            // A resumed suffix can itself exhaust another short budget.
            const auto again = compare(1);
            check(again.reason == Reason::budget && again.state.rip == code+offsets[2], "wrong second cut");
            ++cut;
        }
        check_loop(compare(4*rounds+1-cut),code);
        check(banks(*ref) == banks(cpu), "budget resume bank mismatch");
    }

    // The loop ends in consecutive INT3s. Change service results on the
    // worker, rotate to the owner and back, then recycle that worker slot.
    const auto child = seed(code+10, 1);
    for (auto* engine : {ref.get(), &cpu})
        check(engine->create(child) == 1, "worker slot");
    auto resume = [&](unsigned id, Reason reason) {
        const auto a = ref->run(id, 1, unlimited);
        const auto b = cpu.run(id, 1, unlimited);
        check(a.reason == reason && observe(a) == observe(b) &&
              ref->double_arg(id) == cpu.double_arg(id), "worker continuation");
#if __has_include(<unicorn/x86-resident-dispatch.h>)
        check(resident_thread_for_test(cpu, id), "admitted thread not resident");
#else
        check(!resident_thread_for_test(cpu, id), "unsupported resident dispatch");
#endif
        check(!resident_thread_for_test(cpu, 1-id) && !resident_thread_for_test(*ref, id),
              "wrong register owner");
    };
    resume(1, Reason::service);
    for (auto* engine : {ref.get(), &cpu}) {
        engine->set_rax(1, 29);
        engine->set_r11(1, 17);
        engine->set_double_result(1, -2.25);
    }
    resume(1, Reason::service);
    resume(0, Reason::service);
    resume(1, Reason::service);
    for (auto* engine : {ref.get(), &cpu}) {
        release_guest_host(*engine, 1);
        engine->reset_thread(1, child);
    }
    check(!resident_thread_for_test(cpu, 1), "recycled worker retained registers");
    resume(1, Reason::service);
    ref->cancel();
    cpu.cancel();
    resume(1, Reason::cancelled);
}

void guest_control(Engine& cpu, Engine& ref) {
    arm_native::Dispatcher table;
    // INT imm8 (including vector 3), INT3, HLT, XGETBV, MONITORX and MWAITX.
    struct Control { unsigned length; Reason reason; std::string_view detail; };
    constexpr Control controls[]{
        {2, Reason::fault, "unsupported_interrupt"}, {2, Reason::fault, "unsupported_interrupt"},
        {1, Reason::service, "int3"}, {1, Reason::fault, "unexpected_halt"},
        {3, Reason::budget, ""}, {3, Reason::fault, "invalid_instruction"},
        {3, Reason::fault, "invalid_instruction"}
    };
    unsigned frame = 1;
    for (unsigned k=0; k<std::size(controls); ++k) {
        const auto& c = controls[k];
        const auto pc = code+112+8*k;
        check(!table.lookup(pc) && table.lookup(pc+c.length), "checked control boundary");
        for (auto* engine : {&ref, &cpu}) engine->reset_thread(0,seed(pc,0));
        const auto a = ref.run(0,1,unlimited);
        const auto b = cpu.run(0,1,unlimited);
        check(observe(a) == observe(b) && banks(ref) == banks(cpu), "guest control state");
        const bool retry = c.detail == "invalid_instruction";
        check(b.reason == c.reason && b.detail == c.detail && b.state.rip == (retry ? pc : pc+c.length),
              "guest control exit");
        cpu.profile_frame(++frame);
        const auto x = ref.run(0,2,unlimited);
        const auto y = cpu.run(0,2,unlimited);
        check(observe(x) == observe(y) && banks(ref) == banks(cpu), "guest control resume");
        check(retry ? observe(y) == observe(b) :
              (y.reason == Reason::service && y.trap_pc == pc+c.length+3 && y.state.r11 == b.state.r11+1),
              "guest exception or continuation");
        cpu.profile_frame(++frame);
    }

    constexpr auto call = code+80, target = code+96;
    check(table.lookup(call) && table.lookup(target) && !table.lookup(call+8), "padded CALL boundary");
    const auto initial = seed(call,0);
    for (auto* engine : {&ref, &cpu}) engine->reset_thread(0,initial);
    for (auto budget : {1, 3}) {
        const auto a = ref.run(0,budget,unlimited);
        const auto b = cpu.run(0,budget,unlimited);
        check(observe(a) == observe(b) && banks(ref) == banks(cpu), "padded CALL state");
        if (budget == 1) {
            check(b.reason == Reason::budget && b.state.rip == target &&
                  b.state.rsp == initial.rsp-8, "padded CALL target");
            for (auto* engine : {&ref, &cpu}) {
                std::array<uint8_t,8> bytes{};
                engine->read(b.state.rsp,bytes);
                check(std::bit_cast<uint64_t>(bytes) == call+8, "padded CALL return address");
            }
        } else check(b.reason == Reason::service && b.trap_pc == call+8 &&
                     b.state.rsp == initial.rsp && b.state.r11 == initial.r11+1, "padded CALL return");
    }
}

void checked_exits(Engine& cpu, Engine& ref) {
    guest_control(cpu, ref);
    constexpr auto start = code + 16, cpuid = start + 3, trap = cpuid + 5;
    arm_native::Dispatcher table;
    check(table.lookup(code+176), "missing FS entry");
    for (auto base : {data+4096, data+8192}) {
        auto initial = seed(code+176,0);
        initial.fs = base;
        const uint64_t marker = base << 32;
        for (auto* engine : {&ref, &cpu}) {
            engine->reset_thread(0,initial);
            engine->write(base+32,std::bit_cast<std::array<uint8_t,8>>(marker));
        }
        const auto a = ref.run(0,3,unlimited);
        const auto b = cpu.run(0,3,unlimited);
        check(observe(a) == observe(b) && b.reason == Reason::service &&
              b.state.rax == (marker | 0x12345678), "stale guest FS base or incorrect store width");
    }
    check(table.lookup(start) && !table.lookup(cpuid) && table.lookup(cpuid+2) &&
          !table.lookup(trap) && !table.lookup(trap+2), "wrong checked exit coverage");
    // Query the virtual vendor, feature words, extended and unknown leaves.
    // Do not embed a particular Unicorn CPU model in the generated program.
    for (auto leaf : {0u, 1u, 7u, 0x80000000u, 0xffffffffu}) {
        auto initial = seed(start, leaf == 7 ? 1 : 0);
        initial.rax = leaf;
        for (auto* engine : {&ref, &cpu}) engine->reset_thread(0, initial);
        const auto a = ref.run(0, 8, unlimited);
        const auto b = cpu.run(0, 8, unlimited);
        check(observe(a) == observe(b) && banks(ref) == banks(cpu), "guest CPUID or UD2 state");
        check(b.reason == Reason::fault && b.detail == "invalid_instruction" &&
              b.state.rip == trap && b.state.r11 == initial.r11 + 2, "UD2 retirement");
    }
    check(table.lookup(code+32) && table.lookup(code+64), "missing vector or REP entry");
    for (auto offset : {32, 64}) {
        auto initial = seed(code+offset, 4);
        if (offset == 64) std::swap(initial.rdi, initial.rsi);
        for (auto* engine : {&ref, &cpu}) engine->reset_thread(0, initial);
        for (auto budget : {2, 32}) {
            const auto a = ref.run(0, budget, unlimited);
            const auto b = cpu.run(0, budget, unlimited);
            check(observe(a) == observe(b) && banks(ref) == banks(cpu), "vector or REP restart state");
            check(b.reason == (budget == 2 ? Reason::budget : Reason::service), "restart boundary");
        }
    }
}

void verify(Engine& cpu) {
    using arm_native::Transitions;
    Transitions profile;
    uint64_t reads{};
    auto clock = [&] { return ++reads; };
    profile.finish(Transitions::flags, profile.start(clock), clock);
    check(!reads && !profile.costs[0][Transitions::flags].calls, "disabled transition clock");
    profile.enabled = profile.service = true;
    profile.finish(Transitions::flags, profile.start(clock), clock);
    const auto service = profile.costs[1][Transitions::flags];
    check(reads == 2 && service.calls == 1 && service.elapsed == 1, "service transition cost");

    auto ref = unicorn();
    map_image(*ref);
    create_main(*ref);
    unsigned frame{};
    auto compare = [&](uint64_t offset, uint64_t count, Reason reason, uint64_t stop=0) {
        const auto initial = seed(code+offset,count);
        for (auto* engine : {ref.get(),&cpu}) engine->reset_thread(0,initial);
        const auto a = ref->run(0,512001,unlimited,stop);
        const auto b = cpu.run(0,512001,unlimited,stop);
        cpu.profile_frame(++frame);
        check(a.reason == reason && observe(a) == observe(b), "boundary or register mismatch");
        check(banks(*ref) == banks(cpu), "SIMD, memory or control mismatch");
        return b;
    };
    const auto full = compare(0,rounds,Reason::service);
    check_loop(full,code);
    if constexpr (loop_only) return checked_exits(cpu, *ref);
    const auto mixed = compare(32,rounds,Reason::service);
    check(full.state.rax == mixed.state.rax && !mixed.state.rcx, "unequal loop work");
    const auto before = compare(64,1,Reason::stopped,code+70);
    check(before.state.rip == code+70 && !before.state.rax && before.state.rcx == 1 &&
          std::bit_cast<uint64_t>(cpu.double_arg(0)) == 0x1613100d0a070401ULL, "dirty gap input");
    const auto after = compare(64,1,Reason::service);
    Lanes input, stored;
    cpu.read(data,input);
    cpu.read(output,stored);
    check(input == stored && after.state.rax == 0x55 && !after.state.rcx, "dirty gap output");

    // LAHF observes the flags at the precise ADD exit. The failing load
    // must see the same PC in the checked and reference recovery paths.
    const auto flags = compare(96,1,Reason::service);
    check(flags.state.rax == 0x5700, "lost ADD flags");
    const auto fault = compare(128,1,Reason::fault);
    check(fault.state.rip == code+130 && fault.fault_address == hole &&
          !fault.state.rax && fault.state.rcx == 1, "fault advanced past gap");

    // The same entry now contains SUB instead of ADD.
    for (auto* engine : {ref.get(),&cpu}) engine->write(code,std::array<uint8_t,1>{0x29});
    compare(0,rounds,Reason::service);
    for (auto* engine : {ref.get(),&cpu}) engine->write(code,std::array<uint8_t,1>{image[0]});
    cpu.reset_thread(0,seed(code,1));
    check(cpu.run(0,2,Clock::now()+std::chrono::seconds(2)).reason == Reason::budget,
          "bounded refresh");
    compare(0,rounds,Reason::service);

    // Same finite quantum as the shared scheduler. Only the missing XOR
    // may enter FEX. The compiled continuation must observe each result.
    for (auto* engine : {ref.get(), &cpu}) engine->reset_thread(0,seed(code+32,rounds));
    const auto deadline = Clock::now()+std::chrono::seconds(2);
    const auto a = ref->run(0,100000,deadline);
    const auto b = cpu.run(0,100000,deadline);
    check(b.reason == Reason::service && observe(a) == observe(b) && banks(*ref) == banks(cpu),
          "finite mixed continuation");
    cpu.profile_frame(++frame);
    const auto paused = compare(checked_offset,rounds,Reason::service);
    check_loop(paused,code+checked_offset);
    // Resume the same thread at the live C3 following INT3.
    const auto target = std::bit_cast<std::array<uint8_t,8>>(code+10);
    for (auto* engine : {ref.get(), &cpu}) engine->write(paused.state.rsp,target);
    const auto expected = ref->run(0,512001,unlimited);
    const auto resumed = cpu.run(0,512001,unlimited);
    check(resumed.reason == Reason::service && resumed.state.rsp == paused.state.rsp+8 &&
          observe(expected) == observe(resumed) && banks(*ref) == banks(cpu), "service RET");
    cpu.profile_frame(++frame);
}

void benchmark(Engine& cpu) {
    constexpr uint64_t count = 8192;
    uint32_t expected = 0xffffffff;
    for (unsigned i=0; i<count; ++i) expected = (expected+1)^0x55;
    for (unsigned offset : {0u,32u}) {
        if (loop_only && offset) break; // Static input has no profile gap.
        std::array<uint64_t,31> samples;
        for (unsigned n=0; n<samples.size()+2; ++n) {
            cpu.reset_thread(0,seed(code+offset,count));
            const auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            const auto e = cpu.run(0,count*4+1,unlimited);
            const auto elapsed = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start;
            check(e.reason == Reason::service && e.state.rax == expected && !e.state.rcx &&
                  e.trap_pc == code+offset+10, "benchmark work");
            if (n >= 2) samples[n-2] = elapsed;
        }
        std::sort(samples.begin(),samples.end());
        std::printf("loop=%s charges=%llu checksum=%u median_cpu_ns=%llu p95_cpu_ns=%llu\n",
                    offset ? "mixed" : "native",count*4+1,expected,samples[15],samples[29]);
    }
}
}

int main(int argc, char** argv) try {
    auto cpu = native_arm64();
    const std::string_view mode = argc == 2 ? argv[1] : "";
    // Only the bounded runtime enables the guard after its first submission.
    if (mode == "--benchmark" || mode == "--guarded") enable_native_instruction_guard(*cpu);
    const bool split = mode == "--split", wrong = mode == "--wrong-image";
    const bool patched = mode == "--patch-before-start", retry = mode == "--reprepare";
    if (loop_only && split) return 2;
    map_image(*cpu,split);
    if (mode == "--comparator") map_comparators(*cpu);
    if (!patched) create_main(*cpu);
    // Replace ADD with SUB either before admission or after it but before create().
    auto patch = [&] { cpu->write(code,std::array<uint8_t,1>{0x29}); };
    if (wrong) patch();
    check(arm_native_active(*cpu), "missing generated dispatcher");
    const bool expected = !split && !wrong;
    check(prepare_arm_session(*cpu,Clock::now()+std::chrono::seconds(5)) == expected &&
          arm_session_active(*cpu) == expected, "initial admission");
    if (patched) {
        patch();
        create_main(*cpu);
    }
    if (retry) check(!prepare_arm_session(*cpu,{}), "expired preparation accepted");
    if (!expected || patched || retry) {
        check(!arm_session_active(*cpu), "stale admission");
        try {
            cpu->run(0,512001,unlimited);
        } catch (const std::logic_error& error) {
            check(std::string_view(error.what()) == "arm_program_not_admitted" &&
                  !cpu->began_execution() && !native_reference_paths(*cpu), "unexpected dispatch");
            return 0;
        }
        throw std::runtime_error("unadmitted image dispatched");
    }
    if (mode == "--benchmark") benchmark(*cpu);
    else if (mode == "--comparator") comparator(*cpu);
    else if (mode == "--cuts") budget_cuts(*cpu);
    else if (argc == 1 || mode == "--guarded") verify(*cpu);
    else return 2;
} catch (const std::exception& e) {
    std::fprintf(stderr,"native_owner %s\n",e.what());
    return 1;
}
