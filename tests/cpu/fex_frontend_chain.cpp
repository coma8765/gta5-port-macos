#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, far_target = code + 4096;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address,
                    r.rip, r.rsp, r.rax, r.rdx, r.rcx, r.r8, r.r9);
}
}

int main(int argc, char** argv) {
    auto ref = unicorn(), trial = fexcore();
    const bool prefix = argc == 2 && std::string_view(argv[1]) == "--prefix";
    const bool lifetime = argc == 2 && std::string_view(argv[1]) == "--loop-total";
    if (argc == 2 && (prefix || lifetime || std::string_view(argv[1]) == "--coverage" ||
                      std::string_view(argv[1]) == "--coverage-guarded")) {
        // Two consecutive unsupported instructions at the same sites for
        // more than 16 iterations. Every following ADD/SUB/JNZ must be native.
        constexpr uint8_t loop[]{
            0x9f, 0x9f,                  // lahf; lahf
            0x83,0xc2,1, 0x83,0xe9,1,    // add edx,1; sub ecx,1
            0x75,0xf6, 0xcc,             // jnz loop; int3
        };
        constexpr uint8_t vector[]{
            0x9f, 0xc4,0xe2,0x79,0xa9,0xd1, // lahf; vfmadd213ss with reset MXCSR
            0x83,0xc2,1, 0xcc,
        };
        constexpr uint8_t cuts[]{
            0x83,0xea,1, 0x83,0xc2,1, // sub edx,1; add edx,1
            0x75,4,                   // jne ud2 (must not be taken)
            0x83,0xc2,4, 0xcc, 0x0f,0x0b,
        };
        constexpr uint8_t fault[]{0x9f, 0x8b,0x17}; // lahf; mov edx,[rdi]
        if (prefix || std::string_view(argv[1]) == "--coverage-guarded")
            enable_native_instruction_guard(*trial);
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->map(code, 4096, 5);
            cpu->write(code, loop);
            cpu->write(code + 32, vector);
            cpu->write(code + 64, fault);
            cpu->write(code + 96, cuts);
        }
        auto compare = [&](uint64_t pc, uint64_t budget, uint64_t stop = 0) {
            auto run = [&](Engine& cpu) {
                auto id = cpu.create({.rip=pc, .rcx=40});
                return cpu.run(id, budget, std::chrono::steady_clock::now() + 3s, stop);
            };
            auto a = run(*ref), b = run(*trial);
            if (state(a) != state(b)) throw std::runtime_error("coverage state mismatch");
            return b;
        };
        if (lifetime) {
            // A bounded launch has no frame reports. Exercise that path
            // independently of the later budget and checkpoint probes.
            for (unsigned i = 0; i < 2; ++i) {
                auto result = compare(code, 512);
                if (result.reason != Reason::service || result.state.rdx != 40)
                    throw std::runtime_error("lifetime loop exit");
            }
            return 0;
        }
        trial->profile_frame(1);
        compare(code, 512);
        compare(code + 96, 512); // Warm a coarse translation before delayed activation.
        trial->profile_frame(2);
        auto result = compare(code, 512);
        if (result.reason != Reason::service || result.state.rdx != 40)
            throw std::runtime_error("coverage loop exit");
        trial->profile_frame(3);
        if (compare(code + 32, 512).state.rdx != 1)
            throw std::runtime_error("coverage vector exit");
        trial->profile_frame(4);
        // Remaining 1026/1027/1028 puts the next poll after op 1/2/3.
        // No instruction in the prefix should be lost to Unicorn.
        for (unsigned cut : {1,2,3}) {
            auto done = compare(code + 96, 1025 + cut);
            if (done.reason != Reason::service || done.state.rdx != 4)
                throw std::runtime_error("interior poll lost flags or registers");
            if (compare(code + 96, cut).reason != Reason::budget)
                throw std::runtime_error("interior budget stop");
        }
        if (compare(code + 96, 512, code + 99).reason != Reason::stopped)
            throw std::runtime_error("interior checkpoint");
        trial->profile_frame(5);
        if (prefix) {
            constexpr auto pc = code + 128;
            constexpr uint8_t operations[]{
                0x83,0xc2,1, 0x8b,0x37,       // add edx,1; mov esi,[rdi]
                0x01,0xf2, 0x89,0x57,8,       // add edx,esi; mov [rdi+8],edx
                0x9f, 0x83,0xc2,4, 0xcc,      // lahf (Unicorn); add edx,4; int3
            };
            constexpr unsigned offsets[]{0,3,5,7,10,11,14};
            constexpr uint8_t seed[]{7,0,0,0,0,0,0,0,0xaa,0xbb,0xcc,0xdd};
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->map(far_target, 4096, 6);
                cpu->write(pc, operations);
            }
            auto test = [&](unsigned budget, uint64_t stop, uint64_t service, Reason reason,
                            unsigned offset, uint64_t base = far_target) {
                auto run = [&](Engine& cpu) {
                    cpu.write(far_target, seed);
                    auto id = cpu.create({.rip=pc, .rdi=base});
                    if (service) cpu.set_service_stop(id, service);
                    auto result = cpu.run(id, budget, std::chrono::steady_clock::now() + 3s, stop);
                    std::array<uint8_t, sizeof(seed)> memory{};
                    cpu.read(far_target, memory);
                    return std::pair{result, memory};
                };
                auto [a, left] = run(*ref);
                auto [b, right] = run(*trial);
                if (state(a) != state(b) || a.state.rsi != b.state.rsi || left != right ||
                    b.reason != reason || b.state.rip != pc + offset)
                    throw std::runtime_error("prefix boundary, flags or memory mismatch");
            };
            for (unsigned i = 1; i <= 6; ++i) {
                auto offset = offsets[i];
                test(i, 0, 0, Reason::budget, offset);
                test(512, pc + offset, 0, Reason::stopped, offset);
                test(512, 0, pc + offset, Reason::stopped, offset);
                test(1025 + i, 0, 0, Reason::service, sizeof(operations));
            }
            trial->profile_frame(6);
            // Earliest active boundary wins. A checkpoint inside an opcode
            // cannot become a guest instruction boundary.
            test(2, pc + 7, pc + 10, Reason::budget, 5);
            test(4, pc + 7, pc + 5, Reason::stopped, 5);
            test(2, pc + 5, 0, Reason::stopped, 5);
            test(512, pc + 4, 0, Reason::service, sizeof(operations));
            test(2, 0, 0, Reason::fault, 3, far_target + 4096);
            test(4, 0, 0, Reason::fault, 7, far_target + 4092);
        }
        for (unsigned n : {0,1,2,3,4,5,6,79,200,201,1025}) compare(code, n);
        for (unsigned offset : {0,1,2,5,8,10}) compare(code, 512, code + offset);
        if (compare(code + 64, 512).reason != Reason::fault)
            throw std::runtime_error("coverage memory fault");
        ref->cancel();
        trial->cancel();
        if (compare(code, 512).reason != Reason::cancelled)
            throw std::runtime_error("coverage cancellation");
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--rollover") {
        // Force CompileCode to grow its initial 16 MiB cache while publishing
        // a region. Each checked ADD also validates the accumulator on exit.
        constexpr unsigned count = 192 * 1024;
        constexpr auto data = code + 2 * count + 4096;
        std::vector<uint8_t> stream(2 * count + 1);
        for (unsigned i = 0; i < count; ++i) {
            stream[2 * i] = 0x03; // add eax,[rdi]
            stream[2 * i + 1] = 0x07;
        }
        stream.back() = 0xcc;
        trial->map(code, 2 * count + 4096, 5);
        trial->map(data, 4096, 6);
        trial->write(code, stream);
        trial->write(data, std::array<uint8_t,4>{1,0,0,0});
        auto id = trial->create({.rip=code, .rdi=data});
        auto e = trial->run(id, count + 1025, std::chrono::steady_clock::now() + 20s);
        trial->profile_frame(0);
        if (e.reason != Reason::service || e.state.rax != count || e.state.rip != code + stream.size())
            throw std::runtime_error("JIT cache rollover state");
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--groups") {
        // Rotate through carry by CL, register and memory forms.
        constexpr uint8_t probes[]{0xd3,0xd0,0xcc, 0xd3,0x1f,0xcc};
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->map(code, 4096, 5);
            cpu->map(far_target, 4096, 6);
            cpu->write(code, probes);
        }
        for (unsigned offset : {0, 3}) {
            auto run = [&](Engine& cpu) {
                auto id = cpu.create({.rip=code + offset, .rax=19, .rdi=far_target, .rcx=1});
                return cpu.run(id, 128, std::chrono::steady_clock::now() + 3s);
            };
            auto a = run(*ref), b = run(*trial);
            if (a.reason != Reason::service || state(a) != state(b))
                throw std::runtime_error("group interval state mismatch");
        }
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--retained") {
        // Independent zero-length probes train two slots. Repeat them in
        // the same order to expose accidental sharing of the last decline.
        constexpr uint8_t probes[]{0x9f, 0xcc, 0x0f, 0xc8, 0xcc}; // LAHF and BSWAP EAX
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->map(code, 4096, 5);
            cpu->write(code, probes);
        }
        for (unsigned offset : {0, 2, 0, 2}) {
            auto run = [&](Engine& cpu) {
                auto id = cpu.create({.rip=code + offset, .rax=0x12345678});
                return cpu.run(id, 128, std::chrono::steady_clock::now() + 3s);
            };
            auto a = run(*ref), b = run(*trial);
            if (a.reason != Reason::service || state(a) != state(b))
                throw std::runtime_error("retained interval state mismatch");
        }
        return 0;
    }
    constexpr uint8_t program[]{
        0xb8,5,0,0,0,              // mov eax,5
        0x48,0x01,0xd0,            // +5: add rax,rdx
        0x48,0x83,0xe9,1,          // sub rcx,1
        0x75,0xf7,                 // jne +5, interior backedge
        0x48,0x39,0xd0,            // cmp rax,rdx
        0x74,0x05,                 // je +24
        0x49,0x89,0xc0,            // mov r8,rax
        0xeb,0x03,                 // jmp +27
        0x49,0x89,0xd1,            // +24: mov r9,rdx
        0xe9,0xe0,0x0f,0,0,        // +27: jmp to next page
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(far_target, 4096, 5);
        cpu->write(code, program);
        cpu->write(far_target, std::array<uint8_t,5>{0x48,0x83,0xc0,1,0xcc});
        cpu->write(far_target+4095, std::array<uint8_t,1>{0x90});
    }
    auto compare = [&](Registers input, uint64_t budget, uint64_t stop = 0, uint64_t service = 0) {
        auto run = [&](Engine& cpu) {
            const auto id = cpu.create(input);
            if (service) cpu.set_service_stop(id, service);
            return cpu.run(id, budget, std::chrono::steady_clock::now() + 3s, stop);
        };
        const auto a = run(*ref), b = run(*trial);
        if (state(a) != state(b)) {
            for (const auto* e : {&a, &b})
                std::fprintf(stderr, "input=%llx budget=%llu stop=%llx reason=%d rip=%llx r9=%llx trap=%llx\n",
                    input.rip, budget, stop, int(e->reason), e->state.rip, e->state.r9, e->trap_pc);
            throw std::runtime_error("FEX direct edge state mismatch");
        }
        return b;
    };
    const Registers start{.rip=code, .rdx=2, .rcx=4};
    for (unsigned i = 0; i < 10; ++i) {
        if (compare(start, 512).state.rax != 14) throw std::runtime_error("warm branch target");
        compare({.rip=code, .rdx=uint64_t(-5), .rcx=2}, 512);
    }
    for (unsigned split = 1; split <= 21; ++split) compare(start, split);
    for (unsigned offset : {5,8,12,14,17,19,22,27,4096,4096+4}) {
        compare(start, 512, code + offset);
        compare(start, 512, 0, code + offset);
    }
    // Budgets spanning multiple deadline polls cannot bypass the guard.
    compare({.rip=code, .rdx=2, .rcx=1500}, 4107);
    compare({.rip=far_target+4095}, 20);
    for (auto* cpu : {ref.get(), trial.get()})
        cpu->write(far_target+3, std::array<uint8_t,1>{7});
    if (compare(start, 512).state.rax != 20) throw std::runtime_error("stale branch target");
    // Verify a whole region between polls independently of shorter cases.
    trial->profile_frame(0);
    const auto linked = compare({.rip=code, .rdx=2, .rcx=300}, 1000);
    if (linked.state.rax != 612 || linked.reason != Reason::service)
        throw std::runtime_error("bad linked sum");
    trial->profile_frame(1);

    // Frame 2 is a six-op, register-only hardware path. No vector state
    // is read until it has been defined by a preceding full-width write.
    constexpr auto vector_pc = code + 512, bytes = code + 8192;
    constexpr uint8_t ops[]{
        0xc5,0xf9,0x6e,0xc0,        // vmovd xmm0,eax
        0xc5,0xf9,0x6e,0xca,        // vmovd xmm1,edx
        0xc5,0xf8,0x57,0xd1,        // vxorps xmm2,xmm0,xmm1
        0xc4,0xc1,0x79,0x7e,0xd1,   // vmovd r9d,xmm2
        0xc4,0x61,0xf9,0x6e,0xc0,   // vmovq xmm8,rax
        0xc4,0xc1,0x6c,0x57,0xd0,   // vxorps ymm2,ymm2,ymm8
        0xcc,
    };
    constexpr Registers vector_input{.rip=vector_pc, .rax=0x1234567887654321, .rdx=0xfeffeedd, .r9=~0ULL};
    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(vector_pc, ops);
    auto vx = compare(vector_input, 512);
    if (vx.reason != Reason::service || vx.state.r9 != uint32_t(vector_input.rax ^ vector_input.rdx))
        throw std::runtime_error("register VEX result");
    trial->profile_frame(2);
    for (unsigned split = 1; split <= 6; ++split) compare(vector_input, split);
    compare(vector_input, 512, vector_pc + 12);

    // Seed all four lanes through the reference engine, then force a
    // new dispatch at a register-only span. A lazy import of YMM3 must
    // not overwrite the just-computed YMM0, including after a budget split.
    constexpr auto seeded = vector_pc + 128;
    constexpr uint8_t mixed[]{
        0xc5,0xfe,0x6f,0x1f,       // vmovdqu ymm3,[rdi]
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
        0xc5,0xf9,0x6e,0xc0,       // vmovd xmm0,eax
        0xc5,0xfc,0x57,0xd3,       // vxorps ymm2,ymm0,ymm3
        0xc5,0xe9,0xef,0xdb,       // vpxor xmm3,xmm2,xmm3
        0xc5,0xfe,0x7f,0x47,0x20,  // vmovdqu [rdi+32],ymm0
        0xc5,0xfe,0x7f,0x57,0x40,  // vmovdqu [rdi+64],ymm2
        0xc5,0xfe,0x7f,0x5f,0x60,  // vmovdqu [rdi+96],ymm3
        0xcc,
    };
    std::array<uint8_t,32> pattern{};
    for (unsigned i=0; i<pattern.size(); ++i) pattern[i] = uint8_t(i * 7 + 13);
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(bytes, 4096, 6);
        cpu->write(bytes, pattern);
        cpu->write(seeded, mixed);
    }
    for (unsigned split : {2,3,4,5}) {
        auto finish = [&](Engine& cpu) {
            auto id = cpu.create({.rip=seeded, .rax=vector_input.rax, .rdi=bytes});
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            if (cpu.run(id, split, deadline).reason != Reason::budget ||
                cpu.run(id, 512, deadline).reason != Reason::service)
                throw std::runtime_error("VEX split exit");
            std::array<uint8_t,96> result{};
            cpu.read(bytes + 32, result);
            return result;
        };
        if (finish(*ref) != finish(*trial)) throw std::runtime_error("VEX lazy lane import");
    }

    // Near JNE shares its second opcode byte with TEST. ADD sets AF for
    // both inputs. LAHF exposes it in AH at the reference handoff.
    constexpr auto jne_pc = code + 768;
    constexpr uint8_t near_jne[]{
        0x83,0xc0,1,             // add eax,1
        0x0f,0x85,5,0,0,0,       // jne to lahf
        0xb9,1,0,0,0,            // mov ecx,1
        0x9f,                    // lahf
        0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(jne_pc, near_jne);
    for (uint64_t eax : {15u, 0xffffffffu}) {
        const auto result = compare({.rip=jne_pc, .rax=eax, .rcx=0}, 512);
        if (result.reason != Reason::service || !(result.state.rax & 0x1000) ||
            result.state.rcx != uint64_t(eax == 0xffffffffu))
            throw std::runtime_error("near JNE must preserve AF");
    }
    constexpr auto scalar_pc = code + 1024;
    constexpr uint8_t arithmetic[]{
        0x0f,0xae,0x17,            // ldmxcsr [rdi]
        0xc5,0xf9,0x6e,0xc0,       // vmovd xmm0,eax
        0xc5,0xf9,0x6e,0xca,       // vmovd xmm1,edx
        0xc5,0xfa,0x58,0xd1,       // vaddss xmm2,xmm0,xmm1
        0xc5,0xea,0x59,0xd1,       // vmulss xmm2,xmm2,xmm1
        0xc4,0xe2,0x79,0xa9,0xd1,  // vfmadd213ss xmm2,xmm0,xmm1
        0xc5,0xf9,0x7e,0xd0,       // vmovd eax,xmm2
        0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) cpu->write(scalar_pc, arithmetic);
    auto scalar = [&](Engine& cpu, uint32_t a, uint8_t mode, bool profile) {
        cpu.write(bytes, std::array<uint8_t,4>{mode,0x1f,0,0});
        auto id = cpu.create({.rip=scalar_pc, .rax=a, .rdi=bytes, .rdx=0x40000000});
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        if (cpu.run(id, 1, deadline).reason != Reason::budget)
            throw std::runtime_error("MXCSR initialization");
        if (profile) cpu.profile_frame(3);
        auto result = cpu.run(id, 512, deadline);
        if (profile) cpu.profile_frame(4);
        return result;
    };
    for (auto a : {0x3fc00000u, 0x80000000u, 0x7fc00055u, 1u, 0x7f7fffffu}) {
        for (auto mode : {0xa0, 0x80}) {
            auto x = scalar(*ref, a, mode, false);
            auto y = scalar(*trial, a, mode, a == 0x3fc00000u && mode == 0xa0);
            if (state(x) != state(y) || (a == 0x3fc00000u && y.state.rax != 0x41480000u))
                throw std::runtime_error("scalar FMA differential");
        }
    }

    // (1 + 2^-23) * (1 - 2^-23) - 1 = -2^-46. A separately rounded
    // product would give zero. Keep AF, CF, PF and ZF live across the
    // checked memory accesses and the lazy MXCSR import.
    constexpr auto fused_pc = code + 1280;
    constexpr uint8_t fused[]{
        0x0f,0xae,0x57,0x60,        // ldmxcsr [rdi+96]
        0x83,0xc0,1,                // add eax,1
        0xc5,0xfe,0x6f,0x07,        // vmovdqu ymm0,[rdi]
        0xc5,0xfe,0x6f,0x4f,0x20,   // vmovdqu ymm1,[rdi+32]
        0xc5,0xfe,0x6f,0x57,0x40,   // vmovdqu ymm2,[rdi+64]
        0xc4,0xe2,0x71,0xa9,0xc2,   // vfmadd213ss xmm0,xmm1,xmm2
        0xc5,0xfe,0x7f,0x07,        // vmovdqu [rdi],ymm0
        0x9f,                       // lahf
        0x0f,0xae,0x5f,0x64,        // stmxcsr [rdi+100]
        0xcc,
    };
    using Words = std::array<uint32_t,26>;
    using Buffer = std::array<uint8_t,sizeof(Words)>;
    constexpr Words input{
        0x3f800001,11,12,13,14,15,16,17,
        0x3f7ffffe,21,22,23,24,25,26,27,
        0xbf800000,31,32,33,34,35,36,37,
        0x1fa4,0,
    };
    auto expected = input;
    expected[0] = 0xa8800000;
    for (unsigned i = 4; i < 8; ++i) expected[i] = 0;
    expected[25] = input[24];
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->write(fused_pc, fused);
        cpu->write(bytes, std::bit_cast<Buffer>(input));
        const auto id = cpu->create({.rip=fused_pc, .rax=0xffffffffu, .rdi=bytes});
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        if (cpu->run(id, 1, deadline).reason != Reason::budget)
            throw std::runtime_error("fused MXCSR initialization");
        if (cpu == trial.get()) cpu->profile_frame(5);
        const auto result = cpu->run(id, 512, deadline);
        if (cpu == trial.get()) cpu->profile_frame(6);
        Buffer saved{};
        cpu->read(bytes, saved);
        if (result.reason != Reason::service || result.state.rip != fused_pc + sizeof(fused) ||
            result.state.rax != 0x5700 || std::bit_cast<Words>(saved) != expected)
            throw std::runtime_error("fused cancellation, flags, upper lanes or MXCSR");
    }
}
