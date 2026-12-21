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
constexpr uint64_t data = 0x100004000, extent = 16384, end = data + extent;
struct Form {
    const char* name;
    unsigned width;
    bool store;
    std::vector<uint8_t> op;
};
// All memory operands use [rdi]. The immediate is negative as a dword.
const Form forms[]{
    {"8b-16",2,false,{0x66,0x8b,7}}, {"8b-32",4,false,{0x8b,7}}, {"8b-64",8,false,{0x48,0x8b,7}},
    {"89-16",2,true,{0x66,0x89,7}}, {"89-32",4,true,{0x89,7}}, {"89-64",8,true,{0x48,0x89,7}},
    {"c7-32",4,true,{0xc7,7,1,2,3,0x80}}, {"c7-64",8,true,{0x48,0xc7,7,1,2,3,0x80}},
    {"63-64",4,false,{0x48,0x63,7}},
    {"b7-32",2,false,{0x0f,0xb7,7}}, {"b7-64",2,false,{0x48,0x0f,0xb7,7}},
    {"bf-32",2,false,{0x0f,0xbf,7}}, {"bf-64",2,false,{0x48,0x0f,0xbf,7}},
};

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(stack - 4096, 4096, 6);
        cpu->map(data, extent, 6);
        uint64_t pc = code;
        for (const auto& f : forms) {
            std::vector<uint8_t> bytes{0x39,0xd0}; // cmp eax,edx seeds flags
            bytes.insert(bytes.end(), f.op.begin(), f.op.end());
            bytes.insert(bytes.end(), {0xcc,0x9c,0x59,0xcc}); // separate PUSHFQ observer
            cpu->write(pc, bytes);
            pc += 16;
        }
    }

    unsigned seq = 0;
    uint64_t pc = code;
    for (const auto& f : forms) {
        auto run = [&](uint64_t address, const char* kind, bool fault = false, bool gpu = false) {
            const uint64_t trap = pc + 2 + f.op.size();
            const Registers initial{.rip=pc, .rsp=stack, .rax=0x1122334455667788ULL, .rdi=address, .rdx=0x12345678};
            const uint64_t begin = address + 9 <= end ? address - 1 : end - 10;
            std::array<uint8_t,10> bytes{0xaa,1,0x82,3,0x84,5,6,7,8,0xbb};
            if (address & 2) bytes[2] = bytes[4] = 0x7f;
            unsigned retired = 0;
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(begin, bytes);
                if (gpu) {
                    const std::array<GpuWriteRange,1> pending{{{address, f.width}}};
                    check(cpu->defer_gpu_writes(pending, [cpu,address,&retired] {
                        ++retired;
                        cpu->write(address, std::array<uint8_t,2>{0x33,0x99});
                    }), "GPU range rejected");
                }
            }
            const auto a = ref->create(initial), b = trial->create(initial);
            auto compare = [&] {
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a, 64, deadline), y = trial->run(b, 64, deadline);
                check(state(x) == state(y), "unaligned guest state or fault mismatch");
                return x;
            };
            std::fprintf(stderr, "UNALIGNED_CASE %u %s %s\n", seq, f.name, kind);
            trial->profile_frame(seq++);
            auto result = compare();
            trial->profile_frame(seq++);
            if (gpu) check(retired == 2, "GPU writes not retired at access");
            decltype(bytes) left{}, right{};
            ref->read(begin, left);
            trial->read(begin, right);
            check(left == right, "unaligned memory or adjacent byte mismatch");
            if (fault) {
                check(result.reason == Reason::fault && result.state.rip == pc + 2 &&
                      result.state.rax == initial.rax, "imprecise move fault");
                if (address + f.width <= end) check(left == bytes, "read-only write committed");
            } else {
                check(result.reason == Reason::service && result.trap_pc == trap, "move not completed");
                auto flags = compare();
                check(flags.reason == Reason::service && flags.trap_pc == trap + 3, "flags observer");
            }
        };
        run(data + 1, "cold");
        run(data + 63, "line");
        run(data + 4095 - f.width, "edge");
        run(data + 64, "aligned");
        run(data + 4095, "cross");
        run(end - 1, "missing", true);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 4);
        run(data + 3, "readonly", f.store);
        for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data, extent, 6);
        run(data + 3, "restored");
        if (!f.store) run(data + 63, "gpu", false, true);
        pc += 16;
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
