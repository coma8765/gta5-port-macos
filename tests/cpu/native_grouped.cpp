// Exercise the real native dispatcher before fallback can conceal a failed
// guard, a duplicated prefix or an incorrect stack write.
#include "arm_native.hpp"
#include "native_grouped_image.hpp"
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;
namespace {
constexpr uint64_t data = 0x200000, stack = data+1024, last = code+11;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}
}

int main() try {
    FexMemory memory;
    auto* text = memory.map(code,4096,5);
    std::memcpy(text, program, sizeof(program));
    auto* host = memory.map(data,4096,6);
    std::memcpy(host,&last,8);
    auto word = [&](uint64_t address) {
        uint64_t value;
        std::memcpy(&value,host+(address-data),8);
        return value;
    };

    arm_native::Dispatcher dispatch;
    uint64_t r[16]{}, pc = code;
    uint8_t lo[256]{}, hi[256]{}, cancel = 0;
    uint32_t flags = 2, mxcsr = 0x1f80;
    uint16_t dirty = 0;
    auto run = [&](uint64_t budget = 16, uint64_t stop = 0, uint64_t service = 0) {
        auto block = dispatch.lookup(pc);
        check(block != nullptr, "missing entry");
        return dispatch.execute(block,memory,r,lo,hi,mxcsr,dirty,flags,pc,budget,stop,service,cancel);
    };
    r[7] = data;
    r[4] = stack;
    // A declined indirect CALL must not publish a return slot or jump.
    for (auto bad : {uint64_t{0}, data, uint64_t{1} << 47}) {
        r[0] = bad;
        check(!run() && pc == code && r[4] == stack && !word(stack-8), "invalid target");
    }
    r[0] = code+8;
    r[4] = data+4;
    check(!run() && pc == code && r[4] == data+4 && word(data) == last, "bad stack");

    r[4] = stack;
    check(run() == 6 && pc == last && r[4] == stack && r[0] == code+9, "indirect chain");
    check(word(stack-8) == uint64_t(-128) && r[1] == uint64_t(-128), "signed push");

    // Fault on the final memory operand, then resume only that instruction.
    pc = code+2;
    r[7] = data+4093;
    check(run() == 2 && pc == code+5 && r[4] == stack, "fault after retired prefix");
    r[7] = data;
    check(run(1) == 1 && pc == last, "resume final jump");
    r[4] = stack-8;
    pc = code+4;
    check(run(2) == 2 && pc == last && r[4] == stack, "resume pop");

    pc = code;
    r[0] = code+8;
    check(run(1) == 1 && pc == code+8 && r[4] == stack-8 &&
          word(stack-8) == code+2, "call boundary");
    check(run(2) == 2 && pc == code+2 && r[4] == stack, "return boundary");
    check(!dispatch.rejected && dispatch.charges == 14 && !dirty && mxcsr == 0x1f80,
          "cumulative retirement");
    // Every budget cut through CALL, INC, RET, PUSH, POP and JMP,
    // including a second cut from each reachable resume instruction.
    constexpr unsigned offsets[] = {0, 8, 10, 2, 4, 5, 11};
    auto reset = [&] {
        pc = code;
        r[0] = code+8;
        r[1] = 0;
        r[4] = stack;
        r[7] = data;
        flags = 2;
        std::memset(host+1016,0,8);
    };
    auto prefix = [&](unsigned n) {
        check(pc == code+offsets[n] && r[0] == code+8+(n >= 2), "budget PC/register");
        check(r[4] == stack-8*(n == 1 || n == 2 || n == 4), "budget stack pointer");
        check(word(stack-8) == (n >= 4 ? uint64_t(-128) : n ? code+2 : 0), "budget stack slot");
        check(r[1] == (n >= 5 ? uint64_t(-128) : 0) && flags == (n >= 2 ? 6u : 2u),
              "budget destination/flags");
    };
    for (unsigned a = 0; a < 6; ++a) {
        for (unsigned b = a; b <= 6; ++b) {
            reset();
            check(run(a) == a, "first budget");
            prefix(a);
            check(run(b-a) == b-a, "second budget");
            prefix(b);
            if (b < 6) check(run(UINT64_MAX) == 6-b, "unlimited resume");
            prefix(6);
        }
        reset();
        check(run(a) == a, "guard setup");
        cancel = 1;
        check(!run(1), "cancel ignored");
        cancel = 0;
        check(!run(1,pc) && !run(1,0,pc), "stop ignored");
        prefix(a);
    }
    reset();
    check(run(3) == 3, "short guard setup");
    check(!run(1,code+4) && !run(1,0,code+5), "interior stop ignored");
    prefix(3);
    r[7] = data+4093;
    check(run(2) == 2, "short prefix before fault");
    prefix(5);
    check(!run(1), "bad read committed");
    prefix(5);
    check(!dispatch.links.frames && !dispatch.links.returns && !dispatch.links.hits, "stats disabled");
    dispatch.trace_links = true;
    // The prediction is advisory even for a previously observed target.
    auto shared = [&](uint64_t replacement) {
        reset();
        pc = code+16;
        r[0] = r[2] = 0;
        r[7] = replacement;
    };
    shared(0);
    check(run(64) == 26 && pc == code+43 && r[0] == 5 && r[2] == 1 &&
          r[4] == stack && word(stack-8) == code+41, "shared returns");
    check(dispatch.links.hits == 5 && dispatch.links.returns == 5, "return prediction inactive");
    shared(code+41);
    check(run(64) == 7 && pc == code+43 && r[0] == 1 && r[2] == 1 &&
          r[4] == stack, "overwritten return");
    for (uint64_t bad : {data, uint64_t{1} << 47}) {
        shared(bad);
        check(run(64) == 5 && pc == code+59 && r[4] == stack-8 &&
              word(stack-8) == bad && !r[2], "invalid replacement");
    }
    shared(0);
    check(run(1) == 1 && pc == code+48 && r[4] == stack-8, "predicted call cut");
    const uint64_t changed = code+41;
    std::memcpy(host+1016,&changed,8);
    check(run(64) == 5 && pc == code+43 && r[0] == 1 && r[2] == 1 &&
          r[4] == stack, "stale return across dispatch");
    // Even an exact hint requires current executable bytes. Changing
    // the continuation or removing execute permission invalidates entry.
    shared(0);
    text[41] ^= 1;
    memory.bump_text_epoch();
    check(!run(64) && dispatch.rejected == 1 && pc == code+16 && r[4] == stack,
          "changed continuation");
    text[41] ^= 1;
    memory.bump_text_epoch();
    // Rejection drops the lookup table. The caller must validate the
    // restored generation before retrying an indirect destination.
    check(!dispatch.lookup(pc) && dispatch.validate_generation(memory), "restore after byte change");
    check(run(64) == 26 && pc == code+43, "restored continuation");
    shared(0);
    FexMemory blocked;
    std::memcpy(blocked.map(code,4096,4), program, sizeof(program));
    check(!dispatch.execute(dispatch.lookup(pc),blocked,r,lo,hi,mxcsr,dirty,flags,pc,64,0,0,cancel) &&
          dispatch.rejected == 2 && pc == code+16 && r[4] == stack,
          "non-executable continuation");
    check(!dispatch.lookup(pc) && dispatch.validate_generation(memory), "restore execute permission");
    check(run(64) == 26 && pc == code+43, "executable continuation");
    // Compare a full trace against every reachable split and resume.
    auto frame = [&](uint64_t dst, uint32_t a = 42, uint32_t b = 77) {
        std::memset(host+896, 0, 160);
        std::memset(lo, 0xff, sizeof(lo));
        std::memcpy(lo, &a, 4);
        std::memcpy(lo+16, &b, 4);
        std::memcpy(host+1024, &last, 8);
        pc = code + 64;
        r[4] = stack;
        r[6] = dst;
        dirty = 0;
        flags = 2;
        cancel = 0;
    };
    constexpr unsigned pcs[] = {64,68,72,76,96,102,108,114,118,124,129,81,85,11};
    for (unsigned cut = 0; cut <= 13; ++cut) {
        frame(stack+16);
        check(run(cut) == cut && pc == code+pcs[cut], "frame budget");
        auto previous = dirty;
        if (cut < 13) check(run(13-cut) == 13-cut, "frame resume");
        check(pc == last && r[4] == stack+8 && r[7] == stack+16 && flags == 0x16,
              "frame exit");
        check(word(stack-24) == stack+16 && word(stack-32) == code+81 &&
              word(stack-40) == (77ull<<32)+42 && word(stack+16) == word(stack-40),
              "frame stores");
        check((dirty | previous) == 24 && lo[48] == 42 && lo[64] == 77 && !lo[63] && !lo[79],
              "frame lanes");
    }
    check(dispatch.links.frames == 2, "frame specialization inactive");
    frame(stack-36, code+81);
    check(run() == 13 && word(stack-36) == ((code+81)<<32)+(code+81), "aliased spill");
    frame(stack-32, last, 0);
    check(run() == 11 && pc == last && r[4] == stack-24, "redirected leaf");
    frame(stack-32, 0, 0);
    check(run() == 10 && pc == code+129 && r[4] == stack-32, "invalid leaf target");
    frame(data+4093);
    check(run() == 7 && pc == code+114 && dirty == 8, "frame bounds");
    frame(stack+16);
    cancel = 1;
    check(!run() && r[4] == stack, "cancel frame");
    cancel = 0;
    check(run(16,code+108) == 4 && pc == code+96 && !dirty, "frame interior stop");
    frame(stack+16);
    check(run(16,0,code+81) == 11 && pc == code+81 && r[4] == stack-24 &&
          flags == 0x16, "frame service");
    // The entry RBP is intentionally invalid. Only the new frame
    // pointer and SP can authorize the stores in this nested call.
    auto nested = [&] {
        frame(0);
        r[5] = UINT64_MAX;
        constexpr uint64_t pair = 0x400000003f800000ULL;
        std::memcpy(lo, &pair, 8);
        pc = code+160;
    };
    for (unsigned cut = 0; cut <= 25; ++cut) {
        nested();
        check(run(cut) == cut, "nested cut");
        if (cut < 25) check(run(25-cut) == 25-cut, "nested resume");
        check(pc == last && r[4] == stack+8 && r[5] == UINT64_MAX &&
              word(stack-32) == 0x4000000040400000ULL, "nested result");
        check(word(stack-48) == code+196 && word(stack-80) == code+81 &&
              word(stack-8) == UINT64_MAX, "nested spills");
    }
    nested();
    check(run(25,0,code+96) == 13 && pc == code+96 && r[4] == stack-80,
          "nested service");
    nested();
    check(run(25,code+85) == 20 && pc == code+81 && r[4] == stack-72,
          "nested stop");
    // Compare to single-instruction resume through the ordinary lowering.
    // A short budget at any entry must force the pre-existing cold path.
    auto loop = [&](uint64_t bp) {
        std::memset(host+896, 0, 160);
        pc = code+256;
        r[0] = 3;
        r[1] = 11;
        r[2] = 0xffffffff12345678ULL;
        r[3] = 0;
        r[4] = stack;
        r[5] = bp;
        r[7] = 0xffffffdf;
        flags = 0x8d7;
        cancel = 0;
    };
    for (unsigned cut = 0; cut <= 132; ++cut) {
        loop(stack-16);
        check(run(cut) == cut, "region budget");
        uint64_t saved[16];
        uint8_t ram[160];
        std::memcpy(saved, r, sizeof(saved));
        std::memcpy(ram, host+896, sizeof(ram));
        auto next = pc;
        auto status = flags;
        loop(stack-16);
        for (unsigned j = 0; j < cut; ++j) check(run(1) == 1, "ordinary step");
        check(pc == next && flags == status && !std::memcmp(saved, r, sizeof(saved)) &&
              !std::memcmp(ram, host+896, sizeof(ram)), "region differential");
    }
    check(dispatch.links.regions && dispatch.links.region_blocks >= dispatch.links.regions &&
          dispatch.links.region_charges >= dispatch.links.region_blocks, "region path inactive");
    loop(stack-16);
    cancel = 1;
    check(!run(150) && r[4] == stack, "region cancellation");
    cancel = 0;
    check(run(150,0,code+288) == 3 && pc == code+288 && r[4] == stack-8,
          "region service");
    loop(stack-16);
    check(run(150,code+269) == 10 && pc == code+267, "region stop");
    loop(stack);
    check(run(150) == 9 && pc == code+304 && r[4] == stack-8, "region changed RET");
    loop(data+4);
    check(run(150) == 4 && pc == code+290 && r[4] == stack-8, "region memory fault");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
