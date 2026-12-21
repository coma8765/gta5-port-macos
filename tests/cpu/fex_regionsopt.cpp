#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x190000, graph = code + 1024, tail = graph + 9;
constexpr uint64_t caller = code + 4096, loop = caller + 128;
auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address,
                    r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
}

int main() {
    auto ref = unicorn(), trial = fexcore();
    std::vector<uint8_t> straight;
    for (unsigned i = 0; i < 160; ++i) straight.insert(straight.end(), {0x83,0xc0,1});
    straight.push_back(0xcc);
    constexpr uint8_t diamond[]{
        0x83,0xf9,0, 0x74,4,           // cmp ecx,0 / je tail
        0x83,0xc0,5, 0xcc,             // fallthrough
        0x0f,0x44,0xc2, 0x83,0xc0,7,  // tail consumes incoming ZF
        0xcc,
    };
    std::vector<uint8_t> jump{0x83,0xf9,1, 0xe9}; // cmp ecx,1 / jmp tail
    const uint32_t displacement = static_cast<uint32_t>(tail - (caller + 8));
    for (unsigned i = 0; i < 4; ++i) jump.push_back(displacement >> (8 * i));
    constexpr uint64_t sample = graph + 128;
    constexpr uint8_t chain[]{
        0x83,0xf9,0, 0x74,4,       // JE sample + 9
        0x83,0xc0,5, 0xcc,         // cold fallthrough
        0x83,0xc0,1, 0xeb,1, 0xcc, // JMP sample + 15
        0x83,0xc0,2, 0xcc,
    };
    constexpr uint64_t join = graph + 256;
    constexpr uint8_t cycle[]{
        0x83,0xf9,2, 0x74,6,        // cold JE to B
        0x83,0xc0,1, 0xeb,1, 0xcc,  // A: add / JMP to B
        0x83,0xe9,1, 0x75,0xf5, 0xcc, // B: sub / JNE back to A
    };
    constexpr uint8_t spin[]{0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc};
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 8192, 5);
        cpu->write(code, straight);
        cpu->write(graph, diamond);
        cpu->write(caller, jump);
        cpu->write(loop, spin);
        cpu->write(sample, chain);
        cpu->write(join, cycle);
    }

    auto compare = [&](uint64_t pc, uint64_t count, Reason expected, uint64_t stop = 0,
                       uint64_t service = 0, uint64_t ecx = 0, bool expired = false) {
        auto run = [&](Engine& cpu) {
            const auto id = cpu.create({.rip=pc, .rdx=40, .rcx=ecx});
            if (service) cpu.set_service_stop(id, service);
            return cpu.run(id, count, Clock::now() + (expired ? -1s : 5s), stop);
        };
        auto a = run(*ref), b = run(*trial);
        check(a.reason == expected && state(a) == state(b), "region exit or state mismatch");
        return b.state.rax;
    };

    trial->profile_frame(0);
    check(compare(code, 512, Reason::service) == 160, "long region");
    trial->profile_frame(1);
    check(compare(graph, 512, Reason::service) == 47, "conditional target");
    trial->profile_frame(2);
    // The external jump must use the secondary entry prologue, including
    // when its caller supplies a different flags state from the first run.
    check(compare(caller, 512, Reason::service) == 7, "external edge");
    trial->profile_frame(3);
    check(compare(caller, 512, Reason::service, 0, 0, 1) == 47, "warm external edge");
    trial->profile_frame(4);
    check(compare(tail, 512, Reason::service) == 7, "direct secondary entry");
    trial->profile_frame(5);

    for (unsigned cut : {1, 63, 64, 65, 95, 127, 128, 129, 159, 160}) {
        const auto at = code + 3 * cut;
        check(compare(code, cut, Reason::budget) == cut, "budget cut");
        check(compare(code, 512, Reason::stopped, at) == cut, "stop cut");
        check(compare(code, 512, Reason::stopped, 0, at) == cut, "service cut");
        check(compare(code, 1025 + cut, Reason::service) == 160, "deadline poll cut");
    }
    for (auto at : {tail, tail + 3}) {
        compare(caller, 512, Reason::stopped, at);
        compare(caller, 512, Reason::stopped, 0, at);
    }
    // Cut the preferred edge itself, including the successor's first op.
    for (auto at : {tail, tail + 3}) {
        compare(graph, 512, Reason::stopped, at);
        compare(graph, 512, Reason::stopped, 0, at);
    }
    for (unsigned cut : {1, 2, 3, 4}) compare(graph, cut, Reason::budget);
    compare(caller, 2, Reason::budget);
    compare(caller, 3, Reason::budget);
    compare(caller, 512, Reason::service, tail + 1);
    compare(graph, 512, Reason::service, 0, 0, 1);
    check(compare(loop, 5000, Reason::service, 0, 0, 1500) == 1500, "backedge");
    compare(loop, 2049, Reason::budget, 0, 0, 1500);
    compare(caller, 512, Reason::cancelled, 0, 0, 0, true);

    for (auto* cpu : {ref.get(), trial.get()})
        cpu->write(tail + 5, std::array<uint8_t,1>{11});
    trial->profile_frame(6);
    check(compare(caller, 512, Reason::service) == 11, "stale linked target");
    trial->profile_frame(7);
    check(compare(graph, 512, Reason::service) == 51, "stale internal target");

    // Retarget the branch after compilation. A stale edge hint must never
    // redirect execution, even though both PCs still lie in valid text.
    for (auto* cpu : {ref.get(), trial.get()})
        cpu->write(graph + 4, std::array<uint8_t,1>{0});
    check(compare(graph, 512, Reason::service) == 5, "stale hot branch");
    check(compare(tail, 512, Reason::service) == 11, "normal tail after rewrite");

    // Distinct PCs isolate exact native edge counts from budget/stop checks.
    for (unsigned i = 0; i < 40; ++i) {
        bool cold = i < 4;
        check(compare(sample, 512, Reason::service, 0, 0, cold) == (cold ? 5 : 3), "chain");
    }

    // Only the selected predecessor may enter a private successor locally.
    check(compare(join, 512, Reason::service, 0, 0, 3) == 3, "trace backedge");
    check(compare(join, 512, Reason::service, 0, 0, 2) == 1, "cold join");
    check(compare(join + 5, 512, Reason::service, 0, 0, 2) == 2, "normal A");
    check(compare(join + 11, 512, Reason::service, 0, 0, 2) == 1, "normal B");

    // A live deadline is time dependent. Check the exit and instruction
    // boundary separately on each engine instead of comparing elapsed work.
    for (auto* cpu : {ref.get(), trial.get()}) {
        auto check_cut = [](const Exit& e, const char* detail) {
            const auto& r = e.state;
            check(e.reason == Reason::cancelled && e.detail == detail &&
                  (r.rip == loop || r.rip == loop + 3 || r.rip == loop + 6) &&
                  r.rax + r.rcx == 0xffffffffULL + (r.rip == loop + 3), "imprecise loop exit");
        };
        auto id = cpu->create({.rip=loop, .rcx=0xffffffff});
        check_cut(cpu->run(id, 1ULL << 32, Clock::now() + 10ms), "deadline");
        id = cpu->create({.rip=loop, .rcx=0xffffffff});
        auto cancel = std::async(std::launch::async, [cpu] {
            std::this_thread::sleep_for(5ms);
            cpu->cancel();
        });
        check_cut(cpu->run(id, 1ULL << 32, Clock::now() + 3s), "cancelled");
        cancel.get();
    }
    compare(caller, 512, Reason::cancelled);
}
