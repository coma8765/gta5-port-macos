#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192, data = 0x200000, end = data + 16384;
constexpr uint64_t seed = 0xdeadbeef12345678;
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
        cpu->map(data, end - data, 6);
    }
    unsigned frame = 0;
    uint64_t pc = code;
    auto probe = [&](std::string name, const char* kind, const Bytes& op, Registers input,
                     bool fault = false) {
        std::fprintf(stderr, "SCAN_CASE %u %s %s\n", frame, name.c_str(), kind);
        Bytes program{0x83,0xc2,1}; // ADD EDX,1 seeds OF/SF/AF/PF and detects prefix replay.
        program.insert(program.end(), op.begin(), op.end());
        const auto trap = pc + program.size();
        program.insert(program.end(), {0xcc,0x9c,0x59,0xcc}); // PUSHFQ/POP RCX outside profile
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, program);
        input.rip = pc;
        input.rsp = stack;
        input.rdx = 0x7fffffff;
        const auto a = ref->create(input), b = trial->create(input);
        auto compare = [&](Reason reason, uint64_t rip) {
            const auto limit = std::chrono::steady_clock::now() + 3s;
            const auto x = ref->run(a, 64, limit), y = trial->run(b, 64, limit);
            if (x.reason != reason || x.state.rip != rip || x.state.rdx != 0x80000000 ||
                state(x) != state(y)) throw std::runtime_error(name + " " + kind + " differential");
        };
        trial->profile_frame(frame++);
        if (fault) compare(Reason::fault, pc + 3);
        else compare(Reason::service, trap + 1);
        trial->profile_frame(frame++);
        if (!fault) compare(Reason::service, trap + 4);
        pc += 32;
    };

    // RAX and RAX+RAX point outside all mappings. No NOP may dereference them.
    const Bytes padding[]{
        {0x0f,0x1f,0x00},
        {0x0f,0x1f,0x40,0},
        {0x0f,0x1f,0x44,0,0},
        {0x66,0x0f,0x1f,0x44,0,0},
        {0x0f,0x1f,0x80,0,0,0,0},
        {0x0f,0x1f,0x84,0,0,0,0,0},
        {0x66,0x0f,0x1f,0x84,0,0,0,0,0},
        {0x66,0x2e,0x0f,0x1f,0x84,0,0,0,0,0},
    };
    for (const auto& op : padding)
        probe("NOP" + std::to_string(op.size()), "padding", op, {.rax=0x100000000});

    for (uint8_t op : {0xbc, 0xbd}) {
        for (unsigned width : {4, 8}) {
            const auto name = std::string(op == 0xbc ? "BSF" : "BSR") + std::to_string(width * 8);
            const auto sign = 1ULL << (8 * width - 1);
            const uint64_t zero = width == 4 ? 0xfeedface00000000 : 0;
            auto scan = [&](uint8_t rm, bool high = false) {
                Bytes bytes;
                if (width == 8 || high) bytes.push_back(0x40 | (high ? 5 : 0) | (width == 8 ? 8 : 0));
                bytes.insert(bytes.end(), {0x0f, op, rm});
                return bytes;
            };
            probe(name+"r", "zero", scan(0xc1), {.rax=seed, .rcx=zero});
            probe(name+"r", "one", scan(0xc1), {.rax=seed, .rcx=1});
            probe(name+"r", "alias", scan(0xc0), {.rax=sign | 0x110});
            probe(name+"r", "extended", scan(0xc8, true), {.r8=sign, .r9=seed});

            auto memory = [&](const char* kind, Bytes bytes, uint64_t address, uint64_t value) {
                const bool fault = address + width > end;
                const auto raw = std::bit_cast<std::array<uint8_t, 8>>(value);
                if (!fault) {
                    for (auto* cpu : {ref.get(), trial.get()})
                        cpu->write(address, std::span(raw).first(width));
                }
                probe(name+"m", kind, bytes, {.rax=seed, .rdi=address, .rsi=4}, fault);
            };
            memory("zero", scan(7), data + 1, 0);
            auto sib = scan(0x44);
            sib.insert(sib.end(), {0x77,0xf8}); // [rdi+rsi*2-8]
            memory("sib", sib, data + 63, sign | 0x110);
            auto relative = scan(5);
            const uint32_t disp = end - width - (pc + 3 + relative.size() + 4);
            for (unsigned i = 0; i < 4; ++i) relative.push_back(disp >> (8 * i));
            memory("rip", relative, end - width, sign);
            memory("split", scan(7), data + 4095, 0x1200);
            memory("fault", scan(7), end - 1, 0);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, end - data, 4);
            memory("readonly", scan(7), data + 3, 0x1010);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, end - data, 6);
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
