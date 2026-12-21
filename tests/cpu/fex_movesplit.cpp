#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t boundary = 0x181000, data = 0x200000;
using Bytes = std::vector<uint8_t>;
auto state(const Exit& e) {
    return std::tuple{e.reason, e.detail, e.trap_pc, e.fault_address,
                      std::bit_cast<std::array<uint64_t,12>>(e.state)};
}
}

int main() try {
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        // Two independently owned immutable allocations, with unrelated
        // guest data allocated between them. Never assume host adjacency.
        cpu->map(boundary - 4096,4096,5);
        cpu->map(data,4096,6);
        cpu->map(boundary,4096,5);
        cpu->write(data + 1,Bytes{0xef,0xcd,0xab,0x89,0x67,0x45,0x23,0x01});
    }
    unsigned seq = 0;
    auto run = [&](const char* name, uint64_t pc, uint64_t expected, bool high,
                   unsigned budget, uint64_t stop, Reason reason, uint64_t rip,
                   uint64_t operand = data + 1) {
        Registers start{.rip=pc,.rax=0xfedcba9876543210,.rdi=operand,.r11=3,
                        .r8=data + 2,.r9=~0ULL};
        auto a = ref->create(start), b = trial->create(start);
        auto deadline = std::chrono::steady_clock::now() + 3s;
        auto x = ref->run(a,budget,deadline,stop);
        std::fprintf(stderr,"SPLIT_CASE %u %s\n",seq,name);
        trial->profile_frame(seq++);
        auto y = trial->run(b,budget,deadline,stop);
        trial->profile_frame(seq++);
        if (state(x) != state(y) || y.reason != reason || y.state.rip != rip ||
            (high ? y.state.r9 : y.state.rax) != expected)
            throw std::runtime_error("split MOV state, fault or budget");
    };
    auto install = [&](uint64_t page, const Bytes& op, unsigned first) {
        auto bytes = std::span(op);
        for (auto* cpu : {ref.get(), trial.get()}) {
            cpu->write(page-first,bytes.first(first));
            cpu->write(page,bytes.subspan(first));
            cpu->write(page+op.size()-first,Bytes{0xcc});
        }
    };
    auto exercise = [&](const Bytes& op, uint64_t expected, bool high=false) {
        for (unsigned first = 1; first < op.size(); ++first) {
            install(boundary,op,first);
            const auto pc = boundary-first, trap = pc+op.size();
            run("service",pc,expected,high,64,0,Reason::service,trap+1);
            run("budget",pc,expected,high,1,0,Reason::budget,trap);
            run("stop",pc,expected,high,64,trap,Reason::stopped,trap);
        }
    };
    exercise({0xb8,0x67,0x45,0x23,0x81},0x81234567);
    exercise({0x49,0xb9,1,2,3,4,5,6,7,8},0x0807060504030201,true);
    exercise({0x66,0x8b,0x07},0xfedcba987654cdef);
    exercise({0x8b,0x07},0x89abcdef);
    exercise({0x4d,0x8b,0xc8},data+2,true);
    exercise({0x4f,0x8b,0x8c,0x58,0xf9,0xff,0xff,0xff},0x0123456789abcdef,true);
    // The RIP base is after the complete guest instruction. Split the
    // displacement itself and keep the data on an independent mapping.
    for (unsigned first = 1; first < 7; ++first) {
        const auto pc = boundary - first;
        const auto disp = std::bit_cast<std::array<uint8_t,4>>(uint32_t(data + 1 - (pc + 7)));
        Bytes op{0x48,0x8b,0x05};
        op.insert(op.end(),disp.begin(),disp.end());
        install(boundary,op,first);
        run("rip",pc,0x0123456789abcdef,false,64,0,Reason::service,pc+8);
    }

    // Replace only the second page of a cached translation.
    install(boundary,{0xb8,1,0,0,0},1);
    run("rewrite",boundary-1,1,false,64,0,Reason::service,boundary+5);
    for (auto* cpu : {ref.get(),trial.get()}) cpu->write(boundary,Bytes{2});
    run("rewrite",boundary-1,2,false,64,0,Reason::service,boundary+5);

    install(boundary,{0x8b,0x07},1);
    run("data_fault",boundary-1,0xfedcba9876543210,false,64,0,Reason::fault,boundary-1,data+4096);
    // A non-MOV must still use the original unsupported-instruction boundary.
    install(boundary,{0x83,0xc0,1},1);
    run("nonmov",boundary-1,0x76543211,false,64,0,Reason::service,boundary+3);
    for (unsigned permission : {0u,4u,7u}) {
        const uint64_t page = boundary + (permission+1)*16384;
        for (auto* cpu : {ref.get(),trial.get()}) {
            cpu->map(page-4096,4096,5);
            cpu->write(page-1,Bytes{0xb8});
            if (permission) {
                cpu->map(page,4096,permission);
                cpu->write(page,Bytes{3,0,0,0,0xcc});
            }
        }
        if (permission == 7)
            run("mutable",page-1,3,false,64,0,Reason::service,page+5);
        else
            run("fetch_fault",page-1,0xfedcba9876543210,false,64,0,Reason::fault,page-1);
    }
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
