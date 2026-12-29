// Compare budget cuts, denied elements and retries against checked x86.
#include "arm_native.hpp"
#include "native_reference.hpp"
#include <cstdio>
#include <string_view>

using namespace ps5::cpu;
using namespace native_reference;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, page = 4096;
struct Entry {
    std::string_view op;
    uint64_t pc;
    unsigned length, width;
    uint8_t bytes[8];
};
constexpr Entry entries[] = {
#include "native_strings_image.hpp"
};
}

int main() try {
    FexMemory memory;
    auto* text = memory.map(code,page,5);
    auto* bytes = memory.map(data,3*page,6);
    for (auto& e : entries) std::memcpy(text+(e.pc-code-1),e.bytes,sizeof(e.bytes));
    arm_native::Dispatcher dispatch;
    uc_engine* u{};
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&u));
    check(uc_mem_map(u,code,page,5));
    check(uc_mem_write(u,code,text,page));
    check(uc_mem_map(u,data,3*page,3));
    enum Case { empty, source, destination, mismatch };
    for (auto& e : entries) for (bool backwards : {false,true})
    for (auto test : {empty,source,destination,mismatch}) {
        const bool compare = e.op.starts_with("repe cmps");
        if ((test == mismatch && !compare) || (test == source && e.op.starts_with("rep stos"))) continue;
        const auto boundary = data + (backwards ? page : 2*page);
        const auto guard = backwards ? data : boundary;
        // Enter the CLD + REP graph for forward runs and REP directly for reverse runs.
        const unsigned prefix = !backwards;
        uint64_t pc = e.pc-prefix;
        uint64_t r[16]{0x123456789abcdef0,3};
        r[6] = data+page+128;
        r[7] = data+page+256;
        std::memset(bytes,0,3*page);
        if (test == empty) {
            r[1] = 0;
            r[6] = r[7] = UINT64_MAX;
        } else if (test == mismatch) {
            // Match once, then exercise signed overflow or a borrow.
            const int step = backwards ? -int(e.width) : int(e.width);
            if (!backwards) bytes[r[6]-data+step+e.width-1] = 0x80;
            bytes[r[7]-data+step] = 1;
        } else {
            r[test == source ? 6 : 7] = backwards ? boundary : boundary-e.width;
            if (e.op == "rep movsq") std::memset(bytes+(r[6]-data)-16,0x37,40);
        }
        uint32_t flags = 0xc97, mxcsr = 0x1f80;
        check(uc_mem_write(u,data,bytes,3*page));
        check(uc_reg_write(u,UC_X86_REG_EFLAGS,&flags));
        for (unsigned j=0; j<16; ++j) check(uc_reg_write(u,regs[j],&r[j]));
        auto run = [&](unsigned budget, unsigned retired, uc_err fault = UC_ERR_OK) {
            auto result = uc_emu_start(u,pc,e.pc+e.length,0,budget);
            uint64_t next{}, expected[16]{};
            uint32_t status{};
            uint8_t copy[3*page], lo[256]{}, hi[256]{}, cancel{};
            uint16_t dirty{};
            check(uc_reg_read(u,UC_X86_REG_RIP,&next));
            check(uc_reg_read(u,UC_X86_REG_EFLAGS,&status));
            for (unsigned j=0; j<16; ++j) check(uc_reg_read(u,regs[j],&expected[j]));
            check(uc_mem_read(u,data,copy,sizeof(copy)));
            auto n = dispatch.execute(dispatch.lookup(pc),memory,r,lo,hi,mxcsr,dirty,flags,pc,budget,0,0,cancel);
            if (result != fault || n != retired || pc != next || flags != status || dirty ||
                std::memcmp(expected,r,sizeof(r)) || std::memcmp(copy,bytes,sizeof(copy))) {
                std::fprintf(stderr,"%s DF=%d case=%d budget=%u retired=%llu flags=%x/%x\n",
                             e.op.data(),backwards,test,budget,n,flags,status);
                throw std::runtime_error("string restart mismatch");
            }
        };
        if (test == empty) run(2,prefix+1);
        else if (test == mismatch) run(4,prefix+2);
        else {
            memory.protect(guard,page,FexMemory::gpu_only);
            check(uc_mem_protect(u,guard,page,UC_PROT_NONE));
            run(4,prefix+1,compare || test == source ? UC_ERR_READ_PROT : UC_ERR_WRITE_PROT);
            memory.protect(guard,page,6);
            check(uc_mem_protect(u,guard,page,3));
            run(2,2); // Retry exactly the denied element and finish the data.
            run(1,1); // RCX is zero, so only RIP advances.
        }
    }
    check(uc_close(u));
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
