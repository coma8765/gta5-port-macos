#include "ps5/cpu.hpp"
#include <array>
#include <chrono>
#include <stdexcept>
#include <tuple>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

int main() {
    constexpr uint64_t code = 0x180000, data = 0x200000, stack = 0x210000;
    auto ref = unicorn(), trial = fexcore();
    for (auto* cpu : {ref.get(), trial.get()}) {
        cpu->map(code, 4096, 5);
        cpu->map(data, 16384, 6);
        cpu->map(stack, 4096, 6);
    }
    unsigned frame = 0;
    for (unsigned cc = 0; cc < 16; ++cc) {
        auto pc = code + cc * 16;
        // CMP RDI,RSI and SETcc byte [R9+RDX*2+8], followed by a flags observer.
        std::array<uint8_t,13> bytes{0x48,0x39,0xf7,0x41,0x0f,uint8_t(0x90+cc),0x44,0x51,8,0xcc,0x9c,0x59,0xcc};
        for (auto* cpu : {ref.get(), trial.get()}) cpu->write(pc, bytes);
        unsigned outcomes = 0;
        for (unsigned i = 0; i < 5; ++i) {
            const bool fault = i == 4;
            std::array<uint8_t,3> initial{0xaa,0xaa,0xaa};
            for (auto* cpu : {ref.get(), trial.get()}) {
                cpu->write(data+4093, initial);
                if (fault) cpu->protect_data(data,16384,4);
            }
            Registers r{.rip=pc,.rsp=stack+4096,.rdi=i==3 ? 1ULL<<63 : uint64_t(i==2),
                        .rsi=uint64_t(i==1 || i==3),.rdx=1,.r9=data+4084};
            auto a = ref->create(r), b = trial->create(r);
            auto step = [&](Reason reason) {
                auto until = std::chrono::steady_clock::now()+3s;
                auto x=ref->run(a,64,until), y=trial->run(b,64,until);
                auto state=[](const Exit& e) {
                    return std::tie(e.reason,e.trap_pc,e.fault_address,e.state.rip,e.state.rsp,e.state.rcx);
                };
                if (x.reason!=reason || state(x)!=state(y)) throw std::runtime_error("SETcc flags or exit");
            };
            if (!fault) trial->profile_frame(frame++);
            step(fault ? Reason::fault : Reason::service);
            if (!fault) trial->profile_frame(frame++);
            std::array<uint8_t,3> x{},y{};
            ref->read(data+4093,x);
            trial->read(data+4093,y);
            if (x!=y || x[0]!=0xaa || x[2]!=0xaa || (fault ? x!=initial : x[1]>1))
                throw std::runtime_error("SETcc write width or protection");
            if (!fault) {
                outcomes |= 1u << x[1];
                step(Reason::service);
            } else {
                for (auto* cpu : {ref.get(), trial.get()}) cpu->protect_data(data,16384,6);
            }
        }
        if (outcomes!=3) throw std::runtime_error("SETcc missing outcome");
    }
}
