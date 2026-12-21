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
    unsigned extension{}; // VEX group 12 only
    bool immediate() const { return extension || opcode == 0x70; }
};

constexpr Operation operations[]{
    {"VPSLLW", 0x71, 6}, {"VPSRLW", 0x71, 2}, {"VPSHUFD", 0x70},
    {"VPSHUFB", 0x00}, {"VPUNPCKLDQ", 0x62}, {"VPUNPCKLQDQ", 0x6c},
};

auto state(const Registers& r) {
    return std::tie(r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void exercise(Engine& ref, Engine& trial, Operation op, bool wide, unsigned variant, unsigned id) {
    // Use registers 0..2 and 8..10 (C4 required for map 2). Cover both destination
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
    const bool map2 = op.opcode == 0;
    const bool c4 = high || map2;
    const unsigned reg = op.extension ? op.extension : dst;
    const unsigned base = high ? 8 : 0;
    const unsigned v = op.extension ? dst + base : (op.immediate() ? 0 : base);
    const unsigned r = high && !op.extension ? 0 : 0x80;
    if (c4) bytes.insert(bytes.end(), {0xc4, uint8_t(r | (high ? 0x40 : 0x60) | (map2 ? 2 : 1))});
    else bytes.push_back(0xc5);
    bytes.insert(bytes.end(), {
        uint8_t((c4 ? 0 : r) | ((15 - v) << 3) | (wide ? 5 : 1)), op.opcode, uint8_t(0xc0 | reg << 3 | rhs),
    });
    if (op.immediate()) {
        constexpr uint8_t counts[]{0, 1, 15, 16, 255};
        constexpr uint8_t selectors[]{0, 0x1b, 0x93, 0xe4, 255};
        bytes.push_back(op.extension ? counts[variant] : selectors[variant]);
    }
    const auto trap = code + bytes.size();
    bytes.insert(bytes.end(), {
        0xcc,
        0xc5,prefix,0x7f,0x06,        // snapshot both sources and destination, including YMMH
        0xc5,prefix,0x7f,0x4e,32,
        0xc5,prefix,0x7f,0x56,64,
        0x9c,0x59,0xcc,               // pushfq, pop rcx
    });
    std::array<uint8_t, page> seed{};
    seed.fill(0xa5);
    for (unsigned i = 0; i < 32; ++i) {
        seed[i] = i * 37 + 5;
        seed[32 + i] = i * 19 + 0x80;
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
            (phase == 1 && x.trap_pc != trap) || x.trap_pc != y.trap_pc || x.fault_address != y.fault_address ||
            state(x.state) != state(y.state))
            throw std::runtime_error("vecshift exit or register mismatch");
    }
    std::array<uint8_t, page> left{}, right{};
    ref.read(data, left);
    trial.read(data, right);
    if (!wide) {
        for (unsigned i = 16; i < 32; ++i)
            if (right[96 + dst * 32 + i]) throw std::runtime_error("XMM write retained upper lanes");
    }
    if (left != right) throw std::runtime_error("vecshift lanes or saved flags differ");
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
            if (wide && op.opcode == 0x62) continue;
            for (unsigned variant = 0; variant < (op.immediate() ? 5u : 4u); ++variant) {
                std::cerr << "VECSHIFT " << id << ' ' << op.name << (wide ? ".256" : ".128") << ' ' << variant << '\n';
                exercise(*ref, *trial, op, wide, variant, id++);
            }
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
