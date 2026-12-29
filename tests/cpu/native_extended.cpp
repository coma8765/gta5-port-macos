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
    bool relative, store, legacy, transfer;
    unsigned scale;
    int mask;
    uint8_t bytes[16];
    unsigned mask_stride() const { return op == "vpmaskmovq" || op == "vmaskmovpd" ? 8 : 4; }
    bool masked_dwords() const { return mask >= 0 && !store && width == 32 && mask_stride() == 4; }
    bool rounded() const { return op == "vcvtss2si" || op == "vcvtps2dq"; }
    bool scoped() const { return rounded() || op.starts_with("vcmp") || op == "vmaxsd" || op == "vcomiss"; }
};
constexpr Entry entries[] = {
#include "native_extended_image.hpp"
};
constexpr auto code_size = (std::size(entries) * sizeof(Entry::bytes) + 4095) / 4096 * 4096;
static_assert(code + code_size <= data);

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

// Independently check the last legal memory operand, including every byte
// preceding a store. The immediate follows the three-byte BSWAP prefix.
void check_transfer(const Entry& e, const State& before, const State& after) {
    if (e.op == "vbroadcastf128") {
        const auto* src = before.page.data() + before.page.size() - 16;
        if (std::memcmp(after.lo[2],src,16) || std::memcmp(after.hi[2],src,16))
            throw std::runtime_error("VBROADCASTF128 banks");
    } else if (e.store) {
        auto bytes = before.page;
        if (e.op == "vmovhpd") {
            std::memcpy(bytes.data()+bytes.size()-8,&before.lo[2][1],8);
        } else {
            const bool high = e.bytes[3+e.length-1] & 1;
            std::memcpy(bytes.data()+bytes.size()-16,high ? before.hi[2] : before.lo[2],16);
        }
        if (after.page != bytes) throw std::runtime_error("wrong store width or lane");
    }
}

// Two readable pages, separated from the usual unmapped edge by a hole.
// Each dword has a distinct label, including in the high 128-bit half.
constexpr uint64_t split = end + 2*4096 - 16;
constexpr uint32_t labels[]{1,2,3,4,5,6,7,8};
constexpr unsigned masks[]{0,0xa5,0xff};

// The mask may alias YMM2. Include a late fault after a legal lane.
std::optional<uint64_t> mask_boundary(State& s, const Entry& e, unsigned k) {
    const unsigned stride = e.mask_stride();
    auto enable = [&](unsigned offset) {
        auto* bank = offset < 16 ? s.lo[e.mask] : s.hi[e.mask];
        reinterpret_cast<uint8_t*>(bank)[offset % 16 + stride - 1] |= 0x80;
    };
    if (k < (e.masked_dwords() ? 19u : 23u)) return {};
    // Set every bit except the sign bit in each inactive lane.
    const uint64_t inactive = stride == 8 ? INT64_MAX : 0x7fffffff7fffffffULL;
    for (auto* bank : {s.lo[e.mask], s.hi[e.mask]}) bank[0] = bank[1] = inactive;
    if (k < 22) {
        s.r[7] = split;
        for (unsigned i=0; i<8; ++i)
            if (masks[k-19] & (1u << i)) enable(i*4);
    } else if (k == 22) {
        s.r[7] = end - 16; // all off across an unmapped page
    } else if (k == 23) {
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
    check(uc_mem_map(u,code,code_size,5));
    check(uc_mem_map(u,data,4096,3));
    Memory mem{u,data,4096};
    FexMemory memory;
    auto* text = memory.map(code,code_size,5);
    auto* page = memory.map(data,4096,6);
    auto* pair = memory.map(end+4096,8192,4);
    std::memcpy(pair+4096-16,labels,sizeof(labels));
    check(uc_mem_map(u,end+4096,8192,UC_PROT_READ));
    check(uc_mem_write(u,split,labels,sizeof(labels)));
    for (auto& e : entries) std::memcpy(text+(e.pc-code-3),e.bytes,sizeof(e.bytes));
    check(uc_mem_write(u,code,text,code_size));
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
            // The hint uses the same indexed address as an ordinary byte read,
            // but it must also retire when the target is beyond the mapping.
            const bool hint = e.op == "prefetchnta";
            const bool access = e.width && !hint;
            const bool streaming = e.op.starts_with("vmovnt");
            const bool masked = e.mask >= 0;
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
            const bool unaligned = k == 27 && e.width > 1 && (needs_alignment || e.legacy || fma || compare || e.transfer);
            if (unaligned) s.r[7] -= needs_alignment && e.width == 32 ? 16 : 1;
            uint8_t cancel = k == 31;
            const bool beyond = access && !e.relative && (k == 28 || k == 29);
            bool decline = cancel || (unaligned && needs_alignment) || beyond;
            std::optional<uint64_t> fault;
            if (masked) fault = mask_boundary(s,e,k);
            if (e.scale) {
                // Reach the same boundary at every SIB scale. Omitting the
                // index would turn a crossing access into a legal one.
                s.r[8] = 4;
                s.r[7] -= 2*e.scale;
            }
            if (streaming && decline && !cancel) fault = s.r[7];
            // Checked reads retain each family's split-fault contract. The
            // denied instruction must leave both vector banks and RIP intact.
            if (e.op.starts_with("vaes") && !vex128::available) decline = true;
            else if (beyond) {
                // A zero DPPS product mask still requires the entire memory operand.
                if (e.op == "vdpps" || e.op == "vmulpd" || e.op == "vdivpd" || e.op == "vaddsubps" ||
                    e.op == "vhaddps" || fma || e.op == "vmovhpd" || e.op == "vunpckhps" || e.op == "vcvtdq2ps" ||
                    e.rounded() || e.op == "vcvtdq2pd" || e.op == "vcvtps2ph" || e.op == "vcvtph2ps" ||
                    e.op.starts_with("vtest") || e.op == "vcomiss" ||
                    e.op.starts_with("vaes") || e.op == "vpmullw" || e.op == "vpabsd" ||
                    e.op == "vpmulhuw" || e.op == "vpmaddubsw" || e.op == "vphaddw" || e.op == "vphsubd" ||
                    e.op == "vhsubps" || e.op.starts_with("vsqrt") || e.op.starts_with("vround") ||
                    e.op == "vcvtss2sd" || e.op == "vrcpss" || e.op == "vrsqrtss" ||
                    e.op == "vpsubusb" || e.op == "vpsubusw" || e.op == "vpaddusb" ||
                    e.op == "vpavgw" || e.op == "vphminposuw")
                    fault = end;
                else if (e.scoped() || compare || e.transfer || e.op == "vptest" ||
                    e.op == "vpackuswb" || e.op == "vpackssdw" || e.op == "vpsignb" ||
                    e.op == "vrcpps" || e.op == "vrsqrtps" ||
                         e.op.starts_with("vpmov") || e.op == "vpaddq" || e.op == "vpmulld" ||
                         e.op == "vpsrlvq" || e.op == "vpsravd" || e.op == "vpsrlq")
                    fault = address;
            }
            decline |= fault.has_value();
            bool mode_exit = false;
            if (e.rounded()) s.mxcsr |= (k & 3) << 13;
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
            if (k == 30 && access) {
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
            if (e.transfer && !k) check_transfer(e,s,expected);
            if (decline && expected != s) throw std::runtime_error("checked exit published a partial result");
            uint16_t dirty{};
            auto n = dispatch.execute(block,memory,s.r,s.lo,s.hi,s.mxcsr,dirty,s.flags,s.pc,1,0,0,cancel,
                                      e.scoped(),false,nullptr,nullptr,s.fs);
            if (!decline && e.op == "div") expected.flags ^= (expected.flags ^ s.flags) & 0x8d5;
            if (!decline && e.op == "lock or") expected.flags ^= (expected.flags ^ s.flags) & 0x10; // undefined AF
            std::memcpy(s.page.data(),page,4096);
            const bool wrong_dirty = ((atomic || hint) && dirty) ||
                ((fma || compare) && dirty != (decline ? 0 : 1)) ||
                ((masked || streaming || e.legacy || e.transfer) && dirty != (!decline && !e.store ? 1u << 2 : 0));
            if (n != unsigned(!decline) || s != expected || (decline && dirty) || wrong_dirty) {
                std::fprintf(stderr,"%s case %u retired %llu flags %x/%x\n",e.op.data(),k,n,s.flags,expected.flags);
                return 1;
            }
            if (e.legacy && ((k==28 && !needs_alignment) || k==29 || k==30))
                legacy_fault(u,e.pc,s.r[7],data,e.store,k==30);
            if (e.masked_dwords() && k >= 19 && k <= 23) {
                const unsigned enabled = k < 22 ? masks[k-19] : 0;
                uint32_t lanes[8];
                std::memcpy(lanes,s.lo[2],16);
                std::memcpy(lanes+4,s.hi[2],16);
                for (unsigned i=0; i<8; ++i)
                    if (lanes[i] != ((enabled >> i & 1) ? labels[i] : 0))
                        throw std::runtime_error("masked load lane or inactive zero");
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
