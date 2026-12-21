#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <future>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t code = 0x190000, loop = code + 128, chain = code + 512;
constexpr uint64_t loads = code + 192, pressure = code + 256, data = code + 4096;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    constexpr uint8_t spin[]{0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc};
    constexpr uint8_t memory[]{
        0x83,0xc2,1, 0x8b,0x37, 0x01,0xf2, 0x89,0x57,8, 0xcc,
    };
    // Six dirty destinations force a transition from register snapshots
    // to a full CFG guard. The SUB/ADC pair consumes the carry across a cut.
    constexpr uint8_t crowded[]{
        0x48,0x8d,0x46,1, 0x48,0x8d,0x56,2, 0x4c,0x8d,0x46,3,
        0x4c,0x8d,0x4e,4, 0x4c,0x8d,0x5e,5, 0x48,0x8d,0x6e,6,
        0x83,0xe8,2, 0x11,0xc2, 0xcc,
    };
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
        // Twelve linked blocks. Each reserves eight data instructions and
        // a direct branch, with a service in place of the final branch.
        for (unsigned i = 0; i < 12; ++i) {
            auto start = chain + 32*i;
            cpu->write(start, crowded);
            if (i != 11) cpu->write(start + 29, std::array<uint8_t,2>{0xeb,1});
        }
        cpu->write(loop, spin);
        cpu->write(loads, memory);
        cpu->write(pressure, crowded);
    }
    auto probe = [&](uint64_t pc, uint64_t budget, uint64_t stop = 0, uint64_t service = 0,
                     uint64_t address = data) {
        Registers input{.rip=pc, .rsp=data+4096, .rdi=address, .rdx=42, .rcx=700};
        auto prepare = [&](Engine& cpu) {
            cpu.write(data, std::array<uint8_t,16>{7});
            auto id = cpu.create(input);
            if (service) cpu.set_service_stop(id, service);
            return id;
        };
        auto a = prepare(*ref), b = prepare(*trial);
        auto compare = [&](uint64_t count, uint64_t checkpoint) {
            const auto limit = Clock::now() + 5s;
            const auto x = ref->run(a, count, limit, checkpoint), y = trial->run(b, count, limit, checkpoint);
            std::array<uint8_t,16> left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            check(state(x) == state(y) && left == right, "regcut state or memory mismatch");
            return y;
        };
        auto result = compare(budget, stop);
        if (pc == chain && result.reason != Reason::service) {
            ref->set_service_stop(a, 0);
            trial->set_service_stop(b, 0);
            auto completed = compare(256, 0);
            check(completed.reason == Reason::service && completed.trap_pc == chain+11*32+29 &&
                  completed.state.rdx == 2, "linked resume or carry");
        }
        return result;
    };

    trial->profile_frame(0);
    for (unsigned i : {1,2}) {
        // Backedges cross two poll boundaries, first with no checkpoints
        // and then with both checkpoints outside the loop.
        auto e = probe(loop, 3073, i == 1 ? 0 : loop-1, i == 1 ? 0 : loop+9);
        check(e.reason == Reason::service && e.state.rax == 700, "loop exit");
        trial->profile_frame(i);
    }

    // A cold translation exits for refill after the initial ADD, while
    // the checkpoint still has to fire before the store or the following INT3.
    const auto cold = probe(loads, 512, loads+7, loads+10);
    check(cold.reason == Reason::stopped && cold.state.rip == loads+7 &&
          cold.state.rdx == 50 && cold.state.rsi == 7, "refill before checkpoint");
    trial->profile_frame(3);
    const auto warm = probe(loads, 512, loads+7, loads+7);
    check(state(cold) == state(warm), "coincident checkpoints after refill");
    check(probe(loads, 512, loads+10, loads+7).state.rip == loads+7, "earliest checkpoint");
    check(probe(loads, 512, loads+10).state.rip == loads+10, "checkpoint after store");
    for (unsigned budget : {1, 2, 3, 4, 5, 512}) {
        auto read = probe(loads, budget, loads+7, loads+10, data+4096);
        auto write = probe(loads, budget, loads+10, loads+10, data+4092);
        check(read.reason == (budget > 1 ? Reason::fault : Reason::budget), "load fault refund");
        check(write.reason == (budget > 3 ? Reason::fault : Reason::budget), "store fault refund");
    }
    trial->profile_frame(4);

    // Reuse one translation with alternating full, truncated and checkpoint
    // cuts. Never allow the previous dispatch's shorter cut to survive.
    constexpr unsigned ends[]{4,8,12,16,20,24,27,29};
    for (unsigned i : {8,1,7,2,6,3,5,4}) {
        const auto at = pressure + ends[i-1];
        auto short_run = probe(pressure, i);
        check(short_run.reason == Reason::budget && short_run.state.rip == at, "cut index");
        auto stopped = probe(pressure, 512, at);
        auto serviced = probe(pressure, 512, 0, at);
        check(stopped.reason == Reason::stopped && serviced.reason == Reason::stopped &&
              stopped.state.rip == at && serviced.state.rip == at, "dynamic checkpoint");
        auto resumed = probe(pressure, 1025+i);
        check(resumed.reason == Reason::service && resumed.state.rdx == 2, "poll and carry");
    }
    trial->profile_frame(5);

    // Exhaust x24 exactly on either side of a linked entry. Compare both
    // the stop and the resumed state with Unicorn, including live carry.
    for (unsigned block : {0, 1, 5, 11}) {
        const auto base = chain + block*32;
        const auto count = block*9;
        for (unsigned i : {0, 1, 6, 7, 8}) {
            const auto at = base + (i ? ends[i-1] : 0);
            auto cut = probe(chain, count+i);
            check(cut.reason == Reason::budget && cut.state.rip == at, "linked budget");
            auto stopped = probe(chain, 512, at, at);
            check(stopped.reason == Reason::stopped && stopped.state.rip == at, "linked checkpoint");
            probe(chain, count+i, at, at);
            probe(chain, count+i+1, at, at);
        }
    }
    trial->profile_frame(6);

    // Scheduling varies. Validate a precise loop boundary on each engine.
    for (auto* cpu : {ref.get(), trial.get()}) {
        auto run = [&](const char* detail, auto duration) {
            auto id = cpu->create({.rip=loop, .rcx=0xffffffff});
            auto e = cpu->run(id, 1ULL << 32, Clock::now() + duration);
            const auto& r = e.state;
            check(e.reason == Reason::cancelled && e.detail == detail &&
                  (r.rip == loop || r.rip == loop+3 || r.rip == loop+6) &&
                  r.rax+r.rcx == 0xffffffffULL + (r.rip == loop+3), "imprecise interruption");
        };
        run("deadline", 5ms);
        auto cancel = std::async(std::launch::async, [cpu] {
            std::this_thread::sleep_for(5ms);
            cpu->cancel();
        });
        run("cancelled", 3s);
        cancel.get();
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
