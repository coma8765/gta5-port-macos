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
using State = std::array<uint64_t, 13>;
using Bytes = std::array<uint8_t, sizeof(State)>;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp,
                    r.rax, r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.r11, r.rbp, r.fs);
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 4096, 6);
    }
    unsigned frame = 0;
    // Each pair is register then memory. Only the first two operations
    // run through Unicorn's SSE path, which preserves the high half.
    struct Form { uint8_t op, pp; bool wide; };
    constexpr Form forms[]{
        {0x12,3,false}, {0x12,2,false}, // VMOVDDUP and VMOVSLDUP
        {0x16,2,false}, {0x16,2,true},  // VMOVSHDUP
        {0x04,1,false}, {0x04,1,true},  // VPERMILPS
        {0x05,1,false}, {0x05,1,true},  // VPERMILPD
    };
    for (unsigned form = 0; form < 2 * std::size(forms); ++form) {
        const auto [op, pp, wide] = forms[form / 2];
        const bool mem = form & 1, permute = pp == 1;
        const unsigned width = pp == 3 ? 8 : wide ? 32 : 16;
        for (unsigned variant = 0; variant < 3; ++variant) {
            const bool high = variant != 0, alias = variant == 2 && !mem, fault = variant == 2 && mem;
            const auto pc = code + 64 * (3 * form + variant);
            const auto addr = high ? end - width + fault : data + 257;
            const uint8_t prefix = high ? 0x7e : 0xfe;
            std::vector<uint8_t> program{
                0x0f,0xae,0x57,96, 0x83,0xc0,1, // ldmxcsr and add eax,1
                0xc5,prefix,0x6f,0x07, 0xc5,prefix,0x6f,0x4f,32, 0xc5,prefix,0x6f,0x57,64,
                0xcc,
            };
            const auto entry = pc + program.size();
            // XMM/YMM0 or 8, register 2 or 10, and an in-place high register.
            // Memory probes use an unaligned base, then an exact page-end
            // source and the same source shifted one byte into an unmapped page.
            const uint8_t ctrl = 0x78 | pp | (wide ? 4 : 0);
            if (!high && !permute) program.insert(program.end(), {0xc5, uint8_t(ctrl | 0x80), op});
            else {
                const unsigned ext = !high ? 0xe0 : mem ? 0 : 0x40;
                program.insert(program.end(), {0xc4, uint8_t(ext | (permute ? 3 : 1)), ctrl, op});
            }
            if (high && mem) program.insert(program.end(), {0x44,0x48,0xf8}); // [r8+r9*2-8]
            else program.push_back(mem ? 0x06 : alias ? 0xc0 : 0xc2);
            constexpr uint8_t selectors[]{0x1b, 0xf4, 0x93};
            const unsigned imm = selectors[variant];
            if (permute) program.push_back(imm);
            const auto trap = pc + program.size();
            program.insert(program.end(), {
                0xcc,0x9c,0x5a, // service, pushfq, pop rdx
                0xc5,prefix,0x7f,0x07, 0xc5,prefix,0x7f,0x4f,32, 0xc5,prefix,0x7f,0x57,64,
                0x0f,0xae,0x5f,100,0xcc,
            });
            // Include NaN payloads, sign bits and denormals. None should
            // trigger FP guards or change MXCSR, even with FTZ and DAZ.
            State seed{
                0x7f80000180000000,0xfff0000000000001,0x123456789abcdef0,0xaaaaaaaa55555555,
                0xaaaaaaaaaaaaaaaa,0x3333333333333333,0x5555555555555555,0xffff0000ffff0000,
                0xc001feff7f8001ff,0x00ff55aa01234567,0xffffeeee11113333,0xdeadbeefcafebabe,
                high ? 0xffe5u : 0x1f80u,
            };
            const auto bytes = std::bit_cast<Bytes>(seed);
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(pc, program);
                cpu->write(data, bytes);
                if (mem && !fault) cpu->write(addr, std::span(bytes).subspan(64,width));
            }
            const Registers start{.rip=pc, .rsp=data+2048, .rax=0x7fffffff, .rdi=data, .rsi=addr, .r8=addr, .r9=4};
            const auto a = ref->create(start), b = trial->create(start);
            const auto label = "lanes " + std::to_string(form) + "/" + std::to_string(variant);
            auto compare = [&] {
                auto deadline = std::chrono::steady_clock::now() + 3s;
                auto x = ref->run(a,64,deadline), y = trial->run(b,64,deadline);
                if (state(x) != state(y)) throw std::runtime_error(label + " exit");
                return x;
            };
            auto before = compare();
            if (before.reason != Reason::service || before.state.rip != entry)
                throw std::runtime_error(label + " setup");
            trial->profile_frame(frame++);
            auto sample = compare();
            trial->profile_frame(frame++);
            if (fault) {
                if (sample.reason != Reason::fault || sample.state.rip != entry || !sample.fault_address)
                    throw std::runtime_error(label + " fault");
                continue;
            }
            if (sample.reason != Reason::service || sample.trap_pc != trap ||
                compare().reason != Reason::service) throw std::runtime_error(label + " service");
            Bytes left{}, right{};
            ref->read(data, left);
            trial->read(data, right);
            if (left != right) throw std::runtime_error(label + " Unicorn differential");
            const auto source = std::bit_cast<std::array<uint32_t,26>>(bytes);
            const unsigned src = alias ? 0 : 16;
            std::array<uint32_t,8> lanes{};
            if (op == 0x12) {
                for (unsigned i = 4; i < 8; ++i) lanes[i] = source[i];
            }
            for (unsigned i = 0; i < (wide ? 8u : 4u); ++i) {
                unsigned index;
                if (pp == 3) index = i & 1;
                else if (pp == 2) index = (i & ~1u) + (op == 0x16);
                else if (op == 0x04) index = (i & 4) | ((imm >> (2 * (i & 3))) & 3);
                else index = (i & 4) | (((imm >> (i / 2)) & 1) << 1) | (i & 1);
                lanes[i] = source[src + index];
            }
            const auto result = std::bit_cast<std::array<uint64_t,4>>(lanes);
            for (unsigned i = 0; i < result.size(); ++i) seed[i] = result[i];
            seed[12] |= seed[12] << 32;
            if (std::bit_cast<State>(right) != seed) throw std::runtime_error(label + " bits or MXCSR");
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
