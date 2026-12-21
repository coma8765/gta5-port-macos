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
constexpr uint64_t code = 0x180000, stack = code + 8192;
constexpr uint64_t data = 0x100004000, extent = 16384, target = data + extent - 2;
struct Form {
    uint8_t opcode;
    bool writes;
};
constexpr Form forms[]{
    {0x89,true}, {0x8b,false}, {0x39,false}, {0x3b,false},
    {0x01,true}, {0x03,false}, {0x29,true}, {0x2b,false},
    {0x21,true}, {0x23,false}, {0x31,true}, {0x33,false},
};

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
        cpu->map(data, extent, 6);
        for (auto form : forms) {
            for (bool extended : {false, true}) {
                // Seed flags with CMP EAX,EDI. Use SI,[RDX] or R9W,[R8+R11*2-8].
                std::vector<uint8_t> bytes{0x39,0xf8,0x66};
                if (extended) bytes.insert(bytes.end(), {0x47,form.opcode,0x4c,0x58,0xf8});
                else bytes.insert(bytes.end(), {form.opcode,0x32});
                // Observe flags after a separate service boundary.
                bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
                cpu->write(code + form.opcode * 24 + extended * 12, bytes);
            }
        }
    }
    unsigned seq = 0;
    auto run = [&](Form form, uint16_t mem, uint16_t reg, bool extended, bool readonly) {
        const auto pc = code + form.opcode * 24 + extended * 12;
        const auto trap = pc + (extended ? 8 : 5);
        const bool denied = readonly && form.writes;
        Registers start{.rip=pc, .rsp=stack, .rax=mem, .rdi=reg, .r11=3,
                        .rsi=0x123456789abc0000ULL | reg, .rdx=target,
                        .r8=target + 2, .r9=0xfedcba9876540000ULL | reg};
        const std::array<uint8_t,4> initial{0xaa,0x55,uint8_t(mem),uint8_t(mem >> 8)};
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(target - 2, initial);
        auto a = ref->create(start), b = trial->create(start);
        auto compare = [&]() {
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            auto x = ref->run(a, 64, deadline), y = trial->run(b, 64, deadline);
            if (state(x) != state(y)) throw std::runtime_error("word exit mismatch");
            return x;
        };
        std::fprintf(stderr, "MOVWORD_CASE %u %02x %d\n", seq, unsigned(form.opcode), denied);
        trial->profile_frame(seq++);
        auto x = compare();
        trial->profile_frame(seq++);
        std::array<uint8_t,4> left{}, right{};
        ref->read(target - 2, left);
        trial->read(target - 2, right);
        if (left != right || (denied && left != initial)) throw std::runtime_error("word memory mismatch");
        if (denied) {
            if (x.reason != Reason::fault || x.detail != "write_protected" ||
                x.state.rip != pc + 2 || x.fault_address != target)
                throw std::runtime_error("same-value write escaped protection");
            return;
        }
        if (x.reason != Reason::service || x.state.rip != trap + 1)
            throw std::runtime_error("word service");
        auto flags = compare();
        if (flags.reason != Reason::service || flags.state.rip != trap + 4)
            throw std::runtime_error("word flags");
    };
    for (auto form : forms) {
        run(form, 0xffff, 1, false, false);
        run(form, 0x7fff, 1, true, false);
        run(form, 1, 0x8000, false, false);
        run(form, 0x8001, 0x8001, true, false);
    }
    for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 4);
    // Every store and RMW would leave zero unchanged. Reads must still succeed.
    for (auto form : forms) run(form, 0, 0, true, true);
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
