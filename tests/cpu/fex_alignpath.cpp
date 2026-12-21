#include "ps5/cpu.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x180000, stack = code + 8192;
constexpr uint64_t data = 0x100004000, extent = 16384, end = data + extent;

auto state(const Exit& e) {
    const auto& r = e.state;
    return std::tie(e.reason, e.detail, e.trap_pc, e.fault_address, r.rip, r.rsp, r.fs,
                    r.rax, r.rdi, r.r11, r.rsi, r.rdx, r.rcx, r.r8, r.r9, r.rbp);
}

enum Form { load, store, adc, roundtrip };

std::vector<uint8_t> program(unsigned width, Form form) {
    std::vector<uint8_t> bytes{0x83,0xfa,1}; // cmp edx,1 supplies both carry states
    auto prefix = [&] { if (width != 4) bytes.push_back(width == 2 ? 0x66 : 0x48); };
    prefix();
    if (form == load) bytes.insert(bytes.end(), {0x8b,0x07}); // mov ax/eax/rax,[rdi]
    else if (form == adc) bytes.insert(bytes.end(), {0x83,0x17,0xff}); // adc [rdi],-1
    else bytes.insert(bytes.end(), {0x89,0x07}); // mov [rdi],ax/eax/rax
    if (form == roundtrip) {
        prefix();
        bytes.insert(bytes.end(), {0x8b,0x0f}); // read back into cx/ecx/rcx
    }
    bytes.insert(bytes.end(), {0xcc,0x9c,0x5a,0xcc}); // observe flags after the profile interval
    return bytes;
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code,4096,5);
        cpu->map(stack-4096,4096,6);
        cpu->map(data,extent,6);
    }
    unsigned seq = 0;
    uint64_t pc = code;
    for (unsigned width : {2,4,8}) {
        for (Form form : {load,store,adc,roundtrip}) {
            const auto bytes = program(width,form);
            for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc,bytes);
            // Reuse each translation for every alignment. A load destination
            // may share its host register with a dead address temporary.
            auto probe = [&](unsigned index, uint64_t addr, bool readonly = false) {
                const bool denied = readonly && form != load;
                const bool fault = denied || addr + width > end;
                const auto begin = addr + 12 <= end ? addr - 4 : end - 16;
                std::array<uint8_t,16> seed{};
                for (unsigned i = 0; i < seed.size(); ++i) seed[i] = uint8_t(0x81 + 17*i);
                for (auto* cpu : {ref.get(), trial.get()}) {
                    cpu->write(begin,seed);
                    if (readonly) cpu->protect_data(data,extent,4);
                }
                const Registers input{.rip=pc, .rsp=stack, .rax=0x0123456789abcdefULL,
                                      .rdi=addr, .rdx=index & 1u, .rcx=0xfeedface01234567ULL};
                const auto a = ref->create(input), b = trial->create(input);
                auto compare = [&] {
                    const auto deadline = std::chrono::steady_clock::now() + 3s;
                    auto x = ref->run(a,64,deadline), y = trial->run(b,64,deadline);
                    if (state(x) != state(y)) throw std::runtime_error("ordered access state or exit");
                    return x;
                };
                std::fprintf(stderr, "ALIGN_CASE %u %u %u %u\n",seq,width,unsigned(form),index);
                trial->profile_frame(seq++);
                const auto e = compare();
                trial->profile_frame(seq++);
                if (fault) {
                    if (e.reason != Reason::fault || e.state.rip != pc + 3 || e.state.rax != input.rax)
                        throw std::runtime_error("ordered access fault prefix");
                } else {
                    if (e.reason != Reason::service || e.trap_pc != pc + bytes.size() - 4 ||
                        compare().reason != Reason::service) throw std::runtime_error("ordered access flags");
                }
                decltype(seed) left{}, right{};
                ref->read(begin,left);
                trial->read(begin,right);
                if (left != right) throw std::runtime_error("ordered access RAM differential");
                for (unsigned i = 0; i < seed.size(); ++i) {
                    if ((denied || form == load || begin+i < addr || begin+i >= addr+width) && right[i] != seed[i])
                        throw std::runtime_error("ordered access extent or permission");
                }
                if (readonly) for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data,extent,6);
            };
            for (unsigned offset = 0; offset < width; ++offset) probe(offset,data + 64 + offset);
            probe(width, data + 127);              // cache line crossing
            probe(width+1, data + 4096 - width);   // last complete word
            probe(width+2, data + 4095);           // two mapped pages
            probe(width+3, end - 1);               // second page missing
            probe(width+4, data + 64, true);
            probe(width+5, data + 65, true);
            probe(width+6, data + 64);             // RW restored
            pc += 32;
        }
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
