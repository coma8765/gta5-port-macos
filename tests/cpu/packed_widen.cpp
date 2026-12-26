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
enum class Form { alias, distinct, memory, crossing, reserved };

struct Cases {
    Engine& cpu;
    uint64_t pc = code;

    void probe(uint8_t op, bool wide, Form form, Bytes input, unsigned width, Bytes expected) {
        const bool alias = form == Form::alias;
        const bool crossing = form == Form::crossing;
        const bool invalid = form == Form::reserved;
        const auto address = end - width + crossing;
        const uint8_t vex = wide ? 0x7d : 0x79;
        std::vector<uint8_t> bytes{
            0xc5, 0xfe, 0x6f, 0x2f, // vmovdqu ymm5, [rdi]
            0xc5, 0x7e, 0x6f, 0x4f, 32, // poison ymm9 independently
        };
        if (alias || form == Form::distinct || invalid) {
            // xmm5 source, destination v5 or v9. A non-reserved vvvv must fault.
            bytes.insert(bytes.end(), {0xc4, uint8_t(alias ? 0xe2 : 0x62),
                uint8_t(invalid ? vex ^ 8 : vex), op, uint8_t(alias ? 0xed : 0xcd)});
        } else {
            // WIG=1, v9, [r8+r9*2-8]. Only the exact source width is accessible.
            bytes.insert(bytes.end(), {0xc4, 0x02, uint8_t(vex | 0x80), op, 0x4c, 0x48, 0xf8});
        }
        bytes.insert(bytes.end(), {0xc5, uint8_t(alias ? 0xfe : 0x7e), 0x7f,
                                   uint8_t(alias ? 0x2f : 0x0f), 0xcc});
        cpu.write(pc, bytes);
        cpu.write(data, input);
        cpu.write(address, {input.data(), width - crossing});
        const auto id = cpu.create({.rip = pc, .rdi = data, .r8 = address, .r9 = 4});
        const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
        Bytes output{};
        cpu.read(data, output);
        const bool ok = invalid || crossing
            ? result.reason == Reason::fault && result.state.rip == pc + 9 &&
              result.detail == (invalid ? "invalid_instruction" : "read_unmapped") &&
              (!crossing || result.fault_address == address) && output == input
            : result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
              output == expected;
        if (!ok) {
            std::fprintf(stderr, "opcode=%x wide=%d form=%d %s rip=%llx\n",
                         op, wide, int(form), result.detail.c_str(), result.state.rip);
            throw std::runtime_error("packed widening result or fault");
        }
        pc += 32;
    }

    template<class From, class To>
    void test(uint8_t op) {
        std::array<From, 32 / sizeof(From)> input{};
        input.fill(From(-1));
        input[0] = std::numeric_limits<From>::is_signed ? std::numeric_limits<From>::min() : From(-1);
        input[1] = 7;
        input[2] = std::numeric_limits<From>::max();
        input[3] = From(-2);
        for (bool wide : {true, false}) {
            std::array<To, 32 / sizeof(To)> result{};
            const unsigned count = (wide ? 32 : 16) / sizeof(To);
            for (unsigned i = 0; i < count; ++i) result[i] = To(input[i]);
            for (auto form : {Form::alias, Form::distinct, Form::memory, Form::crossing, Form::reserved})
                probe(op, wide, form, std::bit_cast<Bytes>(input), count * sizeof(From),
                      std::bit_cast<Bytes>(result));
        }
    }
};
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, 4096, 5);
    cpu->map(data, 4096, 6);
    Bytes poison{};
    poison.fill(0xa5);
    cpu->write(data + 32, poison);
    Cases cases{*cpu};
    cases.test<int16_t,int64_t>(0x24);
    cases.test<int8_t,int16_t>(0x20);
    cases.test<int8_t,int32_t>(0x21);
    cases.test<int8_t,int64_t>(0x22);
    cases.test<int16_t,int32_t>(0x23);
    cases.test<int32_t,int64_t>(0x25);
    cases.test<uint8_t,uint16_t>(0x30);
    cases.test<uint8_t,uint32_t>(0x31);
    cases.test<uint8_t,uint64_t>(0x32);
    cases.test<uint16_t,uint32_t>(0x33);
    cases.test<uint16_t,uint64_t>(0x34);
    cases.test<uint32_t,uint64_t>(0x35);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
