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
    bool wide;
    unsigned load;
};

constexpr Operation operations[]{
    {"VINSERTPS.reg", 0x21, false, 0}, {"VINSERTPS.mem", 0x21, false, 4},
    {"VPINSRD", 0x22, false, 0}, {"VPEXTRD", 0x16, false, 0},
    {"VINSERTF128.reg", 0x18, true, 0}, {"VINSERTF128.mem", 0x18, true, 16},
    {"VINSERTI128.reg", 0x38, true, 0}, {"VINSERTI128.mem", 0x38, true, 16},
    {"VSHUFPS.128.reg", 0xc6, false, 0}, {"VSHUFPS.128.mem", 0xc6, false, 16},
    {"VSHUFPS.256.reg", 0xc6, true, 0}, {"VSHUFPS.256.mem", 0xc6, true, 32},
};

auto state(const Registers& r) {
    return std::tie(r.rip, r.rsp, r.fs, r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

void exercise(Engine& ref, Engine& trial, Operation op, unsigned variant, unsigned id) {
    const bool high = variant & 1;
    const bool fault = variant == 4;
    const bool shuffle = op.opcode == 0xc6;
    const bool extract = op.opcode == 0x16;
    const bool sib = op.load && variant == 1;
    const unsigned dst = variant == 1 ? 0 : variant == 2 ? 1 : 2;
    const unsigned rhs = variant == 3 && !extract && op.opcode != 0x22 ? 0 : 1;
    const uint8_t prefix = high ? 0x7e : 0xfe;
    std::vector<uint8_t> bytes{
        0xc5,prefix,0x6f,0x07,
        0xc5,prefix,0x6f,0x4f,32,
        0xc5,prefix,0x6f,0x57,64,
        0x48,0x83,0xc0,1,0xcc,        // preserve nontrivial flags across the operation
    };
    const auto pc = code + bytes.size();
    // Use XMM/YMM0..2 or 8..10. The scalar GPR is ECX or R9D.
    const unsigned control = (high && !extract ? 0x38 : 0x78) | (op.wide ? 4 : 0) | !shuffle;
    if (shuffle && !high) {
        bytes.insert(bytes.end(), {0xc5, uint8_t(0x80 | control)});
    } else {
        const unsigned extensions = high ? (op.load ? 0x60 : 0x40) : 0xe0;
        bytes.insert(bytes.end(), {0xc4, uint8_t(extensions | (shuffle ? 1 : 3)), uint8_t(control)});
    }
    bytes.push_back(op.opcode);
    const unsigned rm = !op.load ? 0xc0 | rhs : sib ? 0x44 : 6;
    bytes.push_back(uint8_t((dst << 3) | rm));
    if (sib) bytes.insert(bytes.end(), {0x16, 0xfb}); // [rsi+rdx-5]
    // Select every source and destination index, mask lanes after insertion,
    // and force a masked-out access to fault across the unmapped boundary.
    constexpr uint8_t selectors[]{0xe1, 0x32, 0x94, 0x4f, 0xff};
    bytes.insert(bytes.end(), {
        selectors[variant], 0xcc,
        0xc5,prefix,0x7f,0x47,96,
        0xc5,prefix,0x7f,0x8f,128,0,0,0,
        0xc5,prefix,0x7f,0x97,160,0,0,0,
        0x9c,0x41,0x5b,0xcc,          // pushfq, pop r11
    });
    std::array<uint8_t, page> seed{};
    for (unsigned i = 0; i < page; ++i) seed[i] = uint8_t(i * 37 + 5);
    const auto address = variant == 0 || fault ? data + page - op.load + fault : data + 201;
    const Registers start{.rip = code, .rsp = data + page, .rax = high ? UINT64_MAX : INT64_MAX,
                          .rdi = data, .rsi = address, .rdx = 5, .rcx = 0xdeadbeef01234567,
                          .r9 = 0x11223344fedcba98};
    for (auto* engine : {&ref, &trial}) {
        engine->write(code, bytes);
        engine->write(data, seed);
    }
    auto a = ref.create(start), b = trial.create(start);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (unsigned phase = 0; phase < 3; ++phase) {
        auto x = ref.run(a, 64, deadline);
        if (phase == 1 && !fault) trial.profile_frame(2 * id);
        auto y = trial.run(b, 64, deadline);
        if (phase == 1 && !fault) trial.profile_frame(2 * id + 1);
        const bool denied = fault && phase == 1;
        if (denied && (x.state.rip != pc || x.fault_address != address || x.detail != "read_unmapped"))
            throw std::runtime_error("expected precise unmapped load");
        if (x.reason != (denied ? Reason::fault : Reason::service) || y.reason != x.reason || x.detail != y.detail ||
            x.trap_pc != y.trap_pc || x.fault_address != y.fault_address || state(x.state) != state(y.state))
            throw std::runtime_error("insert exit or register mismatch");
        if (denied) break;
    }
    std::array<uint8_t, page> left{}, right{};
    ref.read(data, left);
    trial.read(data, right);
    if (left != right) throw std::runtime_error("insert lanes or saved flags differ");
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
        for (unsigned variant = 0; variant < 4; ++variant) {
            std::cerr << "INSERT " << id << ' ' << op.name << ' ' << variant << '\n';
            exercise(*ref, *trial, op, variant, id++);
        }
        if (op.load) exercise(*ref, *trial, op, 4, id);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
