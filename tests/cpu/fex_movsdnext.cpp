#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, boundary = code + 8192;
constexpr uint64_t data = 0x100004000, readonly = data + 16384, end = readonly + 16384;
using Vector = std::array<uint64_t, 4>;
using State = std::array<Vector, 4>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

enum Kind { load, store, merge, quad, gpr };
struct Form {
    const char* name;
    uint8_t ctrl, op, width;
    Kind kind;
};
constexpr Form forms[]{
    {"sd10",0xfb,0x10,8,load}, {"ss10",0xfa,0x10,4,load},
    {"sd11",0xfb,0x11,8,store}, {"ss11",0xfa,0x11,4,store},
    {"d6e",0xf9,0x6e,4,load}, {"d7e",0xf9,0x7e,4,store},
    {"q6e",0xf9,0x6e,8,load}, {"q7e",0xf9,0x7e,8,store},
    {"qf3",0xfa,0x7e,8,load}, {"qd6",0xf9,0xd6,8,store},
    {"ss10r",0xf2,0x10,4,merge}, {"sd10r",0xf3,0x10,8,merge},
    {"ss11r",0xf2,0x11,4,merge}, {"sd11r",0xf3,0x11,8,merge},
    {"qf3r",0xfa,0x7e,8,quad}, {"qd6r",0xf9,0xd6,8,quad},
    {"qgpr",0xf9,0x7e,8,gpr},
};
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, boundary - code, 5);
        cpu->map(data, end - data, 6);
        cpu->map(boundary, 4096, 5);
        cpu->protect_data(readonly, 16384, 4);
    }
    unsigned seq = 0;
    auto probe = [&](Form f, std::string_view variant, unsigned first = 0) {
        const bool mem = f.kind == load || f.kind == store;
        const bool sib = variant == "sib", denied = variant == "denied";
        const bool missing = variant == "missing", alias = variant == "alias";
        const bool w = f.ctrl == 0xf9 && f.width == 8;
        const bool high = variant == "high";
        const uint8_t prefix = high ? 0x7e : 0xfe;
        const auto ptr = denied ? readonly + 1 : missing ? end :
                         variant == "edge" ? data + 4096 - f.width : data + 257;
        State input{{{0xff812345deadbeef,11,12,13}, {21,22,23,24},
                     {0x0123456789abcdef,31,32,33}, {0x1fbf}}};
        constexpr uint64_t word = 0x87654321fedcba98;
        std::array<uint8_t,16> pattern{};
        pattern.fill(0xa5);
        const auto raw = std::bit_cast<std::array<uint8_t,8>>(word);
        std::copy(raw.begin(),raw.end(),pattern.begin()+4);
        std::vector<uint8_t> bytes{
            0x0f,0xae,0x57,96, 0xc5,prefix,0x6f,0x07,
            0xc5,prefix,0x6f,0x4f,32, 0xc5,prefix,0x6f,0x57,64,
        };
        const auto entry = bytes.size();
        bytes.insert(bytes.end(), {0x83,0xc0,1}); // ADD sets CF/PF/AF/ZF
        const auto move = bytes.size();
        // Register moves use xmm0 and xmm2, or xmm8 and xmm10 with C4.
        // The reversed encodings still put the result into xmm0 or xmm8.
        const bool reverse = f.op == 0x11 || f.op == 0xd6;
        if (high || w) {
            const uint8_t map = high ? 0x41 : 0xe1;
            bytes.insert(bytes.end(), {0xc4,map,uint8_t(w ? f.ctrl : f.ctrl & (f.kind == merge ? 0x3f : 0x7f))});
        } else bytes.insert(bytes.end(), {0xc5,f.ctrl});
        bytes.push_back(f.op);
        if (mem) {
            if (sib) bytes.insert(bytes.end(), {0x44,0x56,0xf8}); // [rsi+rdx*2-8]
            else if (first) bytes.insert(bytes.end(), {0x86,0,0,0,0});
            else bytes.push_back(0x06);
        } else {
            bytes.push_back(f.kind == gpr ? 0xc1 : alias ? 0xc0 : reverse ? 0xd0 : 0xc2);
        }
        const auto trap = bytes.size();
        bytes.insert(bytes.end(), {
            0xcc,0x9f, 0xc5,prefix,0x7f,0x07, 0xc5,prefix,0x7f,0x4f,32,
            0xc5,prefix,0x7f,0x57,64, 0x0f,0xae,0x5f,96,0xcc,
        });
        const auto pc = first ? boundary - first - move : code + 64 * (seq / 2);
        if (bytes.size() > 64 || (!first && pc + bytes.size() >= boundary - 64))
            throw std::runtime_error("code bounds");
        for (auto* cpu : {ref.get(), trial.get()}) {
            if (first) {
                cpu->write(pc, std::span(bytes).first(boundary - pc));
                cpu->write(boundary, std::span(bytes).subspan(boundary - pc));
            } else cpu->write(pc, bytes);
            cpu->write(data, std::bit_cast<Bytes>(input));
            if (mem && !missing && !denied) cpu->write(ptr - 4, pattern);
        }
        const Registers regs{.rip=pc, .rax=0xffffffff, .rdi=data, .rsi=ptr, .rdx=4,
                             .rcx=~0ULL, .r8=ptr, .r9=~0ULL};
        auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned budget) {
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, budget, deadline), y = trial->run(b, budget, deadline);
            if (state(x) != state(y)) throw std::runtime_error(f.name);
            return x;
        };
        auto setup = compare(4);
        if (setup.reason != Reason::budget || setup.state.rip != pc + entry)
            throw std::runtime_error("move setup");
        std::fprintf(stderr,"MOVE_CASE %u %s %s %u\n",seq,f.name,variant.data(),first);
        trial->profile_frame(seq++);
        auto result = compare(64);
        trial->profile_frame(seq++);
        if (missing || denied) {
            if (result.reason != Reason::fault || result.state.rip != pc + move ||
                result.fault_address != ptr || result.state.rax ||
                (denied && result.detail != "write_protected")) throw std::runtime_error("move fault");
            if (denied) {
                for (auto* cpu : {ref.get(), trial.get()}) {
                    std::array<uint8_t, 16> guard{};
                    cpu->read(readonly, guard);
                    if (guard != decltype(guard){}) throw std::runtime_error("protected store changed memory");
                }
            }
            return;
        }
        if (result.reason != Reason::service || result.trap_pc != pc + trap ||
            result.state.rip != pc + trap + 1) throw std::runtime_error("move service");
        auto saved = compare(64);
        if (saved.reason != Reason::service || saved.state.rax != 0x5700)
            throw std::runtime_error("move flags");
        auto expected = input;
        if (f.kind == load) {
            expected[0][0] = f.width == 4 ? uint32_t(word) : word;
            expected[0][1] = 0;
            expected[0][2] = expected[0][3] = 0;
        } else if (f.kind == store) {
            auto src = std::bit_cast<std::array<uint8_t,8>>(input[0][0]);
            std::copy_n(src.begin(), f.width, pattern.begin()+4);
        } else if (f.kind == gpr) {
            if ((high ? saved.state.r9 : saved.state.rcx) != input[0][0])
                throw std::runtime_error("VMOVQ GPR width");
        } else {
            const auto low = input[alias ? 0 : 2][0];
            // The encoded merge source is xmm1 (or xmm9), even for aliases.
            expected[0][0] = f.width == 8 ? low : (input[1][0] & ~0xffffffffULL) | uint32_t(low);
            expected[0][1] = f.kind == quad ? 0 : input[1][1];
            expected[0][2] = expected[0][3] = 0;
        }
        for (auto* cpu : {ref.get(), trial.get()}) {
            Bytes observed{};
            cpu->read(data, observed);
            if (observed != std::bit_cast<Bytes>(expected)) throw std::runtime_error(f.name);
            if (mem) {
                auto actual = pattern;
                cpu->read(ptr - 4, actual);
                if (actual != pattern) throw std::runtime_error("move width or neighboring memory");
            }
        }
    };
    for (auto form : forms) {
        probe(form,"normal");
        if (form.kind == load || form.kind == store) {
            probe(form,"sib");
            probe(form,"edge");
            probe(form,"missing");
            if (form.kind == store) probe(form,"denied");
            if (form.op == 0x10 || form.op == 0x11 || form.op == 0x6e)
                for (unsigned first = 1; first < (form.ctrl == 0xf9 && form.width == 8 ? 9u : 8u); ++first)
                    probe(form,"split",first);
        } else {
            probe(form,"high");
            if (form.kind != gpr) probe(form,"alias");
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
