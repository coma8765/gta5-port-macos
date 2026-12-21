#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <iostream>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;

namespace {
constexpr uint64_t code = 0x100000, page = 4096, data = code + page;
struct Operation {
    const char* name;
    uint8_t opcode;
    unsigned widths; // bit 0 XMM, bit 1 YMM
};

constexpr Operation operations[]{
    {"VPADDB", 0xfc, 2}, {"VPADDW", 0xfd, 3}, {"VPADDD", 0xfe, 3}, {"VPADDQ", 0xd4, 2},
    {"VPSUBD", 0xfa, 3}, {"VPAND", 0xdb, 3}, {"VPOR", 0xeb, 3}, {"VPANDN", 0xdf, 1},
    {"VPCMPEQW", 0x75, 3}, {"VPCMPEQD", 0x76, 3}, {"VPCMPGTB", 0x64, 3}, {"VPCMPGTD", 0x66, 3},
};

auto state(const Registers& r) {
    return std::tie(r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void exercise(Engine& ref, Engine& trial, Operation op, bool wide, unsigned variant, unsigned id) {
    // Use registers 0..2 with C5 and 8..10 with C4. Cover both destination
    // aliases, identical inputs and an independent pre-filled destination.
    const bool high = variant & 1;
    const unsigned dst = variant == 1 ? 0 : variant == 2 ? 1 : 2;
    const unsigned rhs = variant == 3 ? 0 : 1;
    const uint8_t prefix = high ? 0x7e : 0xfe;
    std::vector<uint8_t> bytes{
        0xc5,prefix,0x6f,0x07,        // seed all three full YMM registers
        0xc5,prefix,0x6f,0x4f,32,
        0xc5,prefix,0x6f,0x57,64,
        0x48,0x83,0xc0,1,0xcc,        // add rax,1 and preserve flags across the operation
    };
    if (high) bytes.insert(bytes.end(), {0xc4,0x41});
    else bytes.push_back(0xc5);
    bytes.insert(bytes.end(), {
        uint8_t((high ? 0xb9 : 0xf9) | (wide ? 4 : 0)), op.opcode, uint8_t(0xc0 | dst << 3 | rhs), 0xcc,
        0xc5,prefix,0x7f,0x06,        // snapshot both sources and destination, including YMMH
        0xc5,prefix,0x7f,0x4e,32,
        0xc5,prefix,0x7f,0x56,64,
        0x9c,0x59,0xcc,               // pushfq, pop rcx
    });
    std::array<uint8_t, page> seed{};
    seed.fill(0xa5);
    for (unsigned i = 0; i < 32; ++i) {
        seed[i] = i < 8 ? 0xff : i * 37 + 5;
        seed[32 + i] = i < 8 ? (i == 0) : i < 12 ? seed[i] : i * 19 + 0x80;
    }
    const Registers start{.rip = code, .rsp = data + page, .rax = high ? UINT64_MAX : INT64_MAX,
                          .rdi = data, .rsi = data + 96};
    for (auto* engine : {&ref, &trial}) {
        engine->write(code, bytes);
        engine->write(data, seed);
    }
    auto a = ref.create(start), b = trial.create(start);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (unsigned phase = 0; phase < 3; ++phase) {
        auto x = ref.run(a, 64, deadline);
        if (phase == 1) trial.profile_frame(2 * id);
        auto y = trial.run(b, 64, deadline);
        if (phase == 1) trial.profile_frame(2 * id + 1);
        if (x.reason != Reason::service || y.reason != x.reason || x.detail != y.detail ||
            x.trap_pc != y.trap_pc || x.fault_address != y.fault_address || state(x.state) != state(y.state))
            throw std::runtime_error("packed exit or register mismatch");
    }
    std::array<uint8_t, page> left{}, right{};
    ref.read(data, left);
    trial.read(data, right);
    if (left != right) throw std::runtime_error("packed lanes or saved flags differ");
}
}

int main() try {
    auto ref = unicorn();
    auto trial = fexcore();
    for (auto* engine : {ref.get(), trial.get()}) {
        engine->map(code, page, 1);
        engine->map(data, page, 6);
    }
    unsigned id = 0;
    for (auto op : operations) {
        for (bool wide : {false, true}) {
            if (!(op.widths & (1u << wide))) continue;
            for (unsigned variant = 0; variant < 4; ++variant) {
                std::cerr << "PACKED " << id << ' ' << op.name << (wide ? ".256" : ".128") << ' ' << variant << '\n';
                exercise(*ref, *trial, op, wide, variant, id++);
            }
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
