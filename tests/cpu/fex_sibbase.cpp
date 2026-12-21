#include "ps5/cpu.hpp"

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
constexpr uint64_t code = 0x180000, data = 0x220000, poison = 0x400000;
constexpr uint64_t absolute = 0xabcd123401020304, relative = 0x1234567808765432;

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
        for (auto page : {data, poison, poison + data}) cpu->map(page, 4096, 6);
        auto put = [&](uint64_t address, uint64_t value) {
            cpu->write(address, std::bit_cast<std::array<uint8_t, 8>>(value));
        };
        put(data, absolute);
        put(poison + data, ~absolute); // A wrong R13 base still succeeds but returns different data.
        put(poison + 16, relative);
    }

    unsigned frame = 0;
    uint64_t pc = code;
    for (bool shift : {false, true}) {
        for (unsigned form : {0, 1, 2, 3}) {
            const bool fault = form == 3;
            std::vector<uint8_t> bytes{0x49, 0xbd}; // MOV R13, poison
            auto append = [&](auto value) {
                auto raw = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
                bytes.insert(bytes.end(), raw.begin(), raw.end());
            };
            append(poison);
            const auto load = pc + bytes.size();
            if (shift) bytes.insert(bytes.end(), {0xc4, 0xc2, 0x69, 0xf7}); // SHLX EAX, m32, EDX
            else bytes.insert(bytes.end(), {0x49, 0x8b}); // MOV RAX, m64
            if (form == 2) {
                bytes.insert(bytes.end(), {0x44, 0x25, 16}); // mod=01, [R13+16]
            } else {
                bytes.push_back(0x04);
                bytes.push_back(form == 1 ? 0x8d : 0x25); // [4*RCX+disp32] or [disp32]
                append(uint32_t(fault ? 0 : form == 1 ? data - 8 : data));
            }
            const auto trap = pc + bytes.size();
            bytes.push_back(0xcc);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
            Registers regs{.rip=pc, .rsp=data + 1024, .rax=UINT64_MAX, .rdx=3, .rcx=2};
            const auto a = ref->create(regs), b = trial->create(regs);
            auto deadline = std::chrono::steady_clock::now() + 3s;
            auto x = ref->run(a, 64, deadline);
            if (!fault) trial->profile_frame(frame++);
            auto y = trial->run(b, 64, deadline);
            if (!fault) trial->profile_frame(frame++);
            if (state(x) != state(y)) {
                std::fprintf(stderr, "shift=%d form=%u\n", shift, form);
                throw std::runtime_error("SIB state mismatch");
            }
            if (fault) {
                if (x.reason != Reason::fault || x.fault_address != 0 || x.detail != "read_unmapped" ||
                    x.state.rip != load || x.state.rax != regs.rax)
                    throw std::runtime_error("absolute zero access must fault before commit");
            } else {
                const auto value = form == 2 ? relative : absolute;
                if (x.reason != Reason::service || x.trap_pc != trap ||
                    x.state.rax != (shift ? uint32_t(value) << 3 : value))
                    throw std::runtime_error("unexpected SIB result");
            }
            pc += 32;
        }
    }
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
