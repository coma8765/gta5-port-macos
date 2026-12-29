// Compare real dispatcher entries with checked execution, including both AVX banks.
#include "arm_native.hpp"
#include "native_reference.hpp"
#include <cstdio>
#include <optional>
#include <random>
#include <string_view>
#include <utility>

using namespace ps5::cpu;
using namespace native_reference;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, end = data + 4096;
struct Entry {
    std::string_view op;
    uint64_t pc;
    unsigned width, length;
    bool relative, store, legacy, indexed;
    uint8_t bytes[16];
    bool scoped() const { return op.starts_with("vcmp") || op == "vmaxsd" || op == "vcomiss"; }
};
constexpr Entry entries[] = {
#include "native_extended_image.hpp"
};
struct State {
    uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{}, pc{}, fs{};
    uint32_t flags{}, mxcsr{0x1f80};
    std::array<uint8_t,4096> page{};
    bool operator==(const State&) const = default;
};

void reference(Memory& mem, const Entry& e, State& s, std::optional<uint64_t> fault, bool mode_exit) {
    auto* u = mem.u;
    check(uc_mem_write(u,data,s.page.data(),s.page.size()));
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&s.flags));
    check(uc_reg_write(u,UC_X86_REG_FS_BASE,&s.fs));
    check(uc_reg_write(u,UC_X86_REG_MXCSR,&s.mxcsr));
    for (unsigned i=0; i<16; ++i) {
        uint64_t v[]{s.lo[i][0],s.lo[i][1],s.hi[i][0],s.hi[i][1]};
        check(uc_reg_write(u,UC_X86_REG_YMM0+i,v));
        check(uc_reg_write(u,regs[i],&s.r[i]));
    }
    if (fault || mode_exit) {
        check(uc_reg_write(u,UC_X86_REG_RIP,&e.pc));
        const auto step = correct_vex(u,mem,e.pc,e.length,false,e.scoped() || e.op == "vcvtdq2ps");
        const std::string_view reason = step.detail ? step.detail : "";
        const bool misaligned = e.op.starts_with("vmovnt") && s.r[7] % e.width;
        const bool reported = mode_exit ? reason.ends_with("_mxcsr") :
                              misaligned ? reason.starts_with("unaligned_") :
                              reason == (e.store ? "write_unmapped" : "read_unmapped");
        if (step.next || step.fault != fault || !reported)
            throw std::runtime_error("incorrect checked vector fault");
        check(uc_reg_read(u,UC_X86_REG_RIP,&s.pc));
    } else if (e.legacy) {
        // Use Unicorn directly for legal SSE operands. It can also accept
        // misaligned packed inputs, so check those only as native refusals.
        check(uc_emu_start(u,e.pc,0,0,1));
        check(uc_reg_read(u,UC_X86_REG_RIP,&s.pc));
    } else if (!mem.execute(e.pc,e.length,s.pc,e.scoped())) throw std::runtime_error("reference refused");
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

// All masked fixtures use register 1 as the mask and register 2 as data.
// Check both unmapped edges, including a late fault after a legal lane.
std::optional<uint64_t> mask_boundary(State& s, const Entry& e, unsigned k) {
    const unsigned stride = e.op == "vpmaskmovq" ? 8 : 4;
    auto enable = [&](unsigned offset) {
        auto* bank = offset < 16 ? s.lo[1] : s.hi[1];
        reinterpret_cast<uint8_t*>(bank)[offset % 16 + stride - 1] |= 0x80;
    };
    if (k < 23) return {};
    // Set every bit except the sign bit in each inactive lane.
    const uint64_t inactive = stride == 8 ? INT64_MAX : 0x7fffffff7fffffffULL;
    for (auto* bank : {s.lo[1], s.hi[1]}) bank[0] = bank[1] = inactive;
    if (k == 23) {
        s.r[7] = end; // no active lanes, even the base is unmapped
    } else if (k == 24) {
        s.r[7] = end - stride;
        enable(0);
    } else if (k == 25) {
        s.r[7] = data - stride;
        enable(stride);
    } else if (k == 26 || k == 27) {
        s.r[7] = end - e.width / 2;
        enable(0);
        if (k == 27) {
            enable(e.width / 2);
            return end;
        }
    } else {
        for (unsigned offset = 0; offset < e.width; offset += stride) enable(offset);
        if (k == 28) return end + 1 - stride; // last active lane straddles the page
        if (k == 29) return end;
    }
    return {};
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
            const auto address = end-e.width + (k == 28 ? 1 : k == 29 ? e.width : 0);
            s.r[7] = address;
            const bool fma = e.op.starts_with("vfm") || e.op.starts_with("vfnm");
            if (e.op == "pop") s.r[4] = address;
            s.fs = address - 32; // FS:[32] follows the same boundary cases as [RDI].
            const bool compare = e.width && (e.op.starts_with("vcmp") || e.op.starts_with("vpcmp") ||
                                             e.op.starts_with("vpmin") || e.op.starts_with("vpmax"));
            if (e.indexed) {
                // [rdi + r8*2 - 4] reaches the boundary from four bytes
                // earlier. Ignoring the index makes case 28 legal.
                s.r[8] = 4;
                s.r[7] -= 4;
            }
            if (compare && e.width >= 16 && k < 2) {
                // Include equal lanes in both halves, +/-0, NaNs and signed
                // byte, word and dword boundaries in both operand orders.
                uint32_t a[]{0,0x7fc00001,0x80007fff,0x7fff8000,0x7fffffff,0x80000000,0xbf800000,0x3f800000};
                uint32_t b[]{0x80000000,0x7fc00001,0x7fff8000,0x80007fff,0x80000000,0x7fffffff,0x3f800000,0x3f800000};
                if (k) std::swap(a,b);
                std::memcpy(s.lo[1],a,16);
                std::memcpy(s.hi[1],a+4,16);
                std::memcpy(s.page.data()+4096-e.width,b,e.width);
            }
            const bool atomic = e.op.starts_with("lock ") || e.op == "xchg";
            const bool streaming = e.op.starts_with("vmovnt");
            const bool masked = e.op == "vmaskmovps" || e.op == "vpmaskmovd" || e.op == "vpmaskmovq";
            const bool needs_alignment = atomic || streaming || e.op == "vmovdqa" || e.op == "vmovaps" ||
                                         e.op == "vmovapd" || (e.legacy && e.width == 16 && e.op != "movdqu");
            if (e.op.starts_with("lock cmpxchg") && k%2 == 0 && k != 30) {
                // Unicorn clears high RAX even on success. Cover the high
                // bits independently in test_native_integer.
                if (e.width == 4) s.r[0] = uint32_t(s.r[0]);
                const uint64_t expected[]{s.r[0],s.r[2]};
                std::memcpy(s.page.data()+4096-e.width,expected,e.width);
            }
            if (e.op == "inc" || e.op == "dec" || e.op == "lock inc" || e.op == "lock dec") {
                const auto sign = 1ULL << (8*e.width-1);
                const uint64_t values[]{0,1,15,16,sign-1,sign,UINT64_MAX};
                std::memcpy(s.page.data()+4096-e.width,&values[(k/2)%7],e.width);
            }
            // Test unaligned addresses entirely inside RAM, independently
            // of page crossings. MOVDQU and narrow SSE operands must retire.
            const bool unaligned = k == 27 && e.width > 1 && (needs_alignment || e.legacy || fma || compare);
            if (unaligned) s.r[7] -= needs_alignment && e.width == 32 ? 16 : 1;
            uint8_t cancel = k == 31;
            bool decline = cancel || (unaligned && needs_alignment) ||
                           (e.width && !e.relative && (k == 28 || k == 29));
            std::optional<uint64_t> fault;
            if (masked) fault = mask_boundary(s,e,k);
            if (streaming && decline && !cancel) fault = s.r[7];
            // Checked reads retain each family's split-fault contract. The
            // denied instruction must leave both vector banks and RIP intact.
            if (e.op.starts_with("vaes") && !vex128::available) decline = true;
            else if (e.width && !e.relative && (k == 28 || k == 29)) {
                // A zero DPPS product mask still requires the entire memory operand.
                if (e.op == "vdpps" || e.op == "vmulpd" || e.op == "vdivpd" || e.op == "vaddsubps" ||
                    e.op == "vhaddps" || fma || e.op == "vcvtdq2ps" ||
                    e.op == "vcvtdq2pd" || e.op == "vcvtps2ph" || e.op == "vcvtph2ps" ||
                    e.op.starts_with("vtest") || e.op == "vcomiss" ||
                    e.op.starts_with("vaes") || e.op == "vpmullw" || e.op == "vpabsd" ||
                    e.op == "vpsubusw" || e.op == "vpaddusb" || e.op == "vpavgw" || e.op == "vphminposuw")
                    fault = end;
                else if (e.scoped() || compare || e.op == "vptest" ||
                         e.op.starts_with("vpmov") || e.op == "vpaddq" || e.op == "vpmulld" ||
                         e.op == "vpsrlvq" || e.op == "vpsravd" || e.op == "vpsrlq")
                    fault = address;
            }
            decline |= fault.has_value();
            bool mode_exit = false;
            if ((e.scoped() || fma) && k == 25) {
                s.mxcsr &= ~0x80u; // unmasked invalid must leave the entire instruction pending
                mode_exit = decline = true;
            }
            if (e.op == "vsubpd" || e.op == "vhaddpd" || e.op == "vmulpd" || e.op == "vdivpd" ||
                e.op == "vdpps" || e.op == "vaddsubps" || e.op == "vhaddps") {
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
                    mode_exit = decline = true;
                }
            }
            if (e.op == "div") {
                const uint64_t divisor = k == 0 ? 0 : (rng() | 1) & (e.width == 2 ? UINT16_MAX : UINT64_MAX);
                s.r[1] = divisor;
                if (e.width) std::memcpy(s.page.data()+4096-e.width,&divisor,e.width);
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
                                          s.mxcsr,dirty,s.flags,s.pc,2,0,0,cancel,e.scoped(),false,nullptr,nullptr,s.fs);
                memory.protect(data,4096,6);
                std::memcpy(s.page.data(),page,4096);
                if (n != 1 || s != prefix || dirty) throw std::runtime_error("imprecise restart");
                ++refused;
            }
            State expected = s;
            if (!decline || fault || mode_exit) reference(mem,e,expected,fault,mode_exit);
            if (decline && expected != s) throw std::runtime_error("checked exit published a partial result");
            uint16_t dirty{};
            auto n = dispatch.execute(block,memory,s.r,s.lo,s.hi,s.mxcsr,dirty,s.flags,s.pc,1,0,0,cancel,
                                      e.scoped(),false,nullptr,nullptr,s.fs);
            if (!decline && e.op == "div") expected.flags ^= (expected.flags ^ s.flags) & 0x8d5;
            std::memcpy(s.page.data(),page,4096);
            const bool wrong_dirty = ((fma || compare) && dirty != (decline ? 0 : 1)) ||
                ((masked || streaming || e.legacy) && dirty != (!decline && !e.store ? 1u << 2 : 0));
            if (n != unsigned(!decline) || s != expected || (decline && dirty) || wrong_dirty) {
                std::fprintf(stderr,"%s case %u retired %llu flags %x/%x\n",e.op.data(),k,n,s.flags,expected.flags);
                return 1;
            }
            if (e.legacy && ((k==28 && !needs_alignment) || k==29 || k==30))
                legacy_fault(u,e.pc,s.r[7],data,e.store,k==30);
            ++(decline ? refused : accepted);
        }
    }
    check(uc_close(u));
    std::printf("entries=%zu checked=%u refused=%u\n",std::size(entries),accepted,refused);
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
