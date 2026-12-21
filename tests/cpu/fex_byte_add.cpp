#include "../../src/cpu/fex_byte_add.hpp"
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <tuple>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x120000, data = code + 8192, bp = data + 512;
constexpr auto loop = byte_add::pattern(-4, -8, -16, -24, -32);
using Page = std::array<uint8_t, 4096>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}
}

int main(int argc, char** argv) {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 8192, 5);
        cpu->map(data, 4096, 6);
    }
    auto probe = [&](uint32_t i, uint32_t count, uint64_t a, uint64_t b, uint64_t c,
                     unsigned budget, uint64_t stop = 0, bool service = false,
                     uint64_t pc = code, unsigned lead = 0, bool mutate = false) {
        Page initial{};
        for (unsigned j = 0; j < initial.size(); ++j) initial[j] = uint8_t(71*j + 67);
        auto put = [&](unsigned slot, auto value) {
            std::memcpy(initial.data() + (bp-data) - slot, &value, sizeof(value));
        };
        put(4, i); put(8, i+count); put(16, a); put(24, b); put(32, c);
        auto body = loop.code;
        if (mutate) body[36] = 0x29; // SUB in place of ADD
        auto run = [&](Engine& cpu) {
            cpu.write(data, initial);
            if (lead) cpu.write(pc-lead, std::array<uint8_t,3>{0x83,0xc0,1});
            cpu.write(pc, body);
            cpu.write(pc+body.size(), std::array<uint8_t,1>{0xcc});
            auto id = cpu.create({.rip=pc-lead, .rax=17, .rdx=19, .rcx=21, .rbp=bp});
            if (service) cpu.set_service_stop(id, stop);
            return cpu.run(id, budget, std::chrono::steady_clock::now()+3s, service ? 0 : stop);
        };
        auto x = run(*ref), y = run(*trial);
        Page left{}, right{};
        ref->read(data, left);
        trial->read(data, right);
        if (state(x) != state(y) || left != right) throw std::runtime_error("byte loop differential");
    };
    constexpr auto a = data+1024, b = data+2048, c = data+3072;
    if (argc == 1) {
        for (unsigned budget : {304,305,306,608,609,1024,1025,4097})
            probe(249, 96, a, b, c, budget);
        probe(0, 32, a, a, c, 1025);
    } else if (std::string_view(argv[1]) == "linked") {
        // Start before the loop. The first poll lands inside a later trip.
        probe(0, 256, a, b, c, 8193, 0, false, code+32, 3);
    } else {
        for (auto offset : byte_add::offset)
            for (bool service : {false,true})
                probe(0, 16, a, b, c, 1025, code+offset, service);
        probe(0, 15, a, b, c, 1025);
        probe(0, 16, a, b, a+1, 1025);
        probe(0, 16, a, b, b-1, 1025);
        probe(0, 16, bp-4, b, c, 1025);
        probe(0, 16, a, b, bp+8, 1025);
        probe(0, 16, data+4090, b, c, 1025);
        probe(0, 16, a, b, data+4090, 1025);
        probe(0, 16, a, b, c, 1025, 0, false, code+4070);
        probe(0, 16, a, b, c, 1025, 0, false, code, 0, true);
        probe(0xffffffff, 16, a, b, c, 1025);
    }
}
