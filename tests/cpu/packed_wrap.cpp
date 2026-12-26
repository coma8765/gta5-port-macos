#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Bytes = std::array<uint8_t, 32>;
enum class Source { reg, memory, crossing };

template<class T>
void probe(Engine& cpu, uint64_t pc, bool wide, Source form, uint8_t opcode, bool add) {
    const unsigned width = wide ? 32 : 16;
    const bool fault = form == Source::crossing;
    const auto address = end - width + fault;
    std::array<T, 32 / sizeof(T)> left{}, right{}, expected{};
    for (unsigned i = 0; i < left.size(); ++i) {
        // Alternate underflow and overflow. Distinct offsets expose cross-lane carries.
        left[i] = (i & 1) ? std::numeric_limits<T>::max() : 0;
        right[i] = T(1 + i * 5);
        if (i < width / sizeof(T))
            expected[i] = add ? T(left[i] + right[i]) : T(left[i] - right[i]);
    }
    std::vector<uint8_t> bytes{
        0xc5, 0xfe, 0x6f, 7,          // vmovdqu ymm0, [rdi]
        0xc5, 0xfe, 0x6f, 0x4f, 32,   // vmovdqu ymm1, [rdi+32]
    };
    const uint8_t vex = wide ? 0xfd : 0xf9;
    if (form == Source::reg) {
        bytes.insert(bytes.end(), {0xc5, vex, opcode, 0xc1}); // v0, v0, v1
    } else {
        // WIG=1, v0, v0, [r8+r9*2-8]. Read exactly one vector.
        bytes.insert(bytes.end(), {0xc4, 0x81, vex, opcode, 0x44, 0x48, 0xf8});
    }
    bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
    cpu.write(pc, bytes);
    cpu.write(data, std::bit_cast<Bytes>(left));
    const auto rhs = std::bit_cast<Bytes>(right);
    cpu.write(data + 32, rhs);
    cpu.write(address, {rhs.data(), width - fault});
    const auto id = cpu.create({.rip = pc, .rdi = data, .r8 = address, .r9 = 4});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (fault) {
        if (result.reason == Reason::fault && result.detail == "read_unmapped" &&
            result.state.rip == pc + 9 && result.fault_address == address) return;
    } else if (result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
               output == std::bit_cast<Bytes>(expected)) return;
    std::fprintf(stderr, "opcode=%x width=%u source=%d %s rip=%llx\n",
                 opcode, width, int(form), result.detail.c_str(), result.state.rip);
    throw std::runtime_error("packed wrapping arithmetic");
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    auto pc = code;
    for (bool wide : {true, false}) {
        for (auto form : {Source::reg, Source::memory, Source::crossing}) {
            for (bool add : {false, true}) {
                probe<uint16_t>(*cpu, pc, wide, form, add ? 0xfd : 0xf9, add);
                probe<uint8_t>(*cpu, pc + 64, wide, form, add ? 0xfc : 0xf8, add);
                probe<uint32_t>(*cpu, pc + 128, wide, form, add ? 0xfe : 0xfa, add);
                probe<uint64_t>(*cpu, pc + 192, wide, form, add ? 0xd4 : 0xfb, add);
                pc += 256;
            }
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
