// A real checked handoff and a native RAM cycle. Neither can enter C9.
#include "cpu/cold_trace.hpp"
#include "ps5/cpu.hpp"
#include <bit>
#include <cstdio>
#include <string_view>

using namespace ps5::cpu;
namespace {
struct Sink final : cold::Trace {
    void interval(const char*, uint64_t, uint64_t) override {}
    void miss(uint64_t, const char*, uint64_t) override {}
};
constexpr uint64_t code=0x180000, data=code+16384;
constexpr auto forever=std::chrono::steady_clock::time_point::max();

// ADD ESI,EDX / SUB ECX,1 / JNZ back. The source is either preset or
// loaded from ordinary writable RAM. LAHF writes AH outside that chain.
constexpr uint8_t ram[]{0x8b,0x17,0x01,0xd6,0x83,0xe9,1,0x75,0xf7,0xcc};
constexpr uint8_t checked[]{0x8b,0x17,0x9f,0x01,0xd6,0x83,0xe9,1,0x75,0xf6,0xcc};
constexpr uint8_t vector[]{0xc5,0xf8,0x57,0xc0,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
constexpr uint8_t multi[]{0x8b,0x17,0x8b,0x17,0x01,0xd6,0x83,0xe9,1,0x75,0xf5,0xcc};
constexpr uint8_t ja[]{0x01,0xd6,0x83,0xe9,1,0x77,0xf9,0xcc};
constexpr uint8_t count[]{0x01,0xd6,0x83,0xe9,1,0x75,0xf9,0xcc};
constexpr uint8_t flags[]{0x83,0xe9,1,0x75,0xfe}; // JNZ reads ZF defined outside its own leaf.

struct Guest {
    Engine& cpu;
    unsigned thread;
    explicit Guest(Engine& cpu) : cpu(cpu) {
        cpu.map(code,4096,5);
        cpu.map(data,16384,6);
        cpu.write(data,std::array<uint8_t,4>{3});
        thread=cpu.create({.rip=code});
    }
    auto run(std::span<const uint8_t> image, unsigned rounds, bool load) {
        if (load) cpu.write(code,image); // Same address, new executable generation.
        cpu.reset_thread(thread,{.rip=code,.rdi=data,.rdx=3,.rcx=rounds});
        const bool spin=image.data()==flags;
        auto e=cpu.run(thread,spin?258:2048,forever);
        if (spin) {
            if (e.reason!=Reason::budget || e.state.rip!=code+3 || e.state.rcx!=1)
                throw std::runtime_error("live flag budget");
        } else if (e.reason!=Reason::service || e.trap_pc!=code+image.size()-1 ||
                   e.state.rsi!=3*rounds || e.state.rcx)
            throw std::runtime_error("arithmetic cycle");
        return std::bit_cast<std::array<uint64_t,12>>(e.state);
    }
};
}

int main(int argc, char** argv) try {
    Sink sink;
    if (argc==2 && std::string_view(argv[1])=="--trace") cold::observer=&sink;
    auto oracle=unicorn(), candidate=fexcore();
    Guest a(*oracle), b(*candidate);
    unsigned frame{};
    auto compare=[&](std::span<const uint8_t> image, unsigned rounds=257, bool load=true) {
        if (a.run(image,rounds,load)!=b.run(image,rounds,load))
            throw std::runtime_error("state mismatch");
        candidate->profile_frame(++frame);
    };
    compare(ram);
    compare(checked);
    compare(vector);
    compare(multi);
    compare(ja);
    compare(flags,2);
    compare(count,64);
    compare(count,2,false); // The 64th taken edge queues exactly one job.
    cold::observer=nullptr;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return std::string_view(e.what())=="unicorn_host_cache_unavailable"?77:1;
}
