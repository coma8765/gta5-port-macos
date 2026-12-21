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
constexpr uint64_t code = 0x190000, body = code + 32, loop = code + 128;
constexpr uint64_t loads = code + 192, data = code + 4096;
constexpr uint64_t seed = code + 256, chain = seed + 8;
constexpr unsigned links = 8;
constexpr uint64_t finish = chain + 3 * links;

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
    constexpr uint8_t head[]{0x4d,0x39,0xc8, 0xeb,27}; // cmp r8,r9 / jmp body
    constexpr uint8_t tail[]{
        0x0f,0x42,0xc2, 0x0f,0x40,0xf2, 0x0f,0x4a,0xea, // cmovb, cmovo, cmovp
        0x90, 0xcc, 0x9c,0x59,0xcc, // observe full RFLAGS after profiled service
    };
    constexpr uint8_t spin[]{0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc};
    constexpr uint8_t memory[]{
        0x83,0xc2,1, 0x8b,0x37, 0x01,0xf2, 0x89,0x57,8, 0xcc,
    };
    // Seed CF and clear ZF with cmp r8,r9, then enter eight single-JB
    // blocks. A damaged carry lands on a distinct early service trap.
    constexpr uint64_t alias = 64 * 4096;
    constexpr uint8_t enter[]{0x4d,0x39,0xc8, 0xeb,3};
    constexpr uint8_t link[]{0x72,1,0xcc};
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(code + alias, 4096, 5);
        cpu->map(data, 4096, 6);
        cpu->write(code, head);
        cpu->write(body, tail);
        cpu->write(loop, spin);
        cpu->write(loads, memory);
        cpu->write(seed, enter);
        for (unsigned i = 0; i < links; ++i) cpu->write(chain + 3*i, link);
        cpu->write(finish, std::array<uint8_t,1>{0xcc});
    }
    auto probe = [&](uint64_t pc, uint64_t budget, uint64_t stop = 0, uint64_t service = 0,
                     uint64_t lhs = 0, uint64_t address = data) {
        Registers input{.rip=pc, .rsp=data+4096, .rdi=address, .rdx=42, .rcx=700, .r8=lhs, .r9=1};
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
            check(state(x) == state(y) && left == right, "entry state or memory mismatch");
            return y;
        };
        auto result = compare(budget, stop);
        if (pc == code) {
            if (service) {
                ref->set_service_stop(a, 0);
                trial->set_service_stop(b, 0);
            }
            auto done = result;
            if (done.reason != Reason::service) done = compare(64, 0);
            check(done.reason == Reason::service && done.trap_pc == body+10, "resume failed");
            check(compare(64, 0).trap_pc == body+13, "flags observer failed");
        }
        if (pc == seed) {
            if (service) {
                ref->set_service_stop(a, 0);
                trial->set_service_stop(b, 0);
            }
            const auto done = result.reason == Reason::service ? result : compare(64, 0);
            check(done.reason == Reason::service && done.trap_pc == finish, "single-entry resumption");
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

    constexpr uint64_t cuts[]{code, code+3, body, body+3, body+6, body+9, body+10};
    for (unsigned i = 0; i < std::size(cuts); ++i) {
        auto pc = cuts[i];
        check(probe(code, i).reason == Reason::budget, "short budget");
        check(probe(code, 512, pc, 0, 1ULL<<63).reason == Reason::stopped, "stop");
        check(probe(code, 512, 0, pc, 1).reason == Reason::stopped, "service stop");
        check(probe(code, 1025+i, 0, 0, 2).reason == Reason::service, "poll cut");
    }
    probe(code, 3, body+6, body+9);
    probe(code, 4, body+9, body+3);
    probe(code, 4, body+3, body+6);
    probe(code, 4, body+6, body+6);
    probe(code, 512, body+1, body+7);
    probe(code, 512, code-1, body+11);
    probe(code, 512, ~0ULL, body+11);
    trial->profile_frame(3);
    check(probe(loads, 512).reason == Reason::service, "cold refill");
    check(probe(loads, 512, loads+7).reason == Reason::stopped, "store checkpoint");
    check(probe(loads, 2, 0, 0, 0, data+4096).reason == Reason::fault, "load fault refund");
    check(probe(loads, 4, 0, 0, 0, data+4092).reason == Reason::fault, "store fault refund");
    trial->profile_frame(4);

    // Check both cold and linked execution before collecting cuts.
    for (unsigned frame : {5, 6}) {
        check(probe(seed, 64).reason == Reason::service, "single-entry completion");
        trial->profile_frame(frame);
    }
    for (unsigned i = 0; i <= links; ++i) {
        const auto pc = chain + 3*i;
        const auto cut = probe(seed, 2+i);
        check(cut.reason == Reason::budget && cut.state.rip == pc, "single-entry budget");
        const auto stop = probe(seed, 64, pc);
        check(stop.reason == Reason::stopped && stop.state.rip == pc, "single-entry stop");
        const auto service = probe(seed, 64, 0, pc);
        check(service.reason == Reason::stopped && service.state.rip == pc, "single-entry service");
        if (i < links) {
            // Neither the displacement nor the skipped fallthrough is executed.
            check(probe(seed, 64, pc+1, pc+2).reason == Reason::service, "single-entry interior");
            check(probe(seed, 64, pc+alias, pc+alias+1).reason == Reason::service, "single-entry collision");
            probe(seed, 2+i, pc, finish);
            probe(seed, 64, finish, pc);
        }
    }
    trial->profile_frame(7);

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
