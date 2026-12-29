#include "cpu/cold_forms.hpp"
#include "experiments/live/cold_report.hpp"
#include "ps5/cpu.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>

using namespace ps5::cpu;
namespace {
struct Case {
    std::string_view name;
    std::array<uint8_t,10> code;
};
constexpr Case cases[]{
    {"native",{0x90,0xcc}},                    // NOP, no checked bridge
    {"unpack",{0xc5,0xf0,0x14,0xc2,0xcc}},   // VUNPCKLPS XMM0,XMM1,XMM2
    {"splat",{0xc4,0xe2,0x7d,0x58,0xc2,0xcc}}, // VPBROADCASTD YMM0,XMM2
    {"perm",{0xc4,0xe3,0x79,4,0xc2,0,0xcc}}, // VPERMILPS XMM0,XMM2,0
    {"aligned",{0xc5,0xfc,0x28,0x47,16,0xcc}}, // Misaligned VMOVAPS YMM0,[RDI+16]
    {"mov",   {0xc7,0xc0,0x34,0x12,0,0,0xcc}}, // MOV EAX,imm32
    {"test",  {0x84,0xc0,0xcc}},          // TEST AL,AL
    {"byte",  {0x80,0xc0,1,0xcc}},             // ADD AL,1
    {"prefix",{0x64,0x8b,7,0xcc}},             // MOV EAX,FS:[RDI]
    {"vex",   {0xc5,0xf2,0x58,0xc2,0xcc}},    // VADDSS XMM0,XMM1,XMM2
    {"wide",  {0xc5,0xf4,0x57,0xc2,0xcc}},    // VXORPS YMM0,YMM1,YMM2
    {"memory",{0x48,0x89,7,0xcc}},             // MOV [RDI],RAX on a read-only page
    {"sib",   {0x0b,4,0x07,0xcc}},            // OR EAX,[RDI+RAX]
    {"unknown",{0x9f,0xcc}},                   // LAHF
};
constexpr uint64_t code=0x19c0000, data=code+0x4000;
}

int main(int argc, char** argv) try {
    if (argc!=2 && argc!=3) return 1;
    const bool terminal=argc==3 && std::string_view(argv[2])=="terminal";
    const std::string_view name=argv[1];
    // Incomplete fetches must not guess operand widths or addressing.
    constexpr uint8_t truncated[]{0xc7,0xc0,1};
    constexpr uint8_t short_vex[]{0xc5,0xf2,0x58};
    constexpr uint8_t no_imm[]{0xc4,0xe3,0x79,4,0xc2};
    constexpr uint8_t unknown_map[]{0xc4,0xe4,0x79,4,0xc2};
    constexpr uint8_t shift[]{0xc4,0xe2,0xf9,0xf7,0x44,0x07,4};
    if (cold::classify(truncated).bits || cold::classify(short_vex).bits ||
        cold::classify(no_imm).bits || cold::classify(unknown_map).family!="vex_unknown" ||
        cold::classify(shift)!=cold::Form{"shlx",64,"sib"}) return 1;
    ps5::runtime::ColdReport observer;
    auto cpu=fexcore();
    if (!arm_native_active(*cpu)) return 77;
    enable_native_instruction_guard(*cpu);
    cpu->map(code,4096,5);
    cpu->map(data,4096,4);
    auto write=[&](std::string_view kind) {
        for (const auto& c:cases) if (c.name==kind) {
            cpu->write(code,c.code);
            return;
        }
        throw std::runtime_error("unknown fixture");
    };
    write(name=="rewrite"?"mov":name);
    Registers regs{.rip=code,.rdi=data};
    auto id=cpu->create(regs);
    auto run=[&](unsigned n, unsigned frame) {
        while (n--) {
            cpu->reset_thread(id,regs);
            auto e=cpu->run(id,32,std::chrono::steady_clock::time_point::max());
            if (name=="memory" || name=="aligned" ? e.reason!=Reason::fault || e.state.rip!=code
                              : e.reason!=Reason::service)
                throw std::runtime_error("unexpected fixture exit");
        }
        if (!terminal) cpu->profile_frame(frame);
    };
    run(1,1);
    if (terminal) return 0;
    run(2,1821);
    if (name=="rewrite") write("test");
    run(3,1940);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
