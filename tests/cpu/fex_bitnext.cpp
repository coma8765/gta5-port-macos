#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
using Bytes = std::vector<uint8_t>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
    }
    unsigned frame = 0;
    uint64_t pc = code;
    auto probe = [&](std::string form, unsigned index, const Bytes& op, Registers input,
                     uint64_t fault = 0) {
        // ADD seeds flags and makes replay of the committed prefix visible.
        Bytes bytes{0x83, 0xc2, 1};
        bytes.insert(bytes.end(), op.begin(), op.end());
        bytes.insert(bytes.end(), {0x0f, 0x92, 0xc1}); // SETB CL consumes CF in the block
        const auto trap = pc + bytes.size();
        bytes.insert(bytes.end(), {0xcc, 0x9c, 0x59, 0xcc}); // PUSHFQ/POP RCX outside profile
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        input.rip = pc;
        input.rsp = stack;
        constexpr uint64_t seeds[]{0x7fffffff, 0xffffffff, 1};
        input.rdx = seeds[index % 3];
        auto a = ref->create(input), b = trial->create(input);
        auto compare = [&](Reason reason, uint64_t rip) {
            const auto limit = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, 64, limit), y = trial->run(b, 64, limit);
            if (x.reason != reason || x.state.rip != rip || state(x) != state(y) ||
                (fault && x.fault_address != fault))
                throw std::runtime_error(form + " case " + std::to_string(index) +
                                         " mismatch at " + std::to_string(rip));
        };
        std::fprintf(stderr, "BIT_CASE %u %s %u\n", frame, form.c_str(), index);
        trial->profile_frame(frame++);
        if (fault) compare(Reason::fault, pc + 3);
        else compare(Reason::service, trap + 1);
        trial->profile_frame(frame++);
        if (!fault) compare(Reason::service, trap + 4);
        pc += 32;
    };

    constexpr const char* names[]{"BT", "BTS", "BTR", "BTC"};
    for (unsigned action = 0; action < 4; ++action) {
        const auto opcode = uint8_t(0xa3 + action * 8);
        for (unsigned bits : {32u, 64u}) {
            const auto name = std::string(names[action]) + std::to_string(bits);
            const unsigned indices[]{0, bits - 1, bits, bits + 1, 255, 7};
            for (unsigned i = 0; i < 6; ++i) {
                const bool high = i == 1 || i == 3;
                const auto index = indices[i];
                const uint64_t reg = i == 4 ? ~0ULL : index;
                const uint64_t bit = 1ULL << (index % bits);
                const uint64_t value = (bits == 32 ? 0xfeedface00000000ULL : 0) |
                                       (i == 1 || i == 2 || i == 4 ? bit : 0);
                for (bool imm : {false, true}) {
                    // EAX/EDI or R11/R9. Last register case aliases both operands.
                    const bool alias = !imm && i == 5;
                    const unsigned src = imm ? 4 + action : (alias ? 0 : high ? 1 : 7);
                    Bytes op;
                    if (bits == 64 || high)
                        op.push_back(0x40 | (bits == 64 ? 8 : 0) | (high ? (imm ? 1 : 5) : 0));
                    op.push_back(0x0f);
                    op.push_back(imm ? 0xba : opcode);
                    op.push_back(0xc0 | (src << 3) | (high ? 3 : 0));
                    if (imm) op.push_back(index);
                    probe(name + (imm ? "i" : "r"), i, op,
                          {.rax = alias ? 0x87ULL : value, .rdi = reg, .r11 = value, .r9 = reg});
                }
            }
        }
    }

    // The nominal dword is mapped. The signed bit-string offset is not.
    probe("negative", 0, {0x0f, 0xa3, 0x38}, {.rax = code, .rdi = ~0ULL}, code - 4);
    probe("positive", 0, {0x0f, 0xbb, 0x38}, {.rax = stack - 4, .rdi = 32}, stack);
    probe("memory", 0, {0x48, 0x0f, 0xba, 0x30, 63}, {.rax = stack}, stack);
    probe("locked", 0, {0xf0, 0x0f, 0xab, 0x38}, {.rax = stack, .rdi = 0}, stack);
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
