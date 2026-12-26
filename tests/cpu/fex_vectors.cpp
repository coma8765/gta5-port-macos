#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page;
using Bytes = std::vector<uint8_t>;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

auto registers(const Registers& r) {
    return std::tie(r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void compare(Engine& reference, Engine& candidate, Registers start, uint64_t budget,
             Reason expected, uint64_t stop = 0) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    auto a = reference.create(start);
    auto b = candidate.create(start);
    auto step = [&](uint64_t count, uint64_t breakpoint, Reason reason) {
        auto x = reference.run(a, count, deadline, breakpoint);
        auto y = candidate.run(b, count, deadline, breakpoint);
        if (x.reason != reason || x.reason != y.reason)
            std::cerr << "entry=" << start.rip << " expected=" << int(reason)
                      << " ref=" << int(x.reason) << " " << x.detail
                      << " trial=" << int(y.reason) << " " << y.detail << '\n';
        check(x.reason == reason && x.reason == y.reason, "exit reason");
        check(x.detail == y.detail && x.trap_pc == y.trap_pc && x.fault_address == y.fault_address,
              "trap or fault mismatch");
        if (registers(x.state) != registers(y.state)) {
            std::array<uint8_t, 8> bytes{};
            reference.read(start.rip, bytes);
            std::cerr << std::hex << "entry=" << start.rip << " bytes=";
            for (auto byte : bytes) std::cerr << ' ' << unsigned(byte);
            auto print = [](const auto&... values) {
                ((std::cerr << ' ' << values), ...);
            };
            std::cerr << "\nunicorn";
            std::apply(print, registers(x.state));
            std::cerr << "\nfexcore";
            std::apply(print, registers(y.state));
            std::cerr << std::dec << '\n';
            throw std::runtime_error("register mismatch");
        }
        check(reference.began_execution() == candidate.began_execution(), "dispatch mismatch");
        std::array<uint8_t, page> left{}, right{};
        reference.read(data, left);
        candidate.read(data, right);
        check(left == right, "vector lanes or saved flags differ");
    };
    step(budget, stop, expected);
    if (expected == Reason::budget || expected == Reason::stopped) step(64, 0, Reason::service);
}

// A writable page followed by a protected page in the same host allocation.
// Make the boundary visible to both the FEX TLB and the reference engine.
void vector_boundaries(Engine& reference, Engine& candidate) {
    constexpr uint64_t extent = 4 * page, boundary = 0x204000;
    constexpr uint64_t entry = code + 2048;
    std::array<uint8_t, 64> pattern{};
    for (unsigned i = 0; i < pattern.size(); ++i) pattern[i] = 0xff ^ (11 * i);
    for (auto* e : {&reference, &candidate}) {
        e->map(boundary - extent, 2 * extent, 6);
        e->write(boundary - 32, pattern);
        e->protect_data(boundary, extent, 4);
    }
    auto install = [&](const Bytes& bytes) {
        for (auto* e : {&reference, &candidate}) e->write(entry, bytes);
    };
    auto run = [&](uint64_t address, unsigned budget, Reason reason) {
        Registers start{.rip = entry, .rdi = data, .rsi = address};
        compare(reference, candidate, start, budget, reason);
        std::array<uint8_t, 64> a{}, b{};
        reference.read(boundary - 32, a);
        candidate.read(boundary - 32, b);
        check(a == b, "vector page boundary mismatch");
    };

    // The checked reference supports aligned VMOVDQA. Check the entire
    // result after uninterrupted execution and after a one-op budget cut.
    install({
        0xc5,0xfd,0x6f,0x06,        // vmovdqa ymm0,[rsi]
        0xc5,0xfe,0x7f,0x47,0x40,   // vmovdqu [rdi+64],ymm0
        0xcc,
    });
    std::array<uint8_t, 32> aligned{};
    reference.read(data, aligned);
    for (unsigned budget : {3u, 1u}) {
        for (auto* e : {&reference, &candidate}) e->write(data + 64, std::span(pattern).first(32));
        run(data, budget, budget == 1 ? Reason::budget : Reason::service);
        std::array<uint8_t, 32> actual{};
        candidate.read(data + 64, actual);
        check(actual == aligned, "aligned VMOVDQA payload");
        run(data + 1, budget, Reason::fault);
    }

    // Aligned packed-double moves copy all four qwords.
    install({
        0xc5,0xfd,0x28,0x06,        // vmovapd ymm0,[rsi]
        0xc5,0xfe,0x7f,0x47,0x40,   // compare seeded high lanes via vmovdqu
        0xcc,
    });
    for (unsigned budget : {3u, 1u}) {
        run(boundary, budget, budget == 1 ? Reason::budget : Reason::service);
        std::array<uint8_t, 32> actual{};
        candidate.read(data + 64, actual);
        check(std::equal(actual.begin(), actual.end(), pattern.begin() + 32), "aligned VMOVAPD payload");
        run(boundary + 1, budget, Reason::fault);
    }

    install({
        0xc5,0xfe,0x6f,0x06,           // vmovdqu ymm0,[rsi] across RW/R
        0xc5,0xfe,0x7f,0x47,0x40,      // observe all 32 bytes
        0xc5,0xf8,0x28,0xc0,           // vmovaps xmm0,xmm0 with nonzero upper lanes
        0xc5,0xfe,0x7f,0x47,0x60,
        0xc5,0xf8,0x57,0xc0,           // clear lanes before reusing the same destination
        0xc5,0xfa,0x10,0xc0,           // vmovss xmm0,xmm0,xmm0
        0xc5,0xfe,0x7f,0x87,0x80,0,0,0,
        0xcc,
    });
    for (unsigned n = 1; n <= 8; ++n)
        run(boundary - 13, n, n == 8 ? Reason::service : Reason::budget);
    std::array<uint8_t, 32> packed{};
    candidate.read(data + 64, packed);
    check(std::equal(packed.begin(), packed.end(), pattern.begin() + 19), "unaligned packed load");

    // Seed dirty YMMH in XMM8's parent, cross a linkable branch and
    // observe the complete register in the same block as the load.
    for (uint8_t prefix : {0x7a, 0x7b}) {
        const unsigned width = prefix == 0x7a ? 4 : 8;
        install({
            0xc5,0x7e,0x6f,0x07,        // vmovdqu ymm8,[rdi]
            0xeb,0x00,                  // jump to scalar block
            0xc5,prefix,0x10,0x06,      // vmovss/sd xmm8,[rsi]
            0xc5,0x7e,0x7f,0x47,0x40,   // vmovdqu [rdi+64],ymm8
            0xcc,
        });
        std::array<uint8_t, 32> expected{};
        candidate.read(data, expected);
        check(std::any_of(expected.begin() + 16, expected.end(), [](uint8_t v) { return v; }),
              "missing dirty YMMH seed");
        expected.fill(0);
        std::copy_n(pattern.begin() + 32, width, expected.begin());
        for (unsigned n = 0; n < 12; ++n) {
            run(boundary, 5, Reason::service);
            candidate.read(data + 64, packed);
            check(packed == expected, "scalar load retained stale YMM bits");
        }
        for (unsigned n = 1; n < 5; ++n) run(boundary, n, Reason::budget);
        run(boundary + extent, 5, Reason::fault);
        run(boundary + extent - width + 1, 5, Reason::fault);
    }

    for (uint8_t prefix : {0xf8, 0xf9}) {
        install({
            0xc5,0xfe,0x6f,0x37,          // vmovdqu ymm6,[rdi]
            0xc5,prefix,0x13,0x36,        // vmovlps/lpd [rsi],xmm6
            0xc5,0xfe,0x7f,0x77,0x40,     // observe the unchanged source
            0xcc,
        });
        std::array<uint8_t, 32> source{};
        candidate.read(data, source);
        // The store aliases lane 1 of the original guest load. XMM6
        // and RSI also use the same index in distinct register files.
        run(data + 8, 4, Reason::service);
        candidate.read(data + 64, packed);
        check(packed == source, "low move corrupted its source");
        for (auto* e : {&reference, &candidate}) e->write(data, source);
        for (unsigned n = 1; n <= 4; ++n) {
            for (auto* e : {&reference, &candidate}) e->write(boundary - 32, pattern);
            run(boundary - 8, n, n == 4 ? Reason::service : Reason::budget);
            auto expected = pattern;
            std::copy_n(source.begin(), 8, expected.begin() + 24);
            std::array<uint8_t, 64> actual{};
            candidate.read(boundary - 32, actual);
            check(actual == expected, "incorrect low move extent");
        }
        run(boundary - 4, 4, Reason::fault);
        run(boundary, 4, Reason::fault);
    }
    for (uint8_t prefix : {0xfa, 0xfb}) {
        const unsigned width = prefix == 0xfa ? 4 : 8;
        install({
            0xc5,0xf8,0x57,0xc0,
            0xc5,prefix,0x10,0x06,       // vmovss/sd xmm0,[rsi]
            0xc5,0xfe,0x7f,0x47,0x40,    // expose any accidental wide read
            0xc5,0xfe,0x6f,0x0f,
            0xc5,prefix,0x11,0x0e,       // store exactly to the page end
            0xcc,
        });
        for (unsigned n = 1; n <= 6; ++n) {
            for (auto* e : {&reference, &candidate}) e->write(boundary - 32, pattern);
            run(boundary - width, n, n == 6 ? Reason::service : Reason::budget);
            candidate.read(data + 64, packed);
            check(std::equal(packed.begin(), packed.begin() + width, pattern.begin() + 32 - width),
                  "narrow load payload");
        }
    }
    install({
        0xc5,0xfe,0x6f,0x07,
        0xc5,0xfe,0x7f,0x06, // vmovdqu [rsi],ymm0
        0xcc,
    });
    run(boundary - 32, 3, Reason::service);
    run(boundary - 16, 3, Reason::fault);
    run(boundary, 3, Reason::fault);
    for (auto* e : {&reference, &candidate}) e->protect_data(boundary, extent, 6);
    run(boundary - 16, 3, Reason::service);
}

void differential(bool aot) {
    auto reference = unicorn();
    auto candidate = fexcore(aot);
    Bytes program{
        0xc5,0xfe,0x6f,0x07,       // vmovdqu ymm0,[rdi]
        0xc5,0xfe,0x6f,0x4f,0x20,  // vmovdqu ymm1,[rdi+32]
        0xc5,0xf0,0x57,0xc0,       // vxorps xmm0,xmm1,xmm0 (source aliases destination)
        0xc5,0xf9,0x6e,0xc8,       // vmovd xmm1,eax
        0xc4,0xe1,0xf9,0x6e,0xd2,  // vmovq xmm2,rdx
        0xc5,0xf9,0x7e,0xc9,       // vmovd ecx,xmm1
        0xc4,0xc1,0xf9,0x7e,0xd0,  // vmovq r8,xmm2
        0xc5,0xfe,0x7f,0x47,0x40,  // save all 256 bits to catch stale upper lanes
        0xc5,0xfe,0x7f,0x4f,0x60,
        0xc5,0xfe,0x7f,0x97,0x80,0,0,0,
        0xcc,
    };
    const auto arithmetic = code + program.size();
    for (uint8_t op : {0x89, 0x01, 0x29, 0x31, 0x09, 0x21, 0x39, 0x85}) {
        program.insert(program.end(), {
            0x49,0x89,0xc1, // mov r9,rax
            0x49,op,0xd1,   // op r9,rdx
            0x9c,0x59,      // pushfq, pop rcx
            0xcc,
        });
    }
    const auto fault = code + program.size();
    program.insert(program.end(), {0x48,0x01,0xd0, 0x48,0x89,0xc1, 0x48,0x8b,0x00}); // load [rax]
    const auto overwrite = code + program.size();
    program.insert(program.end(), {
        0x48,0x89,0xd0, 0x48,0x89,0xc8, // two writes to rax
        0x48,0x39,0xc8, 0x48,0x85,0xd2, // only the last flags survive
        0xc5,0xf8,0x57,0xc0, 0x9c,0x59,0xcc,
    });
    const auto moves = code + program.size();
    program.insert(program.end(), {
        0xc5,0xfe,0x6f,0x07,            // vmovdqu ymm0,[rdi]
        0xc5,0xfc,0x29,0xc2,            // vmovaps ymm2,ymm0
        0xc5,0xfc,0x11,0x57,0x41,       // vmovups [rdi+65],ymm2
        0xc5,0xf0,0x57,0xc9,            // vxorps xmm1,xmm1,xmm1
        0xc5,0xf8,0x10,0x4f,0x20,       // vmovups xmm1,[rdi+32]
        0xc5,0xf2,0x10,0xca,            // vmovss xmm1,xmm1,xmm2
        0xc5,0xfe,0x7f,0x4f,0x60,       // inspect merge and cleared YMMH
        0xc5,0xfb,0x10,0x4f,0x10,       // vmovsd xmm1,[rdi+16]
        0xc5,0xfe,0x7f,0x8f,0x80,0,0,0,
        0xc5,0xfa,0x11,0x87,0xa0,0,0,0, // vmovss [rdi+160],xmm0
        0xc5,0xfa,0x10,0x07,            // narrow load with nonzero prior YMMH
        0xc5,0xfe,0x7f,0x87,0xc0,0,0,0,
        0xcc,
    });
    const auto indexed = code + program.size();
    program.insert(program.end(), {
        0xc4,0x21,0x7c,0x10,0x04,0x0f, // vmovups ymm8,[rdi+r9]
        0xc5,0x7c,0x11,0x87,0x00,1,0,0, // vmovups [rdi+256],ymm8
        0xcc,
    });
    std::array<uint8_t, 64> seed{};
    for (unsigned i = 0; i < seed.size(); ++i) seed[i] = 3 + 7 * i;
    for (auto* engine : {reference.get(), candidate.get()}) {
        engine->map(code, page, 1);
        engine->map(data, page, 6);
        engine->write(code, program);
        engine->write(data, seed);
    }
    Registers start{.rip = code, .rsp = data + page, .rax = 0x7fffffffffffffff,
                    .rdi = data, .rdx = 0xfedcba9876543210, .rcx = UINT64_MAX};
    for (unsigned i = 0; i < 8; ++i) compare(*reference, *candidate, start, 32, Reason::service);
    for (unsigned n = 1; n <= 10; ++n) compare(*reference, *candidate, start, n, Reason::budget);
    compare(*reference, *candidate, start, 32, Reason::stopped, code + 17);
    for (start.rip = arithmetic; start.rip < fault; start.rip += 9) {
        for (unsigned i = 0; i < 8; ++i) {
            start.rdx = i & 1 ? 1 : UINT64_MAX;
            compare(*reference, *candidate, start, 16, Reason::service);
        }
        compare(*reference, *candidate, start, 1, Reason::budget);
        compare(*reference, *candidate, start, 16, Reason::stopped, start.rip + 3);
    }
    start.rip = overwrite;
    compare(*reference, *candidate, start, 32, Reason::service);
    compare(*reference, *candidate, start, 1, Reason::budget);
    compare(*reference, *candidate, start, 32, Reason::stopped, overwrite + 3);
    // Privileged replacement must invalidate any previously selected plan.
    for (auto* engine : {reference.get(), candidate.get()})
        engine->write(overwrite + 5, Bytes{0xd0});
    compare(*reference, *candidate, start, 32, Reason::service);
    start.rip = moves;
    compare(*reference, *candidate, start, 32, Reason::service);
    for (unsigned n = 1; n <= 12; ++n) compare(*reference, *candidate, start, n, Reason::budget);
    start.rip = indexed;
    start.r9 = 13;
    compare(*reference, *candidate, start, 32, Reason::service);
    start.r9 = page - 16;
    compare(*reference, *candidate, start, 32, Reason::fault);
    start.rip = fault;
    start.rax = 0x200000;
    for (unsigned i = 0; i < 8; ++i) compare(*reference, *candidate, start, 16, Reason::fault);
    vector_boundaries(*reference, *candidate);
    // The replacement tests invalidate every PC slot. Revisit unchanged
    // launch code so the persisted entry plan has a reusable seed.
    start.rip = code;
    start.rax = 0x7fffffffffffffff;
    compare(*reference, *candidate, start, 32, Reason::service);
}
}

int main() try {
    differential(false);
    differential(true);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
