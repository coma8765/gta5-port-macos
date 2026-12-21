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
constexpr uint64_t table_size = 16 * 1024; // protect_data granularity
constexpr uint64_t code = 0x180000, table = code + table_size, stack = table + 2 * table_size;
constexpr uint64_t first = 0x100400000, second = first + 64 * 4096;
constexpr uint64_t writable = second + 64 * 4096, absent = writable + 64 * 4096;
using Word = std::array<uint8_t, 8>;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    auto install = [&](uint64_t pc, uint8_t value) {
        for (auto* cpu : {ref.get(), trial.get()})
            cpu->write(pc, std::array<uint8_t,9>{0xb8,value,0,0,0,0xcc,0x9c,0x59,0xcc});
    };
    constexpr uint64_t slot = table + table_size - 8;
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(table, table_size, 6);
        cpu->map(stack, 4096, 6);
        cpu->map(first, 4096, 5);
        cpu->map(second, 4096, 5);
        cpu->map(writable, table_size, 7);
        for (unsigned form = 0; form < 3; ++form) {
            const uint64_t pc = code + 16 * form;
            std::vector<uint8_t> bytes{0x48,0x39,0xce}; // CMP RSI, RCX
            if (!form) {
                bytes.insert(bytes.end(), {0xff,0x25}); // JMP [RIP+disp32]
                const auto disp = std::bit_cast<std::array<uint8_t,4>>(uint32_t(slot - pc - 9));
                bytes.insert(bytes.end(), disp.begin(), disp.end());
            } else if (form == 1) bytes.insert(bytes.end(), {0xff,0x27}); // JMP [RDI]
            else bytes.insert(bytes.end(), {0x43,0xff,0x64,0x88,0xfd}); // JMP [R8+4*R9-3]
            cpu->write(pc, bytes);
        }
    }
    install(first, 1);
    install(first + 32, 2);
    install(second, 3);
    install(writable, 4);
    unsigned frame = 0;
    auto probe = [&](unsigned form, uint64_t target, unsigned value, uint64_t address,
                     Reason expected = Reason::service, unsigned budget = 64, uint64_t stop = 0,
                     bool profile = false) {
        const auto pc = code + form * 16;
        const Registers regs{.rip=pc, .rsp=stack + 4096, .rax=UINT64_MAX, .rdi=address,
                             .rsi=0, .rcx=1, .r8=address - 17, .r9=5};
        if (address <= slot) {
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(address, std::bit_cast<Word>(target));
        }
        auto a = ref->create(regs), b = trial->create(regs);
        auto compare = [&](unsigned n, uint64_t checkpoint, Reason reason) {
            auto x = ref->run(a, n, std::chrono::steady_clock::now() + 3s, checkpoint);
            auto y = trial->run(b, n, std::chrono::steady_clock::now() + 3s, checkpoint);
            if (x.reason != reason || state(x) != state(y)) {
                std::fprintf(stderr, "form=%u frame=%u rip=%llx/%llx\n", form, frame, x.state.rip, y.state.rip);
                throw std::runtime_error("indirect jump exit mismatch");
            }
            return x;
        };
        if (profile) trial->profile_frame(frame++);
        auto result = compare(budget, stop, expected);
        if (profile) trial->profile_frame(frame++);
        if (expected == Reason::service) {
            if (result.trap_pc != target + 5 || result.state.rax != value || result.state.rsp != regs.rsp)
                throw std::runtime_error("wrong jump target");
            auto flags = compare(64, 0, Reason::service);
            if (!(flags.state.rcx & 1)) throw std::runtime_error("missing carry");
        } else if (expected == Reason::fault && address > slot && result.state.rip != pc + 3) {
            throw std::runtime_error("pointer fault after jump");
        }
    };
    for (unsigned form = 0; form < 3; ++form) {
        auto address = form ? table + 3 : slot;
        auto run = [&](uint64_t target, unsigned value) {
            probe(form, target, value, address, Reason::service, 64, 0, true);
        };
        // Fresh proofs, same-page changes, collision, and revalidation.
        run(first, 1);
        run(first + 32, 2);
        run(second, 3);
        run(first, 1);
        for (auto budget : {1u,2u,3u}) probe(form, second, 3, address, Reason::budget, budget);
        probe(form, first, 1, address, Reason::stopped, 64, first);
        probe(form, writable, 4, address, Reason::service, 64, 0, true);
        for (auto invalid : {uint64_t{0}, absent, table}) probe(form, invalid, 0, address, Reason::fault);
        if (form) {
            probe(form, first, 0, slot + 1, Reason::fault);
            probe(form, first, 0, slot + 8, Reason::fault);
        }
        run(first, 1);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(table, table_size, 4);
        run(second, 3);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(table, table_size, 6);
    }
    // Privileged text replacement must flush linked code and page hints.
    install(first, 5);
    probe(0, first, 5, slot, Reason::service, 64, 0, true);
    probe(0, first, 5, slot, Reason::service, 64, 0, true);
    // A warm immutable target proof cannot hide a pending replacement
    // of the pointer. The read must first publish exactly one GPU write.
    for (auto* cpu : {ref.get(), trial.get()}) {
        unsigned retired = 0;
        const std::array<GpuWriteRange,1> ranges{{{slot,8}}};
        auto thread = cpu->create({.rip=code, .rsp=stack + 4096});
        if (!cpu->defer_gpu_writes(ranges, [&] {
                ++retired;
                cpu->write(slot, std::bit_cast<Word>(second));
            })) throw std::runtime_error("defer jump pointer");
        auto result = cpu->run(thread, 64, std::chrono::steady_clock::now() + 3s);
        cpu->finish_gpu_writes();
        if (result.reason != Reason::service || result.trap_pc != second + 5 ||
            result.state.rax != 3 || retired != 1) throw std::runtime_error("jump pointer GPU publication");
    }
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
