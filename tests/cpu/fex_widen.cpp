#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = 0x100020000, extent = 16384, end = data + extent;
constexpr uint64_t stack = code + 8192;
using Buffer = std::array<uint8_t, 8>;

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
    }

    unsigned sequence = 0;
    uint64_t pc = code;
    for (uint8_t op : {0xb6, 0xb7, 0xbe, 0xbf, 0x63, 0xc6}) {
        const bool store = op == 0xc6;
        const unsigned width = op == 0x63 ? 4 : 1 + (op & 1);
        for (bool memory : {false, true}) {
            for (bool wide : {false, true}) {
                if (store && wide) continue;
                for (uint64_t value : {0ULL, 0x7fff7f7fULL, 0x80008080ULL, 0xffffffffULL}) {
                    const bool extended = value == 0x7fff7f7f || value == 0xffffffff;
                    // CMP EAX,ECX seeds flags independently of the move.
                    std::vector<uint8_t> bytes{0x39, 0xc8};
                    if (wide || extended)
                        bytes.push_back(0x40 | (wide ? 8 : 0) | (extended ? (store ? 1 : 5) : 0));
                    if (!store && op != 0x63) bytes.push_back(0x0f);
                    bytes.push_back(op);
                    // EAX/RAX or R9D/R9. DH without REX becomes SIL with
                    // REX.W. For C6 the unprefixed register destination is AH.
                    const unsigned rm = extended ? 0 : memory ? 7 : store ? 4 : 6;
                    bytes.push_back((memory ? 0 : 0xc0) | (extended && !store ? 8 : 0) | rm);
                    if (store) bytes.push_back(uint8_t(value));
                    const uint64_t trap = pc + bytes.size();
                    bytes.insert(bytes.end(), {0xcc, 0x9c, 0x59, 0xcc}); // separate flag observer

                    auto input = std::bit_cast<Buffer>(0x937465389a2b1c4dULL);
                    for (unsigned i = 0; i < width; ++i)
                        input[8 - width + i] = store ? 0x42 : uint8_t(value >> (i * 8));
                    for (auto* cpu : {ref.get(), trial.get()}) {
                        cpu->write(pc, bytes);
                        cpu->write(end - 8, input);
                    }
                    auto registers = [&](uint64_t ptr) {
                        return Registers{.rip=pc, .rsp=stack, .rax=0xabcd000012345678ULL, .rdi=ptr,
                                         .rsi=0x1234000000000000ULL | value, .rdx=value << 8,
                                         .rcx=value, .r8=memory ? ptr : 0x5012345600000000ULL | value,
                                         .r9=0xfeedf00d00000000ULL};
                    };
                    auto compare = [&](unsigned a, unsigned b, Reason why, uint64_t site) {
                        auto deadline = std::chrono::steady_clock::now() + 3s;
                        auto x = ref->run(a, 64, deadline);
                        auto y = trial->run(b, 64, deadline);
                        check(x.reason == why && x.state.rip == site && state(x) == state(y),
                              "widen exit or register mismatch");
                        return y;
                    };
                    auto start = registers(end - width);
                    auto a = ref->create(start), b = trial->create(start);
                    std::fprintf(stderr, "WIDEN_CASE %u %02x-%c%u-%u\n", sequence, unsigned(op),
                                 memory ? 'm' : 'r', width * 8, store ? 8 : wide ? 64 : 32);
                    trial->profile_frame(sequence++);
                    compare(a, b, Reason::service, trap + 1);
                    trial->profile_frame(sequence++);
                    compare(a, b, Reason::service, trap + 4);
                    Buffer expected = input, left{}, right{};
                    if (store && memory) expected.back() = uint8_t(value);
                    ref->read(end - 8, left);
                    trial->read(end - 8, right);
                    check(left == expected && right == expected, "widen memory width mismatch");

                    if (memory && !value) {
                        // Miss after the CMP. The fault must leave the
                        // destination untouched at the move's RIP.
                        if (store) {
                            expected = input;
                            for (auto* cpu : {ref.get(), trial.get()}) {
                                cpu->write(end - 8, input);
                                cpu->protect_data(data, extent, 4);
                            }
                        } else {
                            start = registers(end);
                        }
                        auto fault = compare(ref->create(start), trial->create(start), Reason::fault, pc + 2);
                        check(fault.fault_address == (store ? end - 1 : end) &&
                              fault.detail == (store ? "write_protected" : "read_unmapped") &&
                              fault.state.rax == start.rax, "widen fault side effect");
                        if (store) {
                            for (auto* cpu : {ref.get(), trial.get()}) {
                                cpu->protect_data(data, extent, 6);
                                cpu->read(end - 8, right);
                                check(right == expected, "protected byte store committed");
                            }
                        } else if (width > 1) {
                            auto cross = registers(end - 1);
                            compare(ref->create(cross), trial->create(cross), Reason::fault, pc + 2);
                        }
                    }
                    pc += 16;
                }
            }
        }
    }
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
