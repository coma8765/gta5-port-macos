#include "cpu/cold_trace.hpp"
#include "ps5/cpu.hpp"

#include <chrono>
#include <cstdio>
#include <pthread.h>
#include <stdexcept>

using namespace ps5::cpu;
namespace {
struct Sink final : cold::Trace {
    Sink() { cold::observer=this; }
    ~Sink() override { cold::observer=nullptr; }
    void interval(const char*, uint64_t, uint64_t) override {}
    void miss(uint64_t, const char*, uint64_t) override {}
};
}

int main() try {
#ifdef PS5_TEST_COLD_NO_JIT
    constexpr bool simulated=true;
#else
    constexpr bool simulated=false;
#endif
    Sink trace;
    const bool supported=pthread_jit_write_protect_supported_np()!=0;
    auto cpu=fexcore();
    const bool active=arm_native_active(*cpu);
    std::fprintf(stderr,"ARM_COLD_PROBE simulated=%d supported=%d active=%d\n",simulated,supported,active);
    if (active!=(supported && !simulated)) throw std::runtime_error("unexpected cold owner before guest entry");

    constexpr uint64_t base=0x1900000;
    constexpr uint8_t image[]{
        0x83,0xc0,1,  // add eax,1
        0x83,0xe9,1,  // sub ecx,1
        0x75,0xf8,    // jnz base
        0xcc          // service
    };
    cpu->map(base,4096,5);
    cpu->write(base,image);
    auto thread=cpu->create({.rip=base,.rcx=5});
    auto result=cpu->run(thread,64,std::chrono::steady_clock::time_point::max());
    if (result.reason!=Reason::service || result.trap_pc!=base+8 ||
        result.state.rip!=base+9 || result.state.rax!=5 || result.state.rcx)
        throw std::runtime_error("cold capability guest result");
    cpu->profile_frame(1);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
