// Differentially execute generated instruction bodies against the project
// Unicorn frontend, including its VEX corrections and SSE delegation.
#include "arm_fp.hpp"
#include "arm_moves.hpp"
#include "arm_masked.hpp"
#include "arm_sse_moves.hpp"
#include "arm_sse_packed.hpp"
#include "arm_sse_scalar.hpp"
#include "native_insertq.hpp"
#include "guest_integer.hpp"
#include "native_reference.hpp"
#include "native_string.hpp"
#include <cstdio>
#include <initializer_list>
#include <random>
#include <stdexcept>
#include <string_view>
#include <utility>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;
using integer::mask;
using integer::sext;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000;
constexpr uint64_t code_size = 128 * 1024;
using namespace native_reference;
struct State {
    uint64_t lo[16][2]{}, hi[16][2]{}, r[16]{};
    uint32_t flags{}, mxcsr{};
    uint64_t next{};
    uint16_t modified{};
    alignas(16) std::array<uint8_t,128> bytes{};
    bool operator==(const State&) const = default;
};
struct Model : State {
    uint8_t* xmm = reinterpret_cast<uint8_t*>(lo);
    uint8_t* high = reinterpret_cast<uint8_t*>(hi);
    struct {
        bool text(uint64_t pc) const { return pc-code < code_size; }
    } memory;
    bool ok{}, scoped_ss{}, readonly{}, accessed{};
    uint64_t fs{};
    uint32_t undefined_flags{};
    template<bool Write> uint8_t* ram(uint64_t a, unsigned n) {
        accessed = true;
        if (Write && readonly) return nullptr;
        return n <= bytes.size() && a-data <= bytes.size()-n ? bytes.data() + (a-data) : nullptr;
    }
    bool read(uint64_t a, unsigned n, uint64_t& v) {
        auto* p = ram<false>(a,n);
        if (!p || n > sizeof(v)) return false;
        v = 0;
        std::memcpy(&v,p,n);
        return true;
    }
    bool write(uint64_t a, unsigned n, uint64_t v) {
        auto* p = ram<true>(a,n);
        if (!p || n > sizeof(v)) return false;
        std::memcpy(p,&v,n);
        return true;
    }
    uint64_t logic(uint64_t v, unsigned bits) { return integer::logic(flags,v,bits); }
    uint64_t add(uint64_t a, uint64_t b, unsigned bits, bool sub=false, bool carry=false) {
        return integer::add(flags,a,b,bits,sub,carry);
    }
    bool cond(unsigned cc) const { return integer::cond(flags,cc); }
};
#include "native_permute.hpp"
struct Op {
    const char* name;
    void(*run)(Model&);
    uint8_t bytes[15];
    unsigned length;
    bool indirect, fp_modes, legacy, integer;
    unsigned scalar_width;
    int scalar_offset;
};
#include "native_differential.hpp"

const Op& fp_op(std::initializer_list<uint8_t> bytes) {
    for (const auto& op : ops)
        if (bytes.size() == op.length && !std::memcmp(bytes.begin(), op.bytes, op.length)) return op;
    throw std::runtime_error("missing differential test encoding");
}

#include "native_arithmetic_checks.hpp"
#include "native_cache.hpp"
#include "native_packed_checks.hpp"
#include "native_conversion_checks.hpp"
#include "native_fma_checks.hpp"
#include "native_predicate.hpp"
#include "native_sqrt_checks.hpp"
static_assert(std::size(ops)*32 <= code_size);
// Compare the shared VEX operation against Unicorn's independent legacy
// XMM instructions. Do not call the frontend VEX corrections here.
void check_crypto(uc_engine* u) {
    using namespace vex128;
    using Op = vex128::Op;
    static_assert(!Features{false, aes | pclmul}.supports(Op::aesenc));
    static_assert(!Features{true, pclmul}.supports(Op::aesimc));
    static_assert(!Features{true, aes}.supports(Op::pclmulqdq));

    uint64_t pc = code + code_size + 5*4096 + 512;
    const uint8_t cpuid[]{0x0f,0xa2};
    uint64_t leaf = 1, ecx = 0;
    check(uc_mem_write(u,pc,cpuid,sizeof(cpuid)));
    check(uc_reg_write(u,UC_X86_REG_RAX,&leaf));
    check(uc_reg_write(u,UC_X86_REG_RCX,&ecx));
    check(uc_emu_start(u,pc,0,0,1));
    check(uc_reg_read(u,UC_X86_REG_RCX,&ecx));
    if ((ecx & (aes | pclmul)) != guest.leaf1_ecx)
        throw std::runtime_error("checked CPU instruction features changed");

    uint64_t ebx{};
    leaf = 7;
    ecx = 0;
    check(uc_reg_write(u,UC_X86_REG_RAX,&leaf));
    check(uc_reg_write(u,UC_X86_REG_RCX,&ecx));
    check(uc_emu_start(u,pc,0,0,1));
    check(uc_reg_read(u,UC_X86_REG_RBX,&ebx));
    if (ebx & (1u << 29)) throw std::runtime_error("guest advertises SHA");
    for (uint8_t opcode : {0xcb, 0xcc, 0xcd}) {
        pc += 8;
        const uint8_t raw[]{0x0f,0x38,opcode,0xca};
        const std::array<uint64_t,4> before{1,2,3,4};
        std::array<uint64_t,4> after{};
        uint64_t rip{};
        check(uc_mem_write(u,pc,raw,sizeof(raw)));
        check(uc_reg_write(u,UC_X86_REG_YMM1,before.data()));
        if (uc_emu_start(u,pc,0,0,1) != UC_ERR_INSN_INVALID)
            throw std::runtime_error("SHA instruction must trap");
        check(uc_reg_read(u,UC_X86_REG_RIP,&rip));
        check(uc_reg_read(u,UC_X86_REG_YMM1,after.data()));
        if (rip != pc || before != after) throw std::runtime_error("SHA trap modified state");
    }
    pc += 8;

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES)
    const uint64_t a[]{0x9182736455463728,0x0102030405060708};
    const uint64_t b[]{0x0f1e2d3c4b5a6978,0x89abcdef01234567};
    for (auto op : {Op::aesimc, Op::aesenc, Op::aesenclast, Op::aesdec, Op::aesdeclast,
                    Op::aeskeygenassist, Op::pclmulqdq}) {
        const bool immediate = unsigned(op) >> 8 == 3;
        for (uint8_t imm : {0,1,16,17,238,255}) {
            pc += 32;
            const uint8_t bytes[]{0x66,0x0f,uint8_t(immediate ? 0x3a : 0x38),uint8_t(op),0xc1,imm};
            check(uc_mem_write(u,pc,bytes,5+immediate));
            check(uc_reg_write(u,UC_X86_REG_XMM0,a));
            check(uc_reg_write(u,UC_X86_REG_XMM1,b));
            check(uc_emu_start(u,pc,0,0,1));
            uint64_t expected[2];
            check(uc_reg_read(u,UC_X86_REG_XMM0,expected));
            const auto actual = apply(op,vreinterpretq_u8_u64(vld1q_u64(a)),
                                      vreinterpretq_u8_u64(vld1q_u64(b)),imm);
            if (std::memcmp(expected,&actual,16)) throw std::runtime_error("legacy XMM mismatch");
            if (!immediate) break;
        }
    }
#endif
}

void seed(Model& m, uc_engine* u, std::mt19937_64& rng, unsigned k, bool indirect,
          bool bit_ops = false, bool truncate64 = false) {
    // Alternate clean and sticky precision states. Include signed zero, ties,
    // min/max, subnormals, infinities, NaNs and signed conversion limits.
    constexpr uint32_t cases[] = {0,0x80000000,0x3f800000,0xbf800000,0x40000000,0x3f800001,
        0x00800000,0x7f7fffff,0x7f800000,0xff800000,1,0x7fc12345,0xff812345,0x7fff1234,
        0x40000001,0x3eaaaaab,0x3f000000,0x3fc00000,0xc0200000,0x4effffff,0xcf000000,0x4f000000};
    constexpr uint32_t bounds[] = {0x5effffff,0x5f000000,0x5f000001,0xdeffffff,0xdf000000,0xdf000001};
    auto value = [&](unsigned pos) -> uint32_t {
        if (k < 2*std::size(cases)) return cases[(k/2+pos) % std::size(cases)];
        if (truncate64 && k < 2*(std::size(cases)+std::size(bounds)))
            return bounds[(k/2+pos) % std::size(bounds)];
        if (k < 56) return std::bit_cast<uint32_t>(float(int(rng()%50)-25)/3.0f);
        return rng();
    };
    m.flags = (rng() & 0x8d5) | 2;
    m.mxcsr = k == 63 ? 0x5f80 : (k & 1 ? 0x1fa0 : 0x1f80);
    for (auto& v : m.r) v = rng();
    if (k < 40) m.r[2] = uint64_t(int64_t(m.r[0]) >> 63);
    if (!k) m.r[1] = m.r[10] = 0;
    if (bit_ops) {
        // Preserve high garbage to catch unmasked counts or non-dword sources.
        constexpr uint16_t controls[] = {0,1,31,32,33,63,64,65,0x0804,0x011f,
            0x0120,0x2000,0xff00,0xff1c,0xffff,0x0101};
        if (k < std::size(controls)) {
            m.r[2] = m.r[9] = 0x12345678abcd0000ULL | controls[k];
            m.r[1] = 0xfedcba9887654321ULL;
        }
    }
    m.r[7] = m.r[5] = data + (k == 62 ? 4106 : 36);
    m.r[8] = 2;
    m.r[4] = k == 61 ? data+4 : data+104;
    // Invalid targets must refuse before any stack publication.
    if (indirect) m.r[0] = !k ? 0 : k == 1 ? 1ULL << 47 : k == 2 ? data : code+32000;
    for (unsigned x = 0; x < 16; ++x) {
        uint64_t buf[4] = {0,0,rng(),rng()};
        uint32_t words[4] = {value(x),value(x+1),value(x+2),value(x+3)};
        std::memcpy(buf,words,16);
        std::memcpy(m.lo[x],buf,16);
        std::memcpy(m.hi[x],buf+2,16);
        check(uc_reg_write(u,UC_X86_REG_YMM0+x,buf));
        check(uc_reg_write(u,regs[x],&m.r[x]));
    }
    for (auto& b : m.bytes) b = uint8_t(rng());
    for (unsigned x = 32; x <= 56; x += 4) {
        auto v = value(2);
        std::memcpy(m.bytes.data()+x,&v,4);
    }
    if (indirect)
        for (auto off : {4,36,96,104}) std::memcpy(m.bytes.data()+off,&m.r[0],8);
    check(uc_mem_write(u,data,m.bytes.data(),m.bytes.size()));
    check(uc_reg_write(u,UC_X86_REG_MXCSR,&m.mxcsr));
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&m.flags));
}

void seed_locked(Model& m, uc_engine* u, unsigned k, unsigned width, bool indexed) {
    // Both carry inputs at byte wrap, AF and OF transitions. The dword OR
    // pairs also cover zero, sign and both parities, with dirty RCX high bits.
    constexpr uint32_t pairs[][2] = {
        {0,0}, {1,2}, {15,0xf0}, {16,0}, {0x7f,0}, {0x80,1},
        {0xfffffffe,1}, {0x7fffffff,0x80000000}, {0x80000000,0}
    };
    const auto index = indexed ? 8*m.r[8] : 0;
    m.readonly = k == 60;
    if (k == 61) m.r[7] = data + m.bytes.size() - width - index; // Last legal operand.
    if (k/2 >= std::size(pairs)) return;
    const auto [value, bits] = pairs[k/2];
    const auto address = m.r[7] + index;
    std::memcpy(m.bytes.data() + (address - data), &value, width);
    check(uc_mem_write(u,address,&value,width));
    if (width == 4) {
        m.r[1] = 0xdeadbeef00000000ULL | bits;
        check(uc_reg_write(u,UC_X86_REG_RCX,&m.r[1]));
    }
    // OR clears CF and OF. INC/DEC replace OF while preserving CF.
    m.flags = (m.flags & ~0x801u) | ((k & 1) ? 0x801u : 0);
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&m.flags));
}

void seed_integer(const Op& op, Model& m, uc_engine* u, unsigned k) {
    // Run each edge with both carry inputs. Include masked CL, dirty high
    // control bits, zero sources, sign bits and full-width extraction.
    constexpr uint64_t values[]{0,1,7,8,15,16,31,32,33,63,64,65,127,128,255,
        32767,32768,65535,INT32_MAX,1ULL<<31,UINT32_MAX,INT64_MAX,1ULL<<63,UINT64_MAX};
    constexpr uint16_t controls[]{0,1,31,32,63,64,65,0x4000,0x013f,0xff00,0xffff,0x011f};
    const std::string_view name = op.name;
    const auto j = k / 2;
    const auto offset = 36 + op.scalar_offset;
    if (op.scalar_width && (k == 59 || k == 61)) {
        // Last complete operand and first split operand, including the SIB and displacement.
        m.r[7] = data + m.bytes.size() - op.scalar_width + (k == 61) - op.scalar_offset;
        check(uc_reg_write(u,UC_X86_REG_RDI,&m.r[7]));
    }
    if (j < std::size(values)) {
        m.r[0] = m.r[1] = m.r[10] = values[j];
        m.r[2] = 0xdeadbeefabcd0000ULL | controls[j % std::size(controls)];
        const uint64_t value = name.starts_with("bextr ") || name.starts_with("bzhi ") ?
            UINT64_MAX : values[j];
        std::memcpy(m.bytes.data()+offset,&value,8);
    }
    if (name.starts_with("div ")) {
        // DX:AX / m16, with zero, overflow, then the largest legal quotient.
        const uint16_t divisor = k ? 7 : 0;
        std::memcpy(m.bytes.data()+offset,&divisor,2);
        m.r[2] = (m.r[2] & ~0xffffULL) | (k == 1 ? 7 : 6);
        if (k == 2) m.r[0] |= 0xffff;
    }
    if (name.starts_with("adcx ") || name.starts_with("adox ")) {
        m.flags = (m.flags & ~0x800u) | ((k & 2) << 10);
        if (k & 4) m.r[1] = ~m.r[0];
    }
    if ((name == "idiv cl" || name == "idiv cx") && k < 3) {
        // Zero, signed quotient overflow, then the largest legal quotient.
        m.r[1] = k ? UINT64_MAX : 0;
        m.r[0] = uint64_t(name == "idiv cl" ? -128 : -32768) + (k == 2);
        m.r[2] = UINT64_MAX;
    }
    m.r[6] = 2;
    m.fs = data + 64 + (k == 62 ? 4096 : 0);
    if (k == 62) m.r[4] = data + 4096;
    m.readonly = k == 60;
    m.flags = (m.flags & ~1u) | (k & 1);
    for (int r : {0,1,2,4,6,10}) check(uc_reg_write(u,regs[r],&m.r[r]));
    check(uc_reg_write(u,UC_X86_REG_FS_BASE,&m.fs));
    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&m.flags));
    check(uc_mem_write(u,data,m.bytes.data(),m.bytes.size()));
}

void check_integer_retry(const Op& op, const Model& m, uc_engine* u, unsigned k, uint64_t pc) {
    // These are plain x86 instructions. Retry the faulting input in the
    // checked CPU and verify precise RIP, stack and division outputs.
    const std::string_view name = op.name;
    if (op.scalar_width) {
        const bool denied = m.readonly && !name.starts_with("mul ") && !name.starts_with("tzcnt ");
        const bool fault = denied || k == 61 || k == 62;
        if (m.ok == fault) throw std::runtime_error(op.name);
        if (fault) {
            // Move the synthetic span boundary to the real end of the page.
            // A split read-modify-write fails on its initial read.
            const auto base = m.r[7] + (k == 61 ? 4096 - m.bytes.size() : 0);
            legacy_fault(u,pc,base,data,denied,denied);
        }
        return;
    }
    uc_err expected;
    if ((name.starts_with("div ") || name == "idiv cl" || name == "idiv cx") && k < 2) expected = UC_ERR_EXCEPTION;
    else if (k == 62 && (name == "pop rsp" || name.starts_with("div ") || name.find("fs:") != name.npos))
        expected = name.starts_with("mov dword ptr") ? UC_ERR_WRITE_UNMAPPED : UC_ERR_READ_UNMAPPED;
    else return;
    // Isolate retries. Unicorn carries a pending divide exception into the
    // next single step and would turn independent faults into a double fault.
    uc_context* saved{};
    check(uc_context_alloc(u,&saved));
    check(uc_context_save(u,saved));
    const auto actual = uc_emu_start(u,pc,0,0,1);
    if (m.ok || actual != expected) {
        std::fprintf(stderr,"%s case %u accepted=%d fault=%s expected=%s\n",
                     op.name,k,m.ok,uc_strerror(actual),uc_strerror(expected));
        throw std::runtime_error("integer fault mismatch");
    }
    uint64_t value{};
    check(uc_reg_read(u,UC_X86_REG_RIP,&value));
    if (value != pc) throw std::runtime_error("integer fault advanced RIP");
    for (unsigned r : {0,2,4}) {
        check(uc_reg_read(u,regs[r],&value));
        if (value != m.r[r]) throw std::runtime_error("integer fault changed register");
    }
    check(uc_context_restore(u,saved));
    check(uc_context_free(saved));
}

void seed_sse(const Op& op, Model& m, uc_engine* u, unsigned k) {
    const std::string_view name(op.name);
    if (k != 62) {
        // Aligned m128 and unaligned addresses within one accessible page.
        m.r[7] = data + 32 + (k == 61);
        if (name.starts_with("movdqa ")) m.r[8] = 8;
        check(uc_reg_write(u,UC_X86_REG_RDI,&m.r[7]));
        check(uc_reg_write(u,UC_X86_REG_R8,&m.r[8]));
    }
    if (name.starts_with("cvt")) {
        // Repeat each signed tie and limit in every guest rounding mode.
        constexpr double values[]{-2.5,-1.5,1.5,2.5,0x1p31,-0x1p31,0x1p63,-0x1p63,
                                  INFINITY,-INFINITY,NAN,0x1p-140};
        if (k < 4*std::size(values)) {
            const double v = values[k/4];
            for (unsigned i : {1,9}) {
                m.lo[i][0] = name.starts_with("cvtsd") ? std::bit_cast<uint64_t>(v)
                                                        : std::bit_cast<uint32_t>(float(v));
                m.r[i] = k < 4 ? 16777217 : k < 8 ? INT64_MIN : m.r[i];
                check(uc_reg_write(u,UC_X86_REG_XMM0+i,m.lo[i]));
                check(uc_reg_write(u,regs[i],&m.r[i]));
            }
            m.mxcsr |= (k & 3) << 13;
        }
        if (k == 60) m.mxcsr &= ~0x80u;
        check(uc_reg_write(u,UC_X86_REG_MXCSR,&m.mxcsr));
    }
}

// Keep the same edge cases in both split registers and m128/m256.
void seed_comparisons(Model& m, uc_engine* u, const Op& op, unsigned k) {
    const std::string_view name(op.name);
    using Words = std::array<uint64_t,4>;
    auto set = [&](unsigned reg, const Words& v) {
        std::memcpy(m.lo[reg],v.data(),16);
        std::memcpy(m.hi[reg],v.data()+2,16);
        check(uc_reg_write(u,UC_X86_REG_YMM0+reg,v.data()));
    };
    Words a{}, b{};
    constexpr uint64_t sign = 1ULL << 63;
    if (name == "vpmovmskb eax, ymm2" && k < 32) {
        b[k/8] = 0x80ULL << (8*(k%8));
        set(2,b);
        return;
    }
    if (k < 2 && (name.starts_with("vpcmpgt") || name.starts_with("vpcmpeqw") ||
                  name.starts_with("vpmin") || name.starts_with("vpmax"))) {
        // Both banks pair signed minima with maxima and unsigned word limits.
        // The 1 vs 2 pair separates signed min from unsigned max. The last qword ties.
        a = {sign, 0x7fffffff00000001, 0x7fffffff80000000, 0xffff00007f0080ff};
        b = {INT64_MAX, 0x8000000000000002, 0x800000007fffffff, a[3]};
        if (k) std::swap(a,b);
    } else if (k < 8 && (name.starts_with("vtest") || name.starts_with("vptest"))) {
        // All four CF/ZF pairs. Alternate banks and include non-sign bits.
        const unsigned off = k & 4 ? 2 : 0;
        a[off] = sign;
        b[off] = k & 1 ? sign : 0;
        if (name.starts_with("vtest")) b[off] |= 1;
        b[off+1] = k & 2 ? sign : 0;
    } else return;
    set(1,a);
    const unsigned prefix = op.bytes[0] == 0xc4 ? 3 : 2;
    const auto modrm = op.bytes[prefix + 1];
    if (modrm >= 0xc0) {
        if ((modrm & 7) != 1) set(modrm & 7,b); // VTEST may compare register 1 with itself.
        return;
    }
    // comparison_forms uses [rdi] or the unaligned [rdi + 2*r8 + 1].
    const auto address = m.r[7] + ((modrm & 7) == 4 ? 2*m.r[8] + 1 : 0);
    const unsigned width = op.bytes[prefix - 1] & 4 ? 32 : 16;
    auto* p = m.ram<false>(address,width);
    if (!p) throw std::runtime_error("invalid comparison fixture address");
    std::memcpy(p,b.data(),width);
    check(uc_mem_write(u,address,b.data(),width));
}

bool verify(const Model& m, const State& before, Memory& mem, uint64_t pc, unsigned length) {
    auto* u = mem.u;
    uint64_t next{};
    if (!mem.execute(pc,length,next,m.scoped_ss)) return false;
    State ref;
    check(uc_reg_read(u,UC_X86_REG_EFLAGS,&ref.flags));
    ref.flags ^= (ref.flags ^ m.flags) & m.undefined_flags;
    check(uc_reg_read(u,UC_X86_REG_MXCSR,&ref.mxcsr));
    check(uc_mem_read(u,data,ref.bytes.data(),ref.bytes.size()));
    for (unsigned x = 0; x < 16; ++x) {
        uint64_t buf[4];
        check(uc_reg_read(u,UC_X86_REG_YMM0+x,buf));
        check(uc_reg_read(u,regs[x],&ref.r[x]));
        std::memcpy(ref.lo[x],buf,16);
        std::memcpy(ref.hi[x],buf+2,16);
        if ((std::memcmp(before.lo[x],buf,16) || std::memcmp(before.hi[x],buf+2,16)) &&
            !(m.modified & (1u<<x))) return false;
    }
    ref.modified = m.modified; // Redundant dirty bits are permitted.
    if (m.next) ref.next = next;
    return (m.next || next == pc+length) && ref == m;
}
}

int main() try {
    check_permutations();
    check_fma();
    check_packed_integer();
    check_sqrt();
    check_conversions();
    check_dot();
    check_packed_math();
    check_predicates();
    uc_engine* u{};
    check(uc_open(UC_ARCH_X86,UC_MODE_64,&u));
    check(uc_mem_map(u,code,code_size+6*4096,5));
    check(uc_mem_map(u,data,4096,3));
    Memory mem{u,data,4096};
    // Unicorn may translate past a single-step stop. Populate adjacent
    // instructions before allowing any translated blocks to be cached.
    auto address = [](unsigned i) { return i < 3 ? code+code_size+i*8192+4095 : code+i*32; };
    for (unsigned i = 0; i < std::size(ops); ++i) {
        check_strings<Model>(ops[i]);
        check(uc_mem_write(u,address(i),ops[i].bytes,ops[i].length));
    }
    check_crypto(u);
    check_insertq(u, code + code_size + 5*4096 + 2048);
    unsigned accepted = 0, declined = 0;
    // Cross product, including opposite NaN signs, unequal quiet/signaling
    // payloads, 0/0, Inf/Inf, gradual underflow and overflow. Every valid
    // masked memory divide must complete without falling back.
    constexpr uint32_t lanes[] = {0,0x80000000,1,0x80000001,0x007fffff,0x00800000,
        0x3f800000,0xbf800000,0x40400000,0x7f7fffff,0x7f800000,0xff800000,
        0x7fc12345,0xffc12345,0x7f801234,0xff801234,0x7fc12346,0x7fffffff};
    for (auto seed_value : {0x2024u,0xfef01u}) {
        std::mt19937_64 rng(seed_value);
        for (unsigned i = 0; i < std::size(ops); ++i) {
            // The first three register-only forms each straddle a pair of
            // RX pages. Compare all lanes, controls, flags, PC and GPRs
            // against the checked correction path at the actual split.
            const auto pc = address(i);
            const auto& op = ops[i];
            if (std::strncmp(op.name,"vdivss ",7) == 0) {
                Model m;
                auto scoped_rng = rng;
                seed(m,u,scoped_rng,4,false);
                m.scoped_ss = true;
                const State before = m;
                if (fp::legacy_div(m,0,0x40000000) || !(before == m))
                    throw std::runtime_error("missing scoped divide source");
                op.run(m);
                if (!m.ok || !verify(m,before,mem,pc,op.length))
                    throw std::runtime_error(op.name);
            }
            if (std::strncmp(op.name,"vminss ",7) == 0 || std::strncmp(op.name,"vmaxss ",7) == 0) {
                auto scoped_rng = rng;
                for (unsigned k = 0; k < 64; ++k) {
                    Model m;
                    seed(m,u,scoped_rng,k,false);
                    m.scoped_ss = true;
                    if (!k && op.bytes[0] == 0xc4) {
                        // Clamp 1.0f when the destination still holds double 1.0
                        // (its low word is zero). The old destination is not an input.
                        m.lo[8][0] = 0x3ff0000000000000ULL;
                        m.lo[0][0] = m.lo[9][0] = 0x3f800000;
                        for (auto reg : {0,8,9}) check(uc_reg_write(u,UC_X86_REG_XMM0+reg,m.lo[reg]));
                    }
                    if (k == 60) m.mxcsr &= ~0x80u;
                    if (k & 2) m.mxcsr |= 0x40;   // DAZ
                    if (k & 4) m.mxcsr |= 0x8000; // FTZ
                    check(uc_reg_write(u,UC_X86_REG_MXCSR,&m.mxcsr));
                    const State before = m;
                    if (fp::select_ss<0x5d>(m,0,0) || fp::select_ss<0x5f>(m,0,0) || !(before == m))
                        throw std::runtime_error("missing scoped min/max source");
                    op.run(m);
                    if (k == 60 || (k == 62 && std::strstr(op.name,"[rdi"))) {
                        if (m.ok || !(before == m)) throw std::runtime_error("unsafe min/max accepted");
                        continue;
                    }
                    if (!m.ok || !verify(m,before,mem,pc,op.length))
                        throw std::runtime_error(op.name);
                }
            }
            const auto start = accepted;
            const bool bit_ops = (op.bytes[0] == 0xc4 && (op.bytes[1] & 31) == 2 &&
                                  (op.bytes[3] == 0xf7 || op.bytes[3] == 0xf2 || op.bytes[3] == 0xf5)) ||
                                 std::strncmp(op.name,"bt ",3) == 0;
            const bool truncate64 = std::strncmp(op.name,"vcvttss2si ",11) == 0 &&
                                    op.bytes[0] == 0xc4 && (op.bytes[2] & 0x80);
            const std::string_view name = op.name;
            const bool crypto = name.starts_with("vaes") || name.starts_with("vpclmul") ||
                                name.starts_with("aes") || name.starts_with("pclmul");
            const bool vaes = op.bytes[4] >= 0xc0 && std::strncmp(op.name,"vaesdec",7) == 0;
            const bool imc = op.bytes[4] >= 0xc0 && std::strncmp(op.name,"vaesimc ",8) == 0;
            const bool shift = std::strncmp(op.name,"vps",3) == 0;
            const unsigned dst = ((op.bytes[4] >> 3) & 7) | ((~op.bytes[1] & 128) >> 4);
            const bool update = op.bytes[0] == 0x48 && op.bytes[1] == 0xff &&
                                (op.bytes[2] == 7 || op.bytes[2] == 15);
            const bool atomic = name.starts_with("lock ") || name.starts_with("xchg ");
            const bool byte_update = name.starts_with("lock inc byte") || name.starts_with("lock dec byte");
            const bool locked_or = name.starts_with("lock or ");
            const unsigned locked_width = byte_update ? 1 : (locked_or && name.ends_with("ecx") ? 4 : 0);
            for (unsigned k = 0; k < 64; ++k) {
                Model m;
                seed(m,u,rng,k,op.indirect,bit_ops,truncate64);
                if (op.integer) seed_integer(op,m,u,k);
                if (op.legacy) seed_sse(op,m,u,k);
                if (atomic && k != 62) {
                    if (name.starts_with("lock bt") && name.ends_with(", edx")) {
                        constexpr int indices[]{-1, -32, -33, 0, 31, 32, 63, 64};
                        m.r[2] = 0xdeadbeef00000000ULL | uint32_t(indices[k % std::size(indices)]);
                        check(uc_reg_write(u,UC_X86_REG_RDX,&m.r[2]));
                    }
                    // Align both RDI and RDI+R8*8 for the widest update.
                    m.r[7] = data + 32;
                    if (locked_width) seed_locked(m,u,k,locked_width,name.find("r8") != name.npos);
                    if (locked_or) m.undefined_flags = 0x10; // Only AF is undefined.
                    check(uc_reg_write(u,UC_X86_REG_RDI,&m.r[7]));
                }
                if (op.fp_modes) {
                    m.scoped_ss = k % 8 != 6;
                    if (k == 60) m.mxcsr &= ~0x80u; // unmask invalid
                    if (k % 8 == 3) m.mxcsr |= 0x8040; // DAZ + FTZ
                    if (k % 8 == 5) m.mxcsr |= (k & 24) << 10; // RC
                    check(uc_reg_write(u,UC_X86_REG_MXCSR,&m.mxcsr));
                }
                constexpr uint64_t counts[] = {0,1,15,16,31,32,33,63,64,65,128,255,256,1ULL<<32,UINT64_MAX};
                if (shift && k < std::size(counts)) {
                    m.lo[2][0] = counts[k];
                    m.lo[2][1] = k + ((k+1ULL)<<32);
                    m.hi[2][0] = 1;
                    m.hi[2][1] = 63;
                    const uint64_t shifts[]{m.lo[2][0],m.lo[2][1],m.hi[2][0],m.hi[2][1]};
                    check(uc_reg_write(u,UC_X86_REG_YMM2,shifts));
                    std::memcpy(m.bytes.data()+36,shifts,sizeof(shifts));
                    check(uc_mem_write(u,data+36,shifts,sizeof(shifts)));
                }
                if (!k && std::strncmp(op.name,"vpmaddwd ",9) == 0) {
                    m.lo[1][0] = m.lo[2][0] = 0x8000800080008000ULL;
                    for (unsigned x : {1,2}) check(uc_reg_write(u,UC_X86_REG_XMM0+x,m.lo[x]));
                }
                if (!k && imc) {
                    const auto src = (op.bytes[4] & 7) | ((~op.bytes[1] & 32) >> 2);
                    m.lo[src][0] = 1;
                    check(uc_reg_write(u,UC_X86_REG_XMM0+src,m.lo[src]));
                }
                if (!op.integer && std::strncmp(op.name,"btr ",4) == 0) {
                    constexpr uint64_t indices[] = {0,63,64,UINT64_MAX,0x87};
                    m.r[2] = indices[k % std::size(indices)];
                    check(uc_reg_write(u,regs[2],&m.r[2]));
                }
                if (update) {
                    constexpr uint64_t values[] = {0,1,15,16,INT64_MAX,1ULL<<63,UINT64_MAX};
                    const auto value = values[(k/2) % std::size(values)];
                    m.flags = (m.flags & ~1u) | (k & 1);
                    check(uc_reg_write(u,UC_X86_REG_EFLAGS,&m.flags));
                    std::memcpy(m.bytes.data()+36,&value,8);
                    check(uc_mem_write(u,data+36,&value,8));
                    // Protected, crossing, then unmapped (seed case 62).
                    m.readonly = k == 60;
                    if (k == 61) m.r[7] = data + m.bytes.size() - 7;
                }
                if (vaes) {
                    // A single nonzero byte anywhere in the destination's
                    // high bank must refuse without changing guest state.
                    uint64_t v[4]{m.lo[dst][0], m.lo[dst][1]};
                    if (k < 16) v[2+k/8] = 1ULL << (8*(k%8));
                    if (k == 16 || k == 17) v[0] = v[1] = k == 16 ? 0 : UINT64_MAX;
                    std::memcpy(m.lo[dst],v,16);
                    std::memcpy(m.hi[dst],v+2,16);
                    check(uc_reg_write(u,UC_X86_REG_YMM0+dst,v));
                }
                // The binary32 grid alone often produces arbitrary exponents
                // in a double. Exercise exact binary64 boundaries as well.
                if (k < 48 && (std::strstr(op.name,"sd") || std::strstr(op.name,"pd"))) {
                    constexpr uint64_t d[] = {0,0x8000000000000000,1,0x8000000000000001,
                        0x0010000000000000,0x380fffffffffffff,0x3810000000000000,0x3fe0000000000000,
                        0x3ff8000000000000,0xc004000000000000,0x41dfffffffffffff,0x41e0000000000000,
                        0x43dfffffffffffff,0x43e0000000000000,0xc3e0000000000000,0x47efffffe0000000,
                        0x47effffff0000000,0x7fefffffffffffff,0x7ff0000000000000,0xfff0000000000000,
                        0x7ff8000000012345,0xfff0000000023456,0x3ff0000010000000,0x3ff0000030000000};
                    for (unsigned x = 0; x < 3; ++x) {
                        m.lo[x][0] = d[(k/2+x) % std::size(d)];
                        check(uc_reg_write(u,UC_X86_REG_XMM0+x,m.lo[x]));
                    }
                    std::memcpy(m.bytes.data()+36,&m.lo[2][0],8);
                    check(uc_mem_write(u,data+36,&m.lo[2][0],8));
                }
                seed_comparisons(m,u,op,k);
                seed_cache(op,m,u,k);
                const State before = m;
                op.run(m);
                check_cache(op,m,before,mem,pc,k);
                if (op.integer) check_integer_retry(op,m,u,k,pc);
                if (k < 32 && std::string_view(op.name) == "vpmovmskb eax, ymm2" &&
                    (!m.ok || m.r[0] != (1ULL << k))) throw std::runtime_error("byte sign order");
                if (imc && (m.ok != vex128::available || (m.ok && !k && uint32_t(m.lo[dst][0]) != 0x0b0d090eu)))
                    throw std::runtime_error("incorrect VAESIMC column");
                if (update && m.ok != (k < 60 || k > 62))
                    throw std::runtime_error("incorrect memory update guard");
                if (locked_width && m.ok != (k != 60 && k != 62))
                    throw std::runtime_error("incorrect locked update guard");
                if (byte_update && ((m.flags ^ before.flags) & 1))
                    throw std::runtime_error("locked INC/DEC changed carry");
                if (name.starts_with("prefetch") && (!m.ok || m.accessed || !(before == m)))
                    throw std::runtime_error("cache hint accessed memory or changed guest state");
                if (vaes && (m.ok != (vex128::available && k >= 16) ||
                             (m.ok && (m.modified != (1u << dst) || m.hi[dst][0] || m.hi[dst][1] ||
                                       m.flags != before.flags || m.mxcsr != before.mxcsr))))
                    throw std::runtime_error("incorrect VEX register result or refusal");
                if ((op.indirect && k < 3 && m.ok) ||
                    !(m.ok ? verify(m,before,mem,pc,op.length) : before == m)) {
                    std::fprintf(stderr,"Mismatch %s seed=%u case=%u accepted=%d\n",
                                 op.name,seed_value,k,m.ok);
                    return 1;
                }
                ++(m.ok ? accepted : declined);
            }
            if (std::memcmp(op.bytes,"\xc5\xfa\x5e\x85",4) == 0) {
                for (auto left : lanes) for (auto right : lanes) {
                    Model m;
                    seed(m,u,rng,seed_value & 1,false);
                    std::memcpy(m.lo[0],&left,4);
                    check(uc_reg_write(u,UC_X86_REG_XMM0,m.lo[0]));
                    std::memcpy(m.bytes.data()+40,&right,4);
                    check(uc_mem_write(u,data+40,&right,4));
                    const State before = m;
                    op.run(m);
                    if (!m.ok || !verify(m,before,mem,pc,op.length))
                        throw std::runtime_error("destructive divide edge case");
                    ++accepted;
                }
            }
            if (start == accepted && !(crypto && !vex128::available)) throw std::runtime_error(op.name);
        }
    }
    check(uc_close(u));
    std::printf("forms=%zu accepted=%u unchanged_declines=%u\n",std::size(ops),accepted,declined);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
