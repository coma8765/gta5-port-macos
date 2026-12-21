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
constexpr uint64_t code = 0x180000, data = code + 4096;
using Buffer = std::array<uint8_t, 128>;
using Program = std::vector<std::vector<uint8_t>>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    enable_native_instruction_guard(*trial);
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    Buffer seed{};
    for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(i * 41 + 7);
    unsigned seq = 0;
    auto exercise = [&](uint64_t pc, const Program& program, uint64_t count) {
        std::vector<uint8_t> bytes;
        std::vector<unsigned> offsets;
        for (const auto& inst : program) {
            bytes.insert(bytes.end(), inst.begin(), inst.end());
            offsets.push_back(unsigned(bytes.size()));
        }
        // Observe exported flags after the cut, outside the profiled prefix.
        bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc});
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        const Registers regs{.rip=pc, .rsp=data+4096, .rax=0xdeadbeef7fffffff, .rdi=data,
                             .r11=0x1234, .rsi=0x76543210, .rdx=0x1011121314151617, .rcx=count,
                             .r8=0x11223344, .r9=0xabcdef, .rbp=0x321};
        for (unsigned i = 1; i <= offsets.size(); ++i) {
            const auto boundary = pc + offsets[i-1];
            for (unsigned mode = 0; mode < 3; ++mode) {
                auto a = ref->create(regs), b = trial->create(regs);
                ref->write(data, seed);
                trial->write(data, seed);
                if (mode == 2) {
                    ref->set_service_stop(a, boundary);
                    trial->set_service_stop(b, boundary);
                }
                auto compare = [&](unsigned budget, uint64_t stop, Reason expected, uint64_t rip) {
                    const auto until = std::chrono::steady_clock::now() + 3s;
                    auto x = ref->run(a, budget, until, stop), y = trial->run(b, budget, until, stop);
                    Buffer left{}, right{};
                    ref->read(data, left);
                    trial->read(data, right);
                    if (state(x) != state(y) || x.reason != expected || y.state.rip != rip || left != right) {
                        std::fprintf(stderr, "pc=%llx cut=%u mode=%u rip=%llx/%llx flags=%llx/%llx\n",
                                     pc, i, mode, x.state.rip, y.state.rip, x.state.rcx, y.state.rcx);
                        throw std::runtime_error("guard state mismatch");
                    }
                };
                std::fprintf(stderr, "GUARD_CASE %u %u\n", seq, i);
                trial->profile_frame(seq++);
                compare(mode ? 512 : i, mode == 1 ? boundary : 0, mode ? Reason::stopped : Reason::budget, boundary);
                trial->profile_frame(seq++);
                if (mode == 2) {
                    ref->set_service_stop(a, 0);
                    trial->set_service_stop(b, 0);
                }
                compare(512, 0, Reason::service, pc + bytes.size() - 3);
                compare(512, 0, Reason::service, pc + bytes.size());
            }
        }
    };
    // Parallel copies, repeated sources, and an oversized dirty set.
    exercise(code, {{0x49,0x89,0xc0}, {0x48,0x89,0xd0}, {0x4c,0x89,0xc2}, {0x4d,0x89,0xc1},
                    {0x4d,0x89,0xc3}, {0x48,0x89,0xd6}, {0x4c,0x89,0x47,64}}, 1);
    // Observe carry polarity, deferred NZCV, raw AF/PF and a zero masked shift.
    exercise(code+64, {{0x83,0xc0,1}, {0x48,0x89,0xc2}, {0x0f,0x40,0xf0}, {0x90}}, 1);
    exercise(code+128, {{0x83,0xe8,1}, {0xd3,0xe0}, {0x0f,0x4c,0xf0}, {0x90}}, 2);
    exercise(code+192, {{0x83,0xc0,1}, {0xd3,0xe0}, {0x0f,0x40,0xf0}, {0x90}}, 32);
    // Dirty low and high halves, including VEX.128 upper-lane zeroing.
    exercise(code+256, {{0xc5,0xfe,0x6f,0x07}, {0xc5,0xfd,0xfd,0xc0},
                        {0xc5,0xfe,0x7f,0x47,64}, {0xc5,0xf9,0xfd,0xc0},
                        {0xc5,0xfe,0x7f,0x47,96}}, 0);

    // Four distinct dirty GPRs compete with the run pointer when x24
    // holds the budget. Keep the original inputs live for later LEAs.
    exercise(code+384, {{0x48,0x8d,0x46,1}, {0x48,0x8d,0x56,2},
                        {0x4c,0x8d,0x46,3}, {0x4c,0x8d,0x4e,4},
                        {0x49,0x8d,0x0c,0x00}, {0x4d,0x8d,0x1c,0x11}}, 1);

    // TEST preserves a high result bit and bit 4. The two LEAs leave
    // exactly three guard inputs with shared PF/AF. SETP observes parity
    // on either side of a cut and PUSHF observes AF after the resume.
    exercise(code+448, {{0x48,0x85,0xc0}, {0x48,0x8d,0x56,2}, {0x4c,0x8d,0x46,3},
                        {0x0f,0x9a,0xc0}, {0x90}}, 1);
    // Switch from a shared logical result to distinct arithmetic flags.
    exercise(code+512, {{0x48,0x31,0xd0}, {0x48,0x89,0xc6}, {0x83,0xc0,1},
                        {0x0f,0x9a,0xc0}, {0x90}}, 1);

    constexpr uint8_t fault[]{0x83,0xc0,1,0x48,0x89,0xc2,0x8b,0x37,0xcc};
    constexpr auto entry = code + 320;
    auto fail = [&](Engine& cpu) {
        cpu.write(entry, fault);
        auto id = cpu.create({.rip=entry, .rax=41, .rdi=data+4096});
        return cpu.run(id, 512, std::chrono::steady_clock::now() + 3s);
    };
    auto x = fail(*ref), y = fail(*trial);
    if (state(x) != state(y) || y.reason != Reason::fault || y.state.rip != entry+6 ||
        y.state.rdx != 42 || y.fault_address != data+4096) throw std::runtime_error("fault prefix");
    trial->cancel();
    if (trial->run(trial->create({.rip=code}), 512, std::chrono::steady_clock::now()+3s).reason != Reason::cancelled)
        throw std::runtime_error("guard cancellation");
    return 0;
} catch (const std::exception& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
