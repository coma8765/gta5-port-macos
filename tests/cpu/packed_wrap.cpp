#include "ps5/cpu.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace ps5::cpu;
using namespace std::chrono_literals;

namespace {
constexpr uint64_t code = 0x190000, data = code + 12288, end = data + 4096;
using Bytes = std::array<uint8_t, 32>;
enum class Source { reg, memory, crossing };

void probe(Engine& cpu, uint64_t pc, bool wide, Source form, uint8_t opcode,
           Bytes left, Bytes rhs, Bytes expected) {
    const unsigned width = wide ? 32 : 16;
    const bool fault = form == Source::crossing;
    const auto address = end - width + fault;
    const uint8_t map = opcode == 0x02 || opcode == 0x28 || opcode == 0x29 ||
                        (opcode >= 0x38 && opcode <= 0x40) ? 2 : 1;
    const bool high = (opcode == 0x3f || opcode == 0x28) && form == Source::reg;
    std::vector<uint8_t> bytes{
        0xc5, 0xfe, 0x6f, 7,          // vmovdqu ymm0, [rdi]
        0xc5, 0xfe, 0x6f, 0x4f, 32,   // vmovdqu ymm1, [rdi+32]
    };
    const uint8_t vex = wide ? 0xfd : 0xf9;
    if (high && opcode == 0x28) {
        bytes = {
            0xc5, 0x7e, 0x6f, 0x27,      // vmovdqu ymm12, [rdi]
            0xc5, 0x7e, 0x6f, 0x77, 32,  // vmovdqu ymm14, [rdi+32]
            0xc4, 0x42, uint8_t(wide ? 0x1d : 0x19), 0x28, 0xe6,
            0xc5, 0x7e, 0x7f, 0x27, 0xcc // vmovdqu [rdi], ymm12; int3
        };
    } else if (high) {
        bytes = {
            0xc5, 0x7e, 0x6f, 0x17,       // vmovdqu ymm10, [rdi]
            0xc5, 0xfe, 0x6f, 0x77, 32,   // vmovdqu ymm6, [rdi+32]
            0xc4, uint8_t(0x60 | map), uint8_t(wide ? 0x2d : 0x29), opcode, 0xd6,
            0xc5, 0x7e, 0x7f, 0x17, 0xcc, // vmovdqu [rdi], ymm10; int3
        };
    } else if (form == Source::reg) {
        if (map == 2)
            bytes.insert(bytes.end(), {0xc4, 0xe2, uint8_t(vex & 0x7f), opcode, 0xc1});
        else
            bytes.insert(bytes.end(), {0xc5, vex, opcode, 0xc1}); // v0, v0, v1
    } else {
        // WIG=1, v0, v0, [r8+r9*2-8]. Read exactly one vector.
        bytes.insert(bytes.end(), {0xc4, uint8_t(0x80 | map), vex, opcode, 0x44, 0x48, 0xf8});
    }
    if (!high) bytes.insert(bytes.end(), {0xc5, 0xfe, 0x7f, 7, 0xcc});
    cpu.write(pc, bytes);
    cpu.write(data, left);
    cpu.write(data + 32, rhs);
    cpu.write(address, {rhs.data(), width - fault});
    const auto id = cpu.create({.rip = pc, .rdi = data, .r8 = address, .r9 = 4});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (fault) {
        const bool split = opcode==0x60 || opcode==0x61 || opcode==0x68 ||
                           opcode==0x69 || opcode==0x6a || opcode==0xf6;
        if (result.reason == Reason::fault && result.detail == "read_unmapped" &&
            result.state.rip == pc + 9 &&
            result.fault_address == (split ? end : address)) return;
    } else if (result.reason == Reason::service && result.trap_pc == pc + bytes.size() - 1 &&
               output == expected) return;
    std::fprintf(stderr, "opcode=%x width=%u source=%d %s rip=%llx\n",
                 opcode, width, int(form), result.detail.c_str(), result.state.rip);
    throw std::runtime_error("packed integer result or fault");
}

template<class T>
void extrema(Engine& cpu, uint64_t& pc, bool wide, Source form, uint8_t minimum, uint8_t maximum) {
    using Lanes = std::array<T, 32 / sizeof(T)>;
    constexpr T lo = std::numeric_limits<T>::lowest(), hi = std::numeric_limits<T>::max();
    Lanes left{}, right{}, smaller{}, larger{};
    for (unsigned i = 0; i < left.size(); ++i) {
        left[i] = i % 4 == 0 ? hi : i % 4 == 1 ? lo : T(i);
        right[i] = i % 4 == 0 ? lo : i % 4 == 1 ? hi : T(i + (i & 1));
        if (i < (wide ? 32 : 16) / sizeof(T)) {
            smaller[i] = std::min(left[i], right[i]);
            larger[i] = std::max(left[i], right[i]);
        }
    }
    for (auto op : {minimum, maximum}) {
        probe(cpu, pc, wide, form, op, std::bit_cast<Bytes>(left), std::bit_cast<Bytes>(right),
              std::bit_cast<Bytes>(op == minimum ? smaller : larger));
        pc += 32;
    }
}

void dword_products(Engine& cpu, uint64_t& pc, bool wide, Source form) {
    using Dwords = std::array<uint32_t, 8>;
    constexpr Dwords left{UINT32_MAX,2,0x80000000,4,5,6,7,8};
    constexpr Dwords right{UINT32_MAX,3,5,7,11,13,17,19};
    Dwords low{}, sums{}, and_not{};
    std::array<uint64_t, 4> even{};
    for (unsigned i = 0; i < (wide ? 8 : 4); ++i) {
        low[i] = left[i] * right[i];
        and_not[i] = ~left[i] & right[i];
        if (!(i & 1)) even[i / 2] = uint64_t(left[i]) * right[i];
        // VPHADDD packs adjacent sums independently in each 128-bit half.
        const auto& source = i & 2 ? right : left;
        const unsigned j = (i & 4) + 2 * (i & 1);
        sums[i] = source[j] + source[j + 1];
    }
    auto run = [&](uint8_t opcode, auto result) {
        probe(cpu, pc, wide, form, opcode, std::bit_cast<Bytes>(left), std::bit_cast<Bytes>(right),
              std::bit_cast<Bytes>(result));
        pc += 32;
    };
    run(0x40, low);
    run(0xf4, even);
    run(0x02, sums);
    run(0xdf, and_not);

    // VPMULDQ sign-extends only even dwords. Include results outside int32_t.
    using Signed = std::array<int32_t, 8>;
    constexpr Signed a{INT32_MIN,11,INT32_MIN,13,-1,17,INT32_MAX,19};
    constexpr Signed b{INT32_MIN,21,5,23,INT32_MIN,27,-2,29};
    const std::array<int64_t, 4> products{
        1ll << 62, -10737418240ll, wide ? 1ll << 31 : 0, wide ? -4294967294ll : 0};
    probe(cpu, pc, wide, form, 0x28, std::bit_cast<Bytes>(a), std::bit_cast<Bytes>(b),
          std::bit_cast<Bytes>(products));
    pc += 32;
}

template<class T>
void probe(Engine& cpu, uint64_t pc, bool wide, Source form, uint8_t opcode, bool add) {
    const unsigned width = wide ? 32 : 16;
    std::array<T, 32 / sizeof(T)> left{}, right{}, expected{};
    for (unsigned i = 0; i < left.size(); ++i) {
        // Alternate underflow and overflow. Distinct offsets expose cross-lane carries.
        left[i] = (i & 1) ? std::numeric_limits<T>::max() : 0;
        right[i] = T(1 + i * 5);
        if (i < width / sizeof(T))
            expected[i] = add ? T(left[i] + right[i]) : T(left[i] - right[i]);
    }
    probe(cpu, pc, wide, form, opcode, std::bit_cast<Bytes>(left),
          std::bit_cast<Bytes>(right), std::bit_cast<Bytes>(expected));
}

void compare(Engine& cpu, uint64_t pc, bool wide, Source form) {
    using Dwords = std::array<uint32_t, 8>;
    using Words = std::array<int16_t, 16>;
    constexpr uint32_t all = UINT32_MAX;
    // Mismatches in only the high or only the low dword must clear the entire qword.
    const auto lhs = std::bit_cast<Bytes>(Dwords{1,2,3,4,5,6,all,8});
    const auto rhs = std::bit_cast<Bytes>(Dwords{1,2,3,9,0,6,all,8});
    Dwords eq64{all,all,0,0,0,0,all,all}, eq32{all,all,all,0,0,all,all,all};
    const Words a{-32768,32767,-1,0,1,2,-4,-2,8,9,10,11,12,13,14,15};
    const Words b{32767,-32768,0,-1,1,3,-5,-2,8,7,9,12,11,13,15,14};
    Words gt{0,-1,0,-1,0,0,-1,0,0,-1,-1,0,-1,0,0,-1};
    if (!wide) {
        for (unsigned i = 4; i < 8; ++i) eq64[i] = eq32[i] = 0;
        for (unsigned i = 8; i < 16; ++i) gt[i] = 0;
    }
    probe(cpu, pc, wide, form, 0x29, lhs, rhs, std::bit_cast<Bytes>(eq64));
    probe(cpu, pc + 48, wide, form, 0x76, lhs, rhs, std::bit_cast<Bytes>(eq32));
    probe(cpu, pc + 96, wide, form, 0x65, std::bit_cast<Bytes>(a), std::bit_cast<Bytes>(b),
          std::bit_cast<Bytes>(gt));
}

enum class MaskCase { partial, disabled, unmapped, split };

void masked_qwords(Engine& cpu, uint64_t& pc, bool wide, bool integer, bool store, MaskCase mode) {
    using Lanes = std::array<uint64_t, 4>;
    constexpr Lanes input{0x1234567800000001, 2, 0xabcdef0100000003, 4};
    constexpr Lanes prior{11, 22, 33, 44};
    constexpr uint64_t sign = 1ull << 63;
    const unsigned count = wide ? 4 : 2;
    const bool fault = mode == MaskCase::unmapped || mode == MaskCase::split;
    const auto bad = end - (mode == MaskCase::split ? 4 : 0);
    const auto address = mode == MaskCase::disabled ? end : bad - 8 * (count - 1);
    Lanes mask{}, loaded{}, backing = prior;
    // The low dword's sign is deliberately opposite to the qword's sign.
    mask.fill(0x7fffffff80000000ull);
    if (!wide) mask[2] = sign;
    if (mode != MaskCase::disabled) {
        for (unsigned i = 0; i < count - 1; i += 2) {
            mask[i] = sign;
            const auto index = 5 - count + i;
            loaded[i] = prior[index];
            if (store && !fault) backing[index] = input[i];
        }
        if (fault) mask[count - 1] = sign;
    }
    const uint8_t control = (integer ? 0xe9 : 0x69) | (wide ? 4 : 0);
    const uint8_t opcode = (integer ? 0x8c : 0x2d) + (store ? 2 : 0);
    const uint8_t bytes[]{
        0xc5, 0xfe, 0x6f, 0x17,        // vmovdqu ymm2, [rdi]
        0xc5, 0xfe, 0x6f, 0x5f, 32,    // vmovdqu ymm3, [rdi+32]
        0xc4, 0xe2, control, opcode, uint8_t(store ? 0x1c : 0x14), 0x10, // [rax+rdx], mask2
        0xc5, 0xfe, 0x7f, 0x57, 64, 0xcc
    };
    cpu.write(pc, bytes);
    cpu.write(data, std::bit_cast<Bytes>(mask));
    cpu.write(data + 32, std::bit_cast<Bytes>(input));
    cpu.write(end - 32, std::bit_cast<Bytes>(prior));
    const auto id = cpu.create({.rip=pc, .rax=address - 3, .rdi=data, .rdx=3});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes memory{}, output{};
    cpu.read(end - 32, memory);
    cpu.read(data + 64, output);
    const bool ok = fault
        ? result.reason == Reason::fault && result.state.rip == pc + 9 && result.fault_address == bad &&
          result.detail == (store ? "write_unmapped" : "read_unmapped")
        : result.reason == Reason::service && result.trap_pc == pc + sizeof(bytes) - 1 &&
          std::bit_cast<Lanes>(output) == (store ? mask : loaded);
    if (!ok || std::bit_cast<Lanes>(memory) != backing) {
        std::fprintf(stderr, "masked op=%x wide=%d mode=%d %s rip=%llx\n",
                     opcode, wide, int(mode), result.detail.c_str(), result.state.rip);
        throw std::runtime_error("masked qword access");
    }
    pc += 32;
}

void streaming_transfers(Engine& cpu, uint64_t pc) {
    constexpr uint64_t readonly=end+4096;
    cpu.map(readonly,4096,4);
    Bytes source{}, sentinel{};
    for (unsigned i=0;i<source.size();++i) source[i]=uint8_t(3*i+1);
    sentinel.fill(0xcd);
    cpu.write(data,source);
    cpu.write(readonly,sentinel);
    // Check the execution hook as well as the reference step. Set the
    // upper bank first so a narrow VMOVNTDQA must visibly clear it.
    for (unsigned width : {16,32}) {
        const uint8_t bytes[]{
            0xc5,0x7e,0x6f,0x0f,
            0xc4,0x62,uint8_t(width==32 ? 0x7d : 0x79),0x2a,0x0e,
            0xc5,0x7e,0x7f,0x4f,32,0xcc
        };
        cpu.write(pc,bytes);
        for (auto address : {data, data+width/2, end}) {
            auto id=cpu.create({.rip=pc,.rdi=data,.rsi=address});
            const auto result=cpu.run(id,8,std::chrono::steady_clock::now()+3s);
            if (address==data) {
                Bytes expected{}, spill{};
                std::copy_n(source.begin(),width,expected.begin());
                cpu.read(data+32,spill);
                if (result.reason!=Reason::service || spill!=expected)
                    throw std::runtime_error("streaming load width");
            } else if (result.reason!=Reason::fault || result.state.rip!=pc+4 ||
                       result.fault_address!=address ||
                       result.detail!=(address==end ? "read_unmapped" : "unaligned_vmovntdqa"))
                throw std::runtime_error("streaming load fault");
        }
        pc+=32;
    }
    struct Form { uint8_t opcode, prefix; const char* unaligned; };
    constexpr Form forms[]{{0x2b,0,"unaligned_vmovntps"},{0x2b,1,"unaligned_vmovntpd"},
                           {0xe7,1,"unaligned_vmovntdq"}};
    for (auto form : forms) for (unsigned width : {16,32}) {
        auto trial=[&](uint64_t address,std::string_view fault={},bool direct=false,bool reserved=false) {
            // A high source register, WIG set, then a full-width source
            // spill to verify that an XMM store preserves the upper lanes.
            const uint8_t vex=uint8_t((reserved ? 0xf0 : 0xf8) | (width==32 ? 4 : 0) | form.prefix);
            const uint8_t bytes[]{
                0xc5,0x7e,0x6f,0x0f,
                0xc4,0x61,vex,form.opcode,uint8_t(direct ? 0xc8 : 0x0e),
                0xc5,0x7e,0x7f,0x4f,32,0xcc
            };
            cpu.write(pc,bytes);
            cpu.write(end-32,sentinel);
            auto id=cpu.create({.rip=pc,.rdi=data,.rsi=address});
            const auto result=cpu.run(id,8,std::chrono::steady_clock::now()+3s);
            Bytes actual{}, prior{}, spill{};
            cpu.read(end-32,actual);
            cpu.read(readonly,prior);
            cpu.read(data+32,spill);
            auto expected=sentinel;
            if (fault.empty()) std::copy_n(source.begin(),width,expected.end()-width);
            const bool ok=fault.empty()
                ? result.reason==Reason::service && result.trap_pc==pc+sizeof(bytes)-1 && spill==source
                : result.reason==Reason::fault && result.detail==fault && result.state.rip==pc+4 &&
                  (fault=="invalid_instruction" || result.fault_address==address);
            if (!ok || expected!=actual || prior!=sentinel) {
                std::fprintf(stderr,"streaming store op=%x pp=%u width=%u addr=%llx %s rip=%llx\n",
                             form.opcode,form.prefix,width,address,result.detail.c_str(),result.state.rip);
                throw std::runtime_error("streaming vector store state");
            }
            pc+=32;
        };
        trial(end-width);
        trial(end-width+1,form.unaligned);
        trial(end,"write_unmapped");
        trial(readonly,"write_protected");
        trial(end-width,"invalid_instruction",true);
        trial(end-width,"invalid_instruction",false,true);
    }

    // Cover base+index, disp8 and disp32 encodings in one 1 KiB run.
    std::vector<uint8_t> loop{0xc5,0xfe,0x6f,0x07}; // ymm0 = [rdi]
    for (unsigned offset=0;offset<1024;offset+=32) {
        loop.insert(loop.end(),{0xc5,0xfc,0x2b,uint8_t(!offset ? 4 : offset<128 ? 0x44 : 0x84),0x37});
        if (offset) loop.push_back(uint8_t(offset));
        if (offset>=128) loop.insert(loop.end(),{uint8_t(offset>>8),0,0});
    }
    loop.insert(loop.end(),{0x0f,0xae,0xf8,0xcc}); // sfence, int3
    if (pc+loop.size()>data) throw std::runtime_error("streaming store code bounds");
    cpu.write(pc,loop);
    std::array<Bytes,34> expected{}, actual{};
    expected.fill(source);
    expected.back()=sentinel;
    cpu.write(data+33*32,sentinel);
    const auto id=cpu.create({.rip=pc,.rdi=data,.rsi=32});
    const auto result=cpu.run(id,40,std::chrono::steady_clock::now()+3s);
    cpu.read(data,{reinterpret_cast<uint8_t*>(actual.data()),sizeof(actual)});
    if (result.reason!=Reason::service || result.trap_pc!=pc+loop.size()-1 || actual!=expected)
        throw std::runtime_error("VMOVNTPS streaming loop and SFENCE");
}

// A run of stores is interruptible at every instruction, including before
// the fence. Check committed bytes at each cut and after resuming the thread.
void streaming_prefixes(Engine& cpu) {
    constexpr uint64_t text = 0x200000, base = 0x240000, top = base + 16384;
    constexpr auto dst = base + 4096 + 32;
    cpu.map(text,8192,5);
    cpu.map(base,top-base,6);
    cpu.protect_data(base,top-base,6);
    Bytes source{}, other{}, guard{};
    for (unsigned i=0; i<32; ++i) source[i]=uint8_t(i*7+9);
    other.fill(0x92);
    guard.fill(0x56);
    cpu.write(base,source);
    cpu.write(base+32,other);
    std::vector<uint8_t> program{0xc5,0xfe,0x6f,0x02,       // ymm0 = [rdx]
                                 0xc5,0xfe,0x6f,0x4a,32};  // ymm1 = [rdx+32]
    std::array<unsigned,33> at{};
    for (unsigned i=0; i<32; ++i) {
        at[i]=program.size();
        const unsigned offset=i*32;
        program.insert(program.end(),{0xc5,0xfc,0x2b,uint8_t(!i ? 4 : i<4 ? 0x44 : 0x84),0x37});
        if (i) program.push_back(uint8_t(offset));
        if (i>=4) program.insert(program.end(),{uint8_t(offset>>8),0,0});
    }
    at.back()=program.size();
    program.insert(program.end(),{0x0f,0xae,0xf8,0x48,0xff,0xc9,0x0f,0x85}); // sfence; dec rcx; jnz
    const auto delta = at[0] - uint32_t(program.size()) - 4;
    for (unsigned i=0; i<4; ++i) program.push_back(uint8_t(delta>>(8*i)));
    program.push_back(0xcc);
    cpu.write(text,program);
    auto deadline=[] { return std::chrono::steady_clock::now()+3s; };
    auto check=[](bool ok,int line=__builtin_LINE()) {
        if (!ok) throw std::runtime_error("streaming prefix mismatch at " + std::to_string(line));
    };
    auto start=[&](uint64_t pc, uint64_t address, unsigned count=1) {
        return cpu.create({.rip=pc,.rdi=address-32,.rsi=32,.rdx=base,.rcx=count});
    };
    using Region = std::array<Bytes,34>;
    Region fill{}, expected{}, observed{};
    fill.fill(guard);
    auto reset=[&] {
        cpu.write(dst-32,std::bit_cast<std::array<uint8_t,sizeof(fill)>>(fill));
        expected=fill;
    };
    auto verify=[&] {
        cpu.read(dst-32,{reinterpret_cast<uint8_t*>(observed.data()),sizeof(observed)});
        check(observed==expected);
    };
    for (auto n : {0,1,3,4,13,31,32}) for (int mode : {0,1,2}) {
        reset();
        const auto id=start(text,dst);
        const auto stop=text+at[n];
        if (mode==2) cpu.set_service_stop(id,stop);
        auto cut=cpu.run(id,mode ? 128 : 2+n,deadline(),mode==1 ? stop : 0);
        check(cut.reason==(mode ? Reason::stopped : Reason::budget) && cut.state.rip==stop &&
              cut.state.rdi==dst-32 && cut.state.rsi==32 && cut.state.rcx==1);
        std::fill_n(expected.begin()+1,n,source);
        verify();
        if (mode==2) cpu.set_service_stop(id,0);
        auto done=cpu.run(id,128,deadline());
        check(done.reason==Reason::service && done.trap_pc==text+program.size()-1);
        std::fill_n(expected.begin()+1,32,source);
        verify();
    }
    // A deadline poll can cut a repeated run mid-prefix. Charge one
    // instruction per store; every complete trip includes three more ops.
    for (unsigned budget : {1023,1024,1025,2053}) {
        reset();
        const auto cut=cpu.run(start(text,dst,80),budget,deadline());
        const auto n=(budget-2)%35;
        check(n<=32 && cut.reason==Reason::budget && cut.state.rip==text+at[n] &&
              cut.state.rcx==80-(budget-2)/35);
        std::fill_n(expected.begin()+1,32,source);
        verify();
    }
    // Replacing one source or one displacement terminates the contiguous run.
    for (unsigned change : {0,1}) {
        reset();
        auto edited=program;
        if (!change) edited[at[9]+3] |= 8; // ymm1
        else edited[at[9]+5] += 32;        // duplicate slot 10
        const auto pc=text+512*(1+change);
        cpu.write(pc,edited);
        check(cpu.run(start(pc,dst),128,deadline()).reason==Reason::service);
        std::fill_n(expected.begin()+1,32,source);
        expected[10]=change ? guard : other;
        verify();
    }
    // The VEX.R bit selects the high source bank. Exercise a plain
    // base operand, a scaled index and a code-page split in the next store.
    for (unsigned mode : {0,1,2}) {
        reset();
        const auto pc=mode==2 ? text+4096-10 : text+1536+64*mode;
        std::vector<uint8_t> pair{0xc5,0x7e,0x6f,0x1a}; // ymm11 = [rdx]
        if (mode==1) {
            pair.insert(pair.end(),{0xc5,0x7c,0x2b,0x1c,0xb7,       // [rdi+rsi*4]
                                    0xc5,0x7c,0x2b,0x5c,0xb7,32});
        } else {
            pair.insert(pair.end(),{0xc5,0x7c,0x2b,0x1f,           // [rdi]
                                    0xc5,0x7c,0x2b,0x5f,32});
        }
        pair.push_back(0xcc);
        cpu.write(pc,pair);
        const auto id=cpu.create({.rip=pc,.rdi=mode==1 ? dst-128 : dst,.rsi=32,.rdx=base});
        check(cpu.run(id,128,deadline()).reason==Reason::service);
        std::fill_n(expected.begin()+1,2,source);
        verify();
    }
    reset();
    const auto unaligned=cpu.run(start(text,dst+1),128,deadline());
    check(unaligned.reason==Reason::fault && unaligned.state.rip==text+at[0] &&
          unaligned.detail=="unaligned_vmovntps" && unaligned.fault_address==dst+1);
    verify();
    for (bool readonly : {false,true}) {
        if (readonly) cpu.map(top,4096,4);
        constexpr unsigned n=11;
        const auto first=top-32*n;
        for (auto p=first-32;p<top;p+=32) cpu.write(p,guard);
        auto fault=cpu.run(start(text,first),128,deadline());
        check(fault.reason==Reason::fault && fault.state.rip==text+at[n] && fault.fault_address==top &&
              fault.detail==(readonly ? "write_protected" : "write_unmapped"));
        Bytes bytes{};
        for (auto p=first-32;p<top;p+=32) {
            cpu.read(p,bytes);
            check(bytes==(p<first ? guard : source));
        }
    }
    reset();
    unsigned retired=0;
    check(cpu.defer_gpu_writes(std::array{GpuWriteRange{dst+13*32,32}},[&] {
        ++retired;
        cpu.write(dst+13*32,other);
    }));
    auto result=cpu.run(start(text,dst),128,deadline());
    check(result.reason==Reason::service && retired==1);
    std::fill_n(expected.begin()+1,32,source);
    verify();
}

using DwordBlock = std::array<uint32_t,8>;
constexpr DwordBlock unpack_left{0x00020001,0x7fff0003,0,0,0xfffe00c8,0x002c0003,0xffff0000,0x11223344};
constexpr DwordBlock unpack_right{0x010000ff,0x00808000,0xffffffff,0x80808080,
                                  0x7fff0001,0xff010002,0x00010203,0x40008000};

void unpack_and_sad(Engine& cpu, uint64_t& pc, bool wide, Source form) {
    const auto& a = unpack_left;
    const auto& b = unpack_right;
    auto check = [&](uint8_t opcode, DwordBlock expected) {
        if (!wide) std::fill(expected.begin()+4, expected.end(), 0);
        probe(cpu,pc,wide,form,opcode,std::bit_cast<Bytes>(a),std::bit_cast<Bytes>(b),
              std::bit_cast<Bytes>(expected));
        pc += 32;
    };
    check(0x62,{a[0],b[0],a[1],b[1],a[4],b[4],a[5],b[5]});
    check(0x6a,{a[2],b[2],a[3],b[3],a[6],b[6],a[7],b[7]});
    // One unsigned sum per eight bytes. The second group is 4*255 + 4*128.
    check(0xf6,{0x282,0,0x5fc,0,0x273,0,0x2e4,0});
}

template<class T>
void unpack_narrow(Engine& cpu, uint64_t& pc, bool wide, Source form) {
    constexpr auto n = 16 / sizeof(T);
    using Values = std::array<T, 2*n>;
    Values left{}, right{};
    for (size_t i=0; i<left.size(); ++i) {
        left[i]=T(i*17+1);
        right[i]=T(~left[i]);
    }
    for (bool high : {false,true}) {
        Values result{};
        // Each 128-bit lane independently interleaves half of each input.
        for (size_t base=0; base<(wide ? 2*n : n); base+=n)
            for (size_t i=0; i<n/2; ++i) {
                const auto start=base+(high ? n/2 : 0);
                result[base+2*i]=left[start+i];
                result[base+2*i+1]=right[start+i];
            }
        const uint8_t opcode=(high ? 0x68 : 0x60)+(sizeof(T)==2);
        probe(cpu,pc,wide,form,opcode,std::bit_cast<Bytes>(left),
              std::bit_cast<Bytes>(right),std::bit_cast<Bytes>(result));
        pc+=32;
    }
}

void unpack_signed_scale(Engine& cpu, uint64_t& pc) {
    constexpr uint8_t program[]{
        0xc5,0x7e,0x6f,0x0f,               // vmovdqu ymm9, [rdi]
        0xc5,0xfc,0x10,0x47,32,            // vmovups ymm0, [rdi+32]
        0xc4,0x41,0x35,0x69,0xd1,          // vpunpckhwd ymm10, ymm9, ymm9
        0xc4,0x41,0x35,0x61,0xc9,          // vpunpcklwd ymm9, ymm9, ymm9
        0xc4,0xc1,0x2d,0x72,0xe2,16,       // vpsrad ymm10, ymm10, 16
        0xc4,0xc1,0x35,0x72,0xe1,16,       // vpsrad ymm9, ymm9, 16
        0xc4,0x41,0x7c,0x5b,0xd2,          // vcvtdq2ps ymm10, ymm10
        0xc4,0x41,0x7c,0x5b,0xc9,          // vcvtdq2ps ymm9, ymm9
        0xc5,0x2c,0x59,0xd0,               // vmulps ymm10, ymm10, ymm0
        0xc4,0x42,0x7d,0xac,0xd1,          // vfnmadd213ps ymm10, ymm0, ymm9
        0xc4,0x42,0x7d,0xa8,0xd1,          // vfmadd213ps ymm10, ymm0, ymm9
        0xc5,0x7c,0x2b,0x17,0xcc,          // vmovntps [rdi], ymm10; int3
    };
    using Floats=std::array<float,8>;
    constexpr std::array<int16_t,16> input{1,-2,3,-4,5,6,-7,-8,INT16_MIN,9,10,11,12,13,14,INT16_MAX};
    constexpr Floats factor{2,2,2,2,2,2,2,2};
    // With scale 2, the two FMAs yield 3*low - 8*high.
    constexpr Floats expected{-37,-54,65,52,-98400,-77,-82,-262103};
    cpu.write(pc,program);
    cpu.write(data,std::bit_cast<Bytes>(input));
    cpu.write(data+32,std::bit_cast<Bytes>(factor));
    const auto id=cpu.create({.rip=pc,.rdi=data});
    const auto result=cpu.run(id,20,std::chrono::steady_clock::now()+3s);
    Bytes actual{};
    cpu.read(data,actual);
    if (result.reason!=Reason::service || result.trap_pc!=pc+sizeof(program)-1 ||
        std::bit_cast<Floats>(actual)!=expected)
        throw std::runtime_error("signed unpack through packed FMA and streaming store");
    pc+=96;
}

void packed_reduction(Engine& cpu, uint64_t& pc) {
    constexpr uint8_t program[]{
        0xc5,0x7e,0x6f,0x17,                // vmovdqu ymm10, [rdi]
        0xc5,0xfe,0x6f,0x47,32,             // vmovdqu ymm0, [rdi+32]
        0xc5,0x7e,0x6f,0x47,32,             // vmovdqu ymm8, [rdi+32]
        0xc5,0x2d,0x6a,0xd8,                // vpunpckhdq ymm11, ymm10, ymm0
        0xc5,0x2d,0x62,0xd0,                // vpunpckldq ymm10, ymm10, ymm0
        0xc5,0x25,0xf6,0xd8,                // vpsadbw ymm11, ymm11, ymm0
        0xc4,0x41,0x2d,0x67,0xd3,           // vpackuswb ymm10, ymm10, ymm11
        0xc5,0x2d,0xfe,0xc8,                // vpaddd ymm9, ymm10, ymm0
        0xc5,0x7e,0x7f,0x4f,64,             // vmovdqu [rdi+64], ymm9
        0xc4,0xc3,0xfd,0x00,0xc1,0xd8,      // vpermq ymm0, ymm9, 216
        0xc4,0xc3,0x2d,0x4a,0xc0,0x00,      // vblendvps ymm0, ymm10, ymm8, ymm0
        0xc4,0xe3,0x7d,0x19,0xc1,1,         // vextractf128 xmm1, ymm0, 1
        0xc4,0xe2,0x71,0x02,0xc0,           // vphaddd xmm0, xmm1, xmm0
        0xc5,0xf9,0x7e,0xc0,0xcc,           // vmovd eax, xmm0; int3
    };
    cpu.write(pc,program);
    cpu.write(data,std::bit_cast<Bytes>(unpack_left));
    cpu.write(data+32,std::bit_cast<Bytes>(unpack_right));
    const auto id=cpu.create({.rip=pc,.rax=UINT64_MAX,.rdi=data});
    const auto result=cpu.run(id,20,std::chrono::steady_clock::now()+3s);
    Bytes actual{};
    cpu.read(data+64,actual);
    constexpr DwordBlock added{0xff0300,0x80817f03,0xfe,0x8080817f,0x7f0000c9,0xff032c05,0x10302,0x400080a4};
    if (result.reason!=Reason::service || result.trap_pc!=pc+sizeof(program)-1 ||
        result.state.rax!=0xfe0200ca || std::bit_cast<DwordBlock>(actual)!=added)
        throw std::runtime_error("packed byte difference reduction");
    pc += 96;
}

void pack_mask(Engine& cpu) {
    using Dwords = std::array<int32_t, 8>;
    constexpr uint8_t program[]{
        0xc5, 0xfe, 0x6f, 0x17,       // vmovdqu ymm2, [rdi]
        0xc4, 0xe2, 0x6d, 0x29, 0xda, // vpcmpeqq ymm3, ymm2, ymm2
        0xc5, 0xe5, 0x6b, 0xda,       // vpackssdw ymm3, ymm3, ymm2
        0xc5, 0xe5, 0x76, 0xda,       // vpcmpeqd ymm3, ymm3, ymm2
        0xc5, 0xfe, 0x7f, 0x1f, 0xcc, // vmovdqu [rdi], ymm3
    };
    cpu.write(code, program);
    cpu.write(data, std::bit_cast<Bytes>(Dwords{0,0,-1,-1,-1,-1,0,0}));
    auto id = cpu.create({.rip = code, .rdi = data});
    const auto result = cpu.run(id, 8, std::chrono::steady_clock::now() + 3s);
    Bytes output{};
    cpu.read(data, output);
    if (result.reason != Reason::service ||
        std::bit_cast<Dwords>(output) != Dwords{0,0,0,-1,-1,-1,0,-1})
        throw std::runtime_error("VPCMPEQQ mask through VPACKSSDW and VPCMPEQD");
}
}

int main(int argc, char** argv) try {
    auto cpu = argc == 2 && std::string_view(argv[1]) == "--fex" ? fexcore() : unicorn();
    cpu->map(code, data - code, 5);
    cpu->map(data, 4096, 6);
    pack_mask(*cpu);
    auto pc = code + 64;
    for (bool wide : {true, false}) {
        for (bool integer : {true, false})
            for (bool store : {false, true})
                for (auto mode : {MaskCase::partial, MaskCase::disabled, MaskCase::unmapped, MaskCase::split})
                    masked_qwords(*cpu, pc, wide, integer, store, mode);
        for (auto form : {Source::reg, Source::memory, Source::crossing}) {
            compare(*cpu, pc, wide, form);
            pc += 144;
            extrema<uint32_t>(*cpu, pc, wide, form, 0x3b, 0x3f);
            extrema<int32_t>(*cpu, pc, wide, form, 0x39, 0x3d);
            extrema<uint16_t>(*cpu, pc, wide, form, 0x3a, 0x3e);
            extrema<int16_t>(*cpu, pc, wide, form, 0xea, 0xee);
            extrema<uint8_t>(*cpu, pc, wide, form, 0xda, 0xde);
            extrema<int8_t>(*cpu, pc, wide, form, 0x38, 0x3c);
            dword_products(*cpu, pc, wide, form);
            unpack_and_sad(*cpu, pc, wide, form);
            unpack_narrow<uint8_t>(*cpu, pc, wide, form);
            unpack_narrow<uint16_t>(*cpu, pc, wide, form);
            for (bool add : {false, true}) {
                probe<uint16_t>(*cpu, pc, wide, form, add ? 0xfd : 0xf9, add);
                probe<uint8_t>(*cpu, pc + 64, wide, form, add ? 0xfc : 0xf8, add);
                probe<uint32_t>(*cpu, pc + 128, wide, form, add ? 0xfe : 0xfa, add);
                probe<uint64_t>(*cpu, pc + 192, wide, form, add ? 0xd4 : 0xfb, add);
                pc += 256;
            }
        }
    }
    unpack_signed_scale(*cpu,pc);
    packed_reduction(*cpu,pc);
    streaming_transfers(*cpu,pc);
    streaming_prefixes(*cpu);
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
