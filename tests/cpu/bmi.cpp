#include "ps5/cpu.hpp"

#include <bit>
#include <chrono>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, page = 4096;

void carry_chain() {
    auto cpu = unicorn();
    cpu->map(code, 2 * page, 5);
    cpu->map(data, page, 6);
    // Split the first ModRM onto the next page. Stop after that instruction
    // and resume a second ADCX which aliases both input registers.
    constexpr uint8_t program[]{
        0xb1,0x80, 0x80,0xc1,0x80,      // ADD CL,128 sets CF, PF, ZF, OF
        0x66,0x45,0x0f,0x38,0xf6,0xd8,  // ADCX R11D,R8D
        0x66,0x0f,0x38,0xf6,0xc0,       // ADCX EAX,EAX
        0x9c,0x59,0xcc                   // PUSHFQ, POP RCX, INT3
    };
    constexpr auto pc = code + page - 10;
    cpu->write(pc, program);
    const auto id = cpu->create({.rip=pc, .rsp=data+128, .rax=0x123456787fffffff,
                                 .r11=UINT64_MAX, .r8=1ull<<32});
    const auto first = cpu->run(id, 3, std::chrono::steady_clock::now() + 1s);
    if (first.reason != Reason::budget || first.state.rip != pc+11 || first.state.r11 ||
        first.state.rax != 0x123456787fffffff || first.state.r8 != (1ull << 32))
        throw std::runtime_error("ADCX split fetch or budget");
    const auto last = cpu->run(id, 4, std::chrono::steady_clock::now() + 1s);
    if (last.reason != Reason::service || last.state.rax != UINT32_MAX ||
        (last.state.rcx & 0x8d5) != 0x844 || last.state.rsp != data+128)
        throw std::runtime_error("ADCX carry chain or preserved flags");

    // CF and OF start set. ADCX wraps, ADOX consumes OF and leaves CF set.
    constexpr uint8_t adx[]{
        0xb1,0x80, 0x80,0xc1,0x80,
        0x66,0x48,0x0f,0x38,0xf6,0xc1, // ADCX RAX,RCX
        0xf3,0x48,0x0f,0x38,0xf6,0xd0, // ADOX RDX,RAX
        0x9c,0x59,0xcc
    };
    cpu->write(code, adx);
    const auto chains = cpu->create({.rip=code, .rsp=data+128, .rax=UINT64_MAX, .rdx=41});
    const auto done = cpu->run(chains, 7, std::chrono::steady_clock::now() + 1s);
    if (done.reason != Reason::service || done.state.rax || done.state.rdx != 42 ||
        (done.state.rcx & 0x8d5) != 0x45) throw std::runtime_error("independent carry chains");
}

// Intel SDM vol. 2 BEXTR. The low two control bytes are start and
// length. Only ZF, CF and OF have specified arithmetic flag results.
void extract(std::initializer_list<uint8_t> op, bool memory = false) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 6);
    std::vector<uint8_t> bytes{0xb1, 0x80, 0x80, 0xc1, 0x80}; // mov $128,%cl; add $128,%cl
    bytes.insert(bytes.end(), op);
    bytes.insert(bytes.end(), {0x9c, 0x59, 0xcc}); // pushfq; pop %rcx; int3
    cpu->write(code, bytes);
    constexpr uint64_t source = 0xfedcba9887654321;
    constexpr auto operand = data + page - 4;
    cpu->write(operand, std::bit_cast<std::array<uint8_t, 4>>(uint32_t(source)));
    struct Example { uint16_t control; uint32_t expected; };
    constexpr Example examples[]{
        {0x0804, 0x32}, {0x0000, 0}, {0x2000, 0x87654321}, {0xff00, 0x87654321},
        {0x011f, 1}, {0xff1c, 8}, {0x0120, 0}, {0xffff, 0}, {0x0101, 0}
    };
    for (const auto [control, expected] : examples) {
        const auto selector = 0x12345678abcd0000ull | control;
        const auto id = cpu->create({.rip = code, .rsp = data + 128, .rax = UINT64_MAX,
                                     .rdi = memory ? operand + 112 : source, .rdx = selector,
                                     .r8 = source, .r9 = selector});
        const auto exit = cpu->run(id, 12, std::chrono::steady_clock::now() + 1s);
        if (exit.reason != Reason::service || exit.trap_pc != code + bytes.size() - 1 ||
            exit.state.rax != expected || (exit.state.rcx & 0x841) != (expected ? 0 : 0x40) ||
            exit.state.rsp != data + 128 || exit.state.rdx != selector) {
            throw std::runtime_error("incorrect BEXTR result");
        }
    }
}

void full_width() {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 6);
    constexpr uint64_t operand = data + page - 8, sign = 1ULL << 63;
    cpu->write(operand, std::bit_cast<std::array<uint8_t, 8>>(sign));
    // Keep the expected results independent of both instruction lowerers.
    constexpr uint8_t bytes[]{
        0xc4,0xe2,0xe8,0xf7,0x07,0x9c,0x59,0xcc, // BEXTR RAX,[RDI],RDX
        0xc4,0xe2,0xe8,0xf5,0x07,0x9c,0x59,0xcc, // BZHI RAX,[RDI],RDX
        0xc4,0xe2,0xf8,0xf3,0xda,0x9c,0x59,0xcc, // BLSI RAX,RDX
    };
    cpu->write(code, bytes);
    struct Case { unsigned offset; uint64_t input, result, mask, flags; };
    constexpr Case cases[]{
        {0,0x4000,sign,0x841,0}, {0,0x013f,1,0x841,0},
        {8,63,0,0x8c1,0x40}, {8,64,sign,0x8c1,0x81},
        {16,0,0,0x8c1,0x40}, {16,sign,sign,0x8c1,0x81},
    };
    for (auto c : cases) {
        const auto id = cpu->create({.rip = code+c.offset, .rsp = data+128, .rdi = operand, .rdx = c.input});
        const auto exit = cpu->run(id, 4, std::chrono::steady_clock::now() + 1s);
        if (exit.reason != Reason::service || exit.state.rax != c.result ||
            (exit.state.rcx & c.mask) != c.flags || exit.state.rsp != data+128)
            throw std::runtime_error("full-width BMI result or flags");
    }
}

void fault(std::initializer_list<uint8_t> op, std::string_view detail,
           std::optional<uint64_t> address = {}) {
    auto cpu = unicorn();
    cpu->map(code, page, 1);
    cpu->map(data, page, 2); // write-only
    cpu->write(code, std::span(op.begin(), op.size()));
    auto id = cpu->create({.rip = code, .rax = UINT64_MAX, .rdi = data, .rdx = 0x2000});
    const auto exit = cpu->run(id, 1, std::chrono::steady_clock::now() + 1s);
    if (exit.reason != Reason::fault || exit.detail != detail || exit.fault_address != address ||
        exit.state.rip != code || exit.state.rax != UINT64_MAX)
        throw std::runtime_error("BEXTR fault did not preserve instruction state");
}
}

int main() try {
    full_width();
    carry_chain();
    extract({0xc4, 0xe2, 0x68, 0xf7, 0xc7}); // bextr %edx,%edi,%eax
    extract({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0x90}, true); // bextr %edx,-112(%rdi),%eax
    extract({0xc4, 0x42, 0x30, 0xf7, 0xd8, 0x4c, 0x89, 0xd8}); // bextr %r9d,%r8d,%r11d; mov %r11,%rax
    extract({0xc4, 0xe2, 0x68, 0xf7, 0xff, 0x48, 0x89, 0xf8}); // destination aliases source
    fault({0xc4, 0xe2, 0x6c, 0xf7, 0xc7}, "invalid_instruction"); // VEX.L=1
    fault({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0x04}, "read_protected", data + 4);
    fault({0xc4, 0xe2, 0xe8, 0xf7, 0x47, 0x04}, "read_protected", data + 4);
    fault({0xc4, 0xe2, 0x68, 0xf7, 0x47, 0xfc}, "read_unmapped", data - 4);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
