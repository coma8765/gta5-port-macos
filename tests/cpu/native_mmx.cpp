// Compare the physical x87 registers at native exits with a separate
// checked CPU. A nonzero TOP must not rotate MMX operands.
#include "arm_native.hpp"
#include "checked_x87.hpp"
#include "native_reference.hpp"
#include <cstdio>
#include <random>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;
using native_reference::check;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, end = data + 4096;
struct Entry {
    uint64_t pc;
    unsigned count, length, width;
    bool indexed, store, active;
    uint8_t bytes[16];
};
constexpr Entry entries[]{
#include "native_mmx_image.hpp"
};
struct Snapshot {
    X87Bank::Register fp[8]{};
    uint16_t status{}, tags{}, control{};
    bool operator==(const Snapshot&) const = default;
};
Snapshot read(uc_engine* u) {
    Snapshot s;
    for (int i=0; i<8; ++i) check(uc_reg_read(u,UC_X86_REG_FP0+i,&s.fp[i]));
    check(uc_reg_read(u,UC_X86_REG_FPSW,&s.status));
    check(uc_reg_read(u,UC_X86_REG_FPTAG,&s.tags));
    check(uc_reg_read(u,UC_X86_REG_FPCW,&s.control));
    return s;
}
}

int main() try {
    uc_engine *reference{}, *owner{};
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&reference));
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&owner));
    FexMemory memory;
    auto* text = memory.map(code,4096,5);
    auto* page = memory.map(data,4096,6);
    for (const auto& e : entries) std::memcpy(text+(e.pc-code),e.bytes,sizeof(e.bytes));
    const uint8_t transition[]{0x0f,0x77,0xd9,0xe8,0x0f,0x0b}; // EMMS, FLD1
    std::memcpy(text+4000,transition,sizeof(transition));
    for (auto* u : {reference,owner}) {
        check(uc_mem_map(u,code,4096,5));
        check(uc_mem_write(u,code,text,4096));
    }
    check(uc_mem_map(reference,data,4096,3));
    Dispatcher dispatch;
    X87Bank bank(owner,transfer_x87);
    std::mt19937_64 rng(1431);
    unsigned passed=0, refused=0;
    for (const auto& e : entries) {
        auto b = dispatch.lookup(e.pc);
        if (!b) throw std::runtime_error("absent MMX entry");
        for (unsigned k=0; k<16; ++k) {
            uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{};
            uint32_t mxcsr=0x1fa0, flags=0x8d7;
            uint64_t pc=e.pc;
            uint8_t cancel=k==15;
            uint16_t dirty{};
            const bool bad = e.width && (k==12 || k==13 || k==14);
            const bool inactive = e.active && k<4;
            const bool absent = k==11;
            const auto expected = cancel || absent || inactive ? 0u : bad ? e.count-1 : e.count;
            const auto address = k==13 ? end : end-e.width+(k==12)-(k==10);
            r[7]=address-(e.indexed ? 7 : 0);
            r[8]=3;
            for (unsigned i=0; i<8; ++i) {
                X87Bank::Register v{rng(),uint16_t(0x3ff0+i)};
                if (k==4) v.significand=i==1 ? 0x7f7f808080007fffULL : UINT64_MAX;
                for (auto* u : {reference,owner}) check(uc_reg_write(u,UC_X86_REG_FP0+i,&v));
            }
            const uint16_t status=(k<4 ? 0x5a21 : 0x4221), tags=k<4 ? 0xfffc : 0;
            for (auto* u : {reference,owner}) {
                check(uc_reg_write(u,UC_X86_REG_FPSW,&status));
                check(uc_reg_write(u,UC_X86_REG_FPTAG,&tags));
            }
            for (unsigned i=4080; i<4096; ++i) page[i]=rng();
            check(uc_mem_write(reference,end-16,page+4080,16));
            check(uc_reg_write(reference,UC_X86_REG_RDI,&r[7]));
            check(uc_reg_write(reference,UC_X86_REG_R8,&r[8]));
            check(uc_reg_write(reference,UC_X86_REG_EFLAGS,&flags));
            if (expected) check(uc_emu_start(reference,pc,0,0,expected));
            if (e.width && k==14) memory.protect(data,4096,e.store ? 4 : FexMemory::gpu_only);
            const auto n=dispatch.execute(b,memory,r,lo,hi,mxcsr,dirty,flags,pc,e.count,0,0,cancel,
                                          false,false,nullptr,absent ? nullptr : &bank);
            if (e.width && k==14) memory.protect(data,4096,6);
            uint8_t bytes[16];
            check(uc_mem_read(reference,end-16,bytes,16));
            const auto next=e.pc+(expected==e.count ? e.length : expected ? 3 : 0);
            if (n!=expected || pc!=next || dirty || flags!=0x8d7 || mxcsr!=0x1fa0 || bank.active ||
                read(owner)!=read(reference) || std::memcmp(bytes,page+4080,16)) {
                std::fprintf(stderr,"MMX entry %td case %u retired %llu/%u\n",&e-entries,k,n,expected);
                return 1;
            }
            if (bad) native_reference::legacy_fault(reference,pc,r[7],data,e.store,k==14);
            if (n==e.count) ++passed;
            else ++refused;
            if (k==5) {
                for (auto* u : {reference,owner}) check(uc_emu_start(u,code+4000,code+4004,0,2));
                if (read(owner)!=read(reference)) throw std::runtime_error("EMMS / FLD1 transition");
            }
        }
    }
    check(uc_close(reference));
    check(uc_close(owner));
    std::printf("entries=%zu completed=%u checked_exits=%u\n",std::size(entries),passed,refused);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
