#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Lane = std::array<uint32_t, 4>;
using Ymm = std::array<Lane, 2>;

Exit run(Engine& cpu, unsigned id, uint64_t budget) {
    return cpu.run(id, budget, std::chrono::steady_clock::now() + 3s);
}

void broadcast(Engine& cpu, uint64_t pc, uint8_t op, bool high, uint64_t source) {
    std::vector<uint8_t> bytes;
    if (high) {
        bytes = {0xc4, 0x02, 0x7d, op, 0x44, 0x48, 0xf8}; // ymm8, [r8 + r9*2 - 8]
    } else {
        bytes = {0xc4, 0xe2, 0x7d, op, 0x15}; // ymm2, [rip + disp32]
        const uint32_t disp = source - (pc + 9);
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(disp >> (i * 8));
    }
    const auto store = pc + bytes.size();
    bytes.insert(bytes.end(), {0xc5, uint8_t(high ? 0x7e : 0xfe), 0x7f, uint8_t(high ? 7 : 0x17), 0xcc});
    cpu.write(pc, bytes);
    cpu.write(data, std::array<uint8_t, 32>{});
    // Preserve every bit, including signaling NaN payloads, for both opcodes.
    const Lane input{0x7f800123, 0x80000000, 0x12345678, uint32_t(pc)};
    const bool crossing = source > end - sizeof(Lane);
    if (!crossing) cpu.write(source, std::bit_cast<std::array<uint8_t, 16>>(input));
    const auto id = cpu.create({.rip = pc, .rdi = data, .r8 = source, .r9 = 4});
    const auto result = run(cpu, id, 1);
    if (crossing) {
        if (result.reason != Reason::fault || result.detail != "read_unmapped" ||
            result.state.rip != pc || result.fault_address != source)
            throw std::runtime_error("broadcast m128 read fault");
        return;
    }
    if (result.reason != Reason::budget || result.state.rip != store)
        throw std::runtime_error("broadcast m128 length or budget");
    const auto done = run(cpu, id, 2);
    std::array<uint8_t, 32> output{};
    cpu.read(data, output);
    if (done.reason != Reason::service || done.trap_pc != store + 4 ||
        std::bit_cast<Ymm>(output) != Ymm{input, input})
        throw std::runtime_error("broadcast m128 store or upper lanes");
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    auto pc = code;
    for (uint8_t op : {0x1a, 0x5a}) { // VBROADCASTF128, VBROADCASTI128
        broadcast(*cpu, pc, op, false, end - 16);
        broadcast(*cpu, pc + 64, op, true, data + 257);
        broadcast(*cpu, pc + 128, op, false, end - 15);
        pc += 192;
        auto reject = [&](uint8_t vex, uint8_t modrm) {
            cpu->write(pc, std::array<uint8_t, 6>{0xc4, 0xe2, vex, op, modrm, 0xcc});
            const auto result = run(*cpu, cpu->create({.rip = pc, .rdi = data}), 2);
            if (result.reason != Reason::fault || result.detail != "invalid_instruction" ||
                result.state.rip != pc)
                throw std::runtime_error("invalid broadcast m128 encoding accepted");
            pc += 64;
        };
        reject(0x7d, 0xd0); // register source
        reject(0x79, 0x17); // L=0
        reject(0x75, 0x17); // reserved vvvv
        reject(0xfd, 0x17); // W=1
        reject(0x7c, 0x17); // missing 66
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
