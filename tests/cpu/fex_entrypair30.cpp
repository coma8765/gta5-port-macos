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
constexpr uint64_t base = 0x1bf000, loop = base + 4096, stack = base + 8192;
constexpr uint64_t alias = 64 * 4096; // identical page bit, different address
constexpr std::array<unsigned, 3> widths{1, 33, 34};
constexpr uint64_t block(unsigned width) { return base + 256 * (width == 1 ? 0 : width - 32); }

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
}

int main() {
    auto ref = unicorn(), jit = fexcore();
    enable_native_instruction_guard(*jit);
    for (auto* cpu : {ref.get(), jit.get()}) {
        cpu->map(base, 8192, 5);
        cpu->map(base + alias, 8192, 5);
        cpu->map(stack, 4096, 6);
        // The JMP terminates the exact requested width. Inspect RFLAGS
        // on the far side only after returning from the first service.
        for (auto width : widths) {
            std::vector<uint8_t> bytes;
            // 33 wraps EAX on the final ADD. In the unmasked 34 case
            // leave shared PF/AF live across the cut before SETP CL.
            for (unsigned i = 1; i < width; ++i) {
                if (width == 34 && i == 32) bytes.insert(bytes.end(), {0x48, 0x85, 0xc0});
                else if (width == 34 && i == 33) bytes.insert(bytes.end(), {0x0f, 0x9a, 0xc1});
                else bytes.insert(bytes.end(), {0x83, 0xc0, 1});
            }
            bytes.insert(bytes.end(), {0xeb, 1, 0x90, 0xcc, 0x9c, 0x5a, 0xcc});
            cpu->write(block(width), bytes);
        }
        // add eax,1 / sub ecx,1 / jnz loop / int3
        cpu->write(loop, std::array<uint8_t, 9>{0x83,0xc0,1, 0x83,0xe9,1, 0x75,0xf8, 0xcc});
    }

    auto probe = [&](uint64_t pc, unsigned budget, uint64_t stop, uint64_t service) {
        const Registers input{.rip=pc, .rsp=stack+4096, .rax=pc == loop ? 0ULL : 0xffffffe0ULL, .rcx=700};
        auto a = ref->create(input), b = jit->create(input);
        auto compare = [&](unsigned count, uint64_t target) {
            const auto limit = Clock::now() + 5s;
            auto x = ref->run(a, count, limit, target);
            auto y = jit->run(b, count, limit, target);
            check(state(x) == state(y), "entry state mismatch");
            return y;
        };
        if (service) {
            ref->set_service_stop(a, service);
            jit->set_service_stop(b, service);
        }
        auto first = compare(budget, stop);
        if (pc != loop) {
            if (service) {
                ref->set_service_stop(a, 0);
                jit->set_service_stop(b, 0);
            }
            if (first.reason != Reason::service)
                check(compare(64, 0).reason == Reason::service, "resume failed");
            check(compare(64, 0).reason == Reason::service, "RFLAGS observer failed");
        }
        return first;
    };

    // Cold and linked dispatches, with page bits zero and 63 both in play.
    jit->profile_frame(0);
    for (unsigned i = 0; i < 2; ++i) {
        auto result = probe(loop, 3073, i ? loop + alias : 0, i ? loop + alias + 3 : 0);
        check(result.reason == Reason::service && result.state.rax == 700, "loop completion");
        jit->profile_frame(i + 1);
    }
    for (auto width : widths) {
        const auto pc = block(width);
        const auto end = pc + 3 * width;
        check(probe(pc, 64, pc + alias, end + alias).trap_pc == end, "false page hit");
        for (unsigned cut = 0; cut <= width; ++cut) {
            const auto at = pc + 3 * cut;
            auto result = probe(pc, cut, 0, 0);
            check(result.reason == Reason::budget && result.state.rip == at, "budget cut");
            check(probe(pc, 64, at, at + alias).reason == Reason::stopped, "stop cut");
            check(probe(pc, 64, at + alias, at).reason == Reason::stopped, "service cut");
        }
    }
    jit->profile_frame(3);
    // The acquire load must continue observing the live cancellation byte
    // even with the checkpoint page filter active on every linked entry.
    for (auto* cpu : {ref.get(), jit.get()}) {
        const auto id = cpu->create({.rip=loop, .rcx=0xffffffff});
        cpu->set_service_stop(id, loop + alias);
        auto cancel = std::async(std::launch::async, [cpu] {
            std::this_thread::sleep_for(5ms);
            cpu->cancel();
        });
        auto result = cpu->run(id, 1ULL << 32, Clock::now() + 3s);
        cancel.get();
        const auto& r = result.state;
        check(result.reason == Reason::cancelled && result.detail == "cancelled" &&
              (r.rip == loop || r.rip == loop + 3 || r.rip == loop + 6) &&
              r.rax + r.rcx == 0xffffffffULL + (r.rip == loop + 3), "imprecise cancellation");
    }
}
