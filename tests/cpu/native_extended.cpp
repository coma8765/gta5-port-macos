// Compare real dispatcher entries with checked execution, including both AVX banks.
#include "arm_native.hpp"
#include "native_reference.hpp"
#include <cstdio>
#include <random>
#include <string_view>

using namespace ps5::cpu;
using namespace native_reference;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, end = data + 4096;
struct Entry {
    std::string_view op;
    uint64_t pc;
    unsigned width, length;
    bool relative, store;
    uint8_t bytes[16];
};
constexpr Entry entries[] = {
#include "native_extended_image.hpp"
};
struct State {
    uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{}, pc{};
    uint32_t flags{}, mxcsr{0x1f80};
    std::array<uint8_t,4096> page{};
    bool operator==(const State&) const = default;
};

void reference(Memory& mem, const Entry& e, State& s) {
    auto* u = mem.u;
    check(uc_mem_write(u,data,s.page.data(),s.page.size()));
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&s.flags));
    check(uc_reg_write(u,UC_X86_REG_MXCSR,&s.mxcsr));
    for (unsigned i=0; i<16; ++i) {
        uint64_t v[]{s.lo[i][0],s.lo[i][1],s.hi[i][0],s.hi[i][1]};
        check(uc_reg_write(u,UC_X86_REG_YMM0+i,v));
        check(uc_reg_write(u,regs[i],&s.r[i]));
    }
    if (!mem.execute(e.pc,e.length,s.pc)) throw std::runtime_error("reference refused");
    for (unsigned i=0; i<16; ++i) {
        uint64_t v[4];
        check(uc_reg_read(u,UC_X86_REG_YMM0+i,v));
        check(uc_reg_read(u,regs[i],&s.r[i]));
        std::memcpy(s.lo[i],v,16);
        std::memcpy(s.hi[i],v+2,16);
    }
    check(uc_reg_read(u,UC_X86_REG_EFLAGS,&s.flags));
    check(uc_reg_read(u,UC_X86_REG_MXCSR,&s.mxcsr));
    check(uc_mem_read(u,data,s.page.data(),s.page.size()));
}
}

int main() try {
    uc_engine* u{};
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&u));
    check(uc_mem_map(u,code,4096,5));
    check(uc_mem_map(u,data,4096,3));
    Memory mem{u,data,4096};
    FexMemory memory;
    auto* text = memory.map(code,4096,5);
    auto* page = memory.map(data,4096,6);
    for (auto& e : entries) std::memcpy(text+(e.pc-code-3),e.bytes,sizeof(e.bytes));
    check(uc_mem_write(u,code,text,4096));
    arm_native::Dispatcher dispatch;
    std::mt19937_64 rng(1116);
    unsigned accepted=0, refused=0;
    for (auto& e : entries) {
        auto block = dispatch.lookup(e.pc);
        if (!block || dispatch.lookup(e.pc+e.length)) throw std::runtime_error("entry or UD2");
        for (unsigned k=0; k<32; ++k) {
            State s;
            s.pc = e.pc;
            s.flags = 2 | (rng() & 0x8d4) | (k & 1);
            for (auto& r : s.r) r = rng();
            for (auto& v : s.lo) for (auto& x : v) x = rng();
            for (auto& v : s.hi) for (auto& x : v) x = rng();
            for (auto& b : s.page) b = rng();
            constexpr uint64_t edges[]{0,1,31,32,33,63,64,65,255,256,1ULL<<31,UINT64_MAX,1ULL<<63,INT64_MAX};
            if (k < std::size(edges)) {
                s.r[1] = edges[k];
                s.r[2] = edges[k];
                if (e.op == "mul") s.r[0] = edges[k];
                if (e.op == "bzhi") s.r[1] = UINT64_MAX;
            }
            if (!k) {
                const int16_t words[]{-32768,-129,-128,-1,0,127,128,32767};
                const int16_t right[]{-32768,0,1,127,128,254,255,256};
                std::memcpy(s.lo[1],words,16);
                std::memcpy(s.lo[2],right,16);
                s.hi[2][1] = s.hi[1][1];
            }
            // Last legal operand, then crossing and inaccessible addresses.
            s.r[7] = end-e.width + (k == 28 ? 1 : k == 29 ? e.width : 0);
            const bool atomic = e.op == "lock cmpxchg" || e.op == "xchg";
            const bool aligned = e.op == "vmovdqa" || e.op == "vmovaps" || e.op == "vmovapd";
            if (e.op == "lock cmpxchg" && k%2 == 0 && k != 30) {
                // Unicorn clears high RAX even on success. Cover the high
                // bits independently in test_native_integer.
                if (e.width == 4) s.r[0] = uint32_t(s.r[0]);
                std::memcpy(s.page.data()+4096-e.width,&s.r[0],e.width);
            }
            if (e.op == "inc" || e.op == "dec") {
                const auto sign = 1ULL << (8*e.width-1);
                const uint64_t values[]{0,1,15,16,sign-1,sign,UINT64_MAX};
                std::memcpy(s.page.data()+4096-e.width,&values[(k/2)%7],e.width);
            }
            // For YMM, 16-byte alignment alone is insufficient.
            const bool misaligned = k == 27 && e.width && (atomic || aligned);
            if (misaligned) s.r[7] -= e.width == 32 ? 16 : 1;
            uint8_t cancel = k == 31;
            bool decline = cancel || misaligned || (e.width && !e.relative && (k == 28 || k == 29));
            if (e.op == "vsubpd" || e.op == "vhaddpd") {
                constexpr uint64_t values[]{0,1ULL<<63,0x7ff0000000000000,0xfff0000000000000,
                    0x7ff8123456789abc,0x7ff0000000000001,1,0x7fefffffffffffff};
                if (k < std::size(values)) {
                    s.lo[1][0] = values[k];
                    s.lo[1][1] = s.lo[2][0] = values[(k+1)%std::size(values)];
                    s.lo[2][1] = values[k];
                    std::memcpy(s.page.data()+4080,s.lo[2],16);
                    s.mxcsr |= 4;
                }
                constexpr uint32_t modes[]{0x3f80,0x1f00,0x1fc0,0x9f80};
                if (k >= 20 && k < 24) {
                    s.mxcsr = modes[k-20];
                    decline = true;
                }
            }
            if (e.op == "div") {
                const uint64_t divisor = k == 0 ? 0 : rng() | 1;
                s.r[1] = divisor;
                if (e.width) std::memcpy(s.page.data()+4088,&divisor,8);
                s.r[2] = k == 1 ? divisor : divisor/2;
                decline |= s.r[2] >= divisor;
            }
            std::memcpy(page,s.page.data(),4096);
            if (k == 30 && e.width) {
                // Retire BSWAP RBX, refuse the protected access and resume
                // at the second instruction after restoring permissions.
                memory.protect(data,4096,e.store ? 4 : FexMemory::gpu_only);
                State prefix = s;
                prefix.r[3] = __builtin_bswap64(s.r[3]);
                s.pc -= 3;
                uint16_t dirty{};
                auto n = dispatch.execute(dispatch.lookup(s.pc),memory,s.r,s.lo,s.hi,
                                          s.mxcsr,dirty,s.flags,s.pc,2,0,0,cancel);
                memory.protect(data,4096,6);
                std::memcpy(s.page.data(),page,4096);
                if (n != 1 || s != prefix || dirty) throw std::runtime_error("imprecise restart");
                ++refused;
            }
            State expected = s;
            if (!decline) reference(mem,e,expected);
            uint16_t dirty{};
            auto n = dispatch.execute(block,memory,s.r,s.lo,s.hi,s.mxcsr,dirty,s.flags,s.pc,1,0,0,cancel);
            std::memcpy(s.page.data(),page,4096);
            if (n != unsigned(!decline) || s != expected || (decline && dirty)) {
                std::fprintf(stderr,"%s case %u retired %llu flags %x/%x\n",e.op.data(),k,n,s.flags,expected.flags);
                return 1;
            }
            ++(decline ? refused : accepted);
        }
    }
    check(uc_close(u));
    std::printf("entries=%zu checked=%u refused=%u\n",std::size(entries),accepted,refused);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
