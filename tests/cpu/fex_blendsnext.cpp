#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 4096, end = data + 4096;
using Vector = std::array<uint8_t,32>;
using State = std::array<Vector,4>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

struct Form {
    uint8_t op;
    unsigned width, element;
    bool memory;
};

constexpr Form forms[]{
    {0x4a,16,4,false}, {0x4a,32,4,false}, {0x4b,16,8,false}, {0x4c,16,1,false},
    {0x0c,16,4,false}, {0x0c,32,4,false}, {0x0c,16,4,true}, {0x0c,32,4,true},
};

void exercise(Engine& ref, Engine& trial, Form f, unsigned variant, unsigned& seq) {
    constexpr unsigned stride = 80;
    const auto pc = code + stride * (seq / 2);
    const bool high = variant & 1, variable = f.op != 0x0c;
    const bool fault = f.memory && variant == 6;
    const auto address = fault ? end - f.width + 1 : high ? end - f.width : data + 257;
    // Old destination, both sources and the mask are all distinct first.
    // Then alias the mask with each operand and write back to either input.
    constexpr unsigned masks[]{3,3,0,1,2,3};
    constexpr uint8_t selectors[]{0x5a,0xa5,0xff,0,0x81,0x18,0};
    const unsigned dst = variant == 4 ? 1 : variant == 5 ? 2 : 0;
    const unsigned mask = variable ? masks[variant] : 0;
    const uint8_t imm = variable ? uint8_t(((mask + (high ? 8 : 0)) << 4) | (high ? 15 : 0)) : selectors[variant];
    const uint8_t prefix = high ? 0x7e : 0xfe;
    std::vector<uint8_t> bytes{
        0x0f,0xae,0x97,128,0,0,0, // ldmxcsr [rdi+128]
        0x83,0xc0,1,              // seed arithmetic flags
        0xc5,prefix,0x6f,0x07, 0xc5,prefix,0x6f,0x4f,32,
        0xc5,prefix,0x6f,0x57,64, 0xc5,prefix,0x6f,0x5f,96, 0xcc,
    };
    const auto entry = pc + bytes.size();
    const uint8_t ext = high ? (f.memory ? 0x63 : 0x43) : 0xe3;
    bytes.insert(bytes.end(), {0xc4,ext,uint8_t((high ? 0x31 : 0x71) | (f.width == 32 ? 4 : 0)),f.op});
    if (f.memory && high) bytes.insert(bytes.end(), {uint8_t(0x44 | dst << 3),0x4e,0xf8}); // [rsi+rcx*2-8]
    else bytes.push_back(uint8_t((f.memory ? 6 : 0xc2) | dst << 3));
    bytes.push_back(imm);
    const auto trap = pc + bytes.size();
    bytes.insert(bytes.end(), {
        0xcc,0x9c,0x5a, // pushfq, pop rdx
        0xc5,prefix,0x7f,0x07, 0xc5,prefix,0x7f,0x4f,32,
        0xc5,prefix,0x7f,0x57,64, 0xc5,prefix,0x7f,0x5f,96,
        0x0f,0xae,0x9f,132,0,0,0,0xcc, // stmxcsr [rdi+132]
    });
    if (bytes.size() > stride || pc + bytes.size() > data) throw std::runtime_error("blend fixture overlap");
    State seed{};
    for (unsigned i = 0; i < 32; ++i) {
        seed[0][i] = uint8_t(i*57 + 0x23);
        seed[1][i] = uint8_t(i*31 + 0x80);
        seed[2][i] = uint8_t(i*13 + 5);
        seed[3][i] = uint8_t(i*37 + 0x91);
    }
    // Different choices per qword and per 128-bit half, with nonzero
    // non-sign bits so byte truthiness cannot masquerade as sign tests.
    seed[3][7] = 0x7f;
    seed[3][15] = 0x80;
    seed[3][23] = 0x81;
    seed[3][31] = 0x01;
    const std::array<uint32_t,2> mode{high ? 0xffa5u : 0x1f80u,0};
    for (auto* cpu : {&ref,&trial}) {
        cpu->write(pc,bytes);
        cpu->write(data,std::bit_cast<std::array<uint8_t,128>>(seed));
        cpu->write(data+128,std::bit_cast<std::array<uint8_t,8>>(mode));
        if (f.memory && !fault) cpu->write(address,std::span(seed[2]).first(f.width));
    }
    const Registers start{.rip=pc,.rsp=data+2048,.rax=0x7fffffff,.rdi=data,.rsi=address,.rcx=4};
    const auto a = ref.create(start), b = trial.create(start);
    const auto label = "blend case " + std::to_string(seq/2);
    auto compare = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        auto x = ref.run(a,64,deadline), y = trial.run(b,64,deadline);
        if (state(x) != state(y)) throw std::runtime_error(label + " exit");
        return x;
    };
    auto setup = compare();
    if (setup.reason != Reason::service || setup.state.rip != entry) throw std::runtime_error(label + " setup");
    trial.profile_frame(seq++);
    auto sample = compare();
    trial.profile_frame(seq++);
    if (fault) {
        if (sample.reason != Reason::fault || sample.state.rip != entry || sample.fault_address != address)
            throw std::runtime_error(label + " masked-out page fault");
        return;
    }
    if (sample.reason != Reason::service || sample.trap_pc != trap || compare().reason != Reason::service)
        throw std::runtime_error(label + " service");
    Vector result{};
    for (unsigned i = 0; i < f.width; ++i) {
        const unsigned lane = i / f.element;
        const bool right = variable ? (seed[mask][(lane+1)*f.element-1] & 128) : (imm & (1u << lane));
        result[i] = seed[right ? 2 : 1][i];
    }
    seed[dst] = result;
    std::array<uint8_t,136> left{}, right{};
    ref.read(data,left);
    trial.read(data,right);
    if (left != right) throw std::runtime_error(label + " Unicorn differential");
    for (unsigned i = 0; i < 128; ++i)
        if (right[i] != seed[i/32][i%32]) throw std::runtime_error(label + " lanes");
    for (unsigned i = 0; i < 4; ++i)
        if (right[132+i] != uint8_t(mode[0] >> (8*i))) throw std::runtime_error(label + " MXCSR");
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(),trial.get()}) {
        cpu->map(code,4096,5);
        cpu->map(data,4096,6);
    }
    unsigned seq = 0;
    for (auto f : forms)
        for (unsigned variant = 0; variant < 6u + f.memory; ++variant)
            exercise(*ref,*trial,f,variant,seq);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
