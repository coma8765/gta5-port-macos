#include "ps5/cpu.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, data = 0x100004000, extent = 16384, end = data + extent;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
struct Case {
    const char* name;
    std::vector<uint8_t> bytes;
    uint64_t address = data + 3;
    bool readonly = false;
    unsigned fault_offset = 0;
};
const Case cases[]{
    // A full access followed by an interior slice, including the last
    // legal dword on a page. Stores must be observed by subsequent loads.
    {"read_slice", {0x48,0x8b,7, 0x8b,0x57,4}, end - 8, true},
    {"write_slice", {0x48,0x89,7, 0x89,0x57,3, 0x48,0x8b,7}},
    {"negative_disp", {0x48,0x8b,0x47,0xf8, 0x8b,0x57,0xfc}, data + 8},
    {"sib", {0x48,0x8b,4,0x8f, 0x8b,0x54,0x8f,4}, data},
    {"unrelated_write", {0x48,0x8b,7, 0x48,0x89,0xf1, 0x8b,0x57,4}},
    {"two_ranges", {0x48,0x89,7, 0x48,0x8b,0x4f,8, 0x8b,0x57,4}, data},
    {"byte", {0x48,0x89,7, 0x88,0x57,7}},
    {"restored", {0x48,0x8b,7, 0x89,0x57,4}, data},
    // Reject permission strengthening, a wider access, a different SIB
    // scale and a displacement outside the proven span.
    {"readonly", {0x48,0x8b,7, 0x89,0x57,4}, data, true, 3},
    {"wider", {0x8b,7, 0x48,0x8b,7}, end - 4, false, 2},
    {"outside", {0x48,0x8b,7, 0x8b,0x57,8}, end - 8, false, 3},
    {"scale", {0x48,0x8b,4,0x0f, 0x8b,0x14,0xcf}, end - 16, false, 4},
    {"base", {0x48,0x8b,7, 0x48,0x89,0xf7, 0x8b,0x57,4}, data, false, 6},
    {"index", {0x48,0x8b,4,0x0f, 0x48,0x89,0xf1, 0x8b,0x14,0x0f}, data, false, 7},
    {"partial_index", {0x48,0x8b,4,0x0f, 0xb1,0x20, 0x8b,0x14,0x0f}, end - 16, false, 6},
    {"load_base", {0x8b,0x3f, 0x8b,0x17}, data, false, 2},
    // CMOV requires natural alignment in this frontend. The unaligned
    // MOV proof cannot authorize the contained dword for a native CMOV.
    {"alignment", {0x48,0x8b,7, 0x0f,0x45,0x57,4}},
};
}
int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, extent, 6);
        uint64_t pc = code;
        for (const auto& c : cases) {
            auto bytes = c.bytes;
            bytes.push_back(0xcc);
            cpu->write(pc, bytes);
            pc += 16;
        }
    }
    unsigned seq = 0;
    uint64_t pc = code;
    for (const auto& c : cases) {
        std::array<uint8_t,16> seed{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        const uint64_t start = c.address > end - seed.size() ? end - seed.size() : data;
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(start, seed);
            if (c.readonly) cpu->protect_data(data, extent, 4);
        }
        const Registers initial{.rip=pc, .rax=0x123456789abcdef0ULL, .rdi=c.address, .rsi=end, .rdx=0xabcdef55, .rcx=2};
        auto a = ref->create(initial), b = trial->create(initial);
        trial->profile_frame(seq++);
        auto x = ref->run(a, 64, std::chrono::steady_clock::now() + 3s);
        auto y = trial->run(b, 64, std::chrono::steady_clock::now() + 3s);
        trial->profile_frame(seq++);
        decltype(seed) left{}, right{};
        ref->read(start, left);
        trial->read(start, right);
        bool correct = c.fault_offset ? x.reason == Reason::fault && x.state.rip == pc + c.fault_offset
                                      : x.reason == Reason::service && x.trap_pc == pc + c.bytes.size();
        if (!correct || state(x) != state(y) || left != right) throw std::runtime_error(c.name);
        if (c.readonly) {
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
        }
        pc += 16;
    }

    // Stop after the wide store in write_slice. The already translated
    // interior store must recheck permissions when entered independently.
    const Registers cut{.rip=code + 16, .rax=0x0123456789abcdefULL, .rdi=data, .rdx=0x12345678};
    const auto a = ref->create(cut), b = trial->create(cut);
    for (auto reason : {Reason::budget, Reason::fault}) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        const auto budget = reason == Reason::budget ? 1 : 64;
        auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
        if (x.reason != reason || x.state.rip != cut.rip + 3 || state(x) != state(y))
            throw std::runtime_error("resume after permission downgrade");
        if (reason == Reason::budget)
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 4);
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
