// Standalone synthetic native dispatch. No JIT or reference fallback.
#include "cpu/arm_native.hpp"
#include "cpu/native_threads.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace ps5::cpu;
namespace {
constexpr uint64_t code = 0x100000, data = 0x200000;
constexpr uint8_t image[] = {
#include "native_spans.inc"
};
void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
}

int main() try {
    FexMemory memory;
    arm_native::Dispatcher dispatch;
    std::copy_n(image, 4096, memory.map(code, 4096, 5));
    std::copy_n(image+4096, sizeof(image)-4096, memory.map(code+4096, 4096, 5));
    auto* host = memory.map(data, 8192, 6);
    uint64_t r[16]{}, pc{};
    std::array<uint8_t,256> low{}, high{};
    uint32_t flags = 2, mxcsr = 0x1f80;
    uint16_t modified{};
    uint8_t cancel{};
    auto run = [&](unsigned which, unsigned offset = 0, unsigned budget = 64, uint64_t service = 0) {
        pc = code + which * 32 + offset;
        auto b = dispatch.lookup(pc);
        check(b != nullptr, "missing entry");
        return dispatch.execute(b, memory, r, low.data(), high.data(), mxcsr, modified,
                                flags, pc, budget, 0, service, cancel);
    };
    auto word = [&](unsigned offset) {
        uint32_t v;
        std::memcpy(&v, host+offset, sizeof(v));
        return v;
    };
    check(!dispatch.lookup(code+4096), "interior byte of ADD");
    r[0] = 7;
    check(run(0,4094) == 3 && pc == code+4101 && r[0] == 10, "full cross-page path");
    r[0] = 7;
    check(run(0,4095) == 2 && pc == code+4101 && r[0] == 10, "table suffix retirement");
    r[5] = data + 4092;
    r[0] = 42;
    check(run(0) == 5 && r[2] == 42 && word(4096) == 42, "cross-page store/load");
    r[0] = 9;
    check(run(0,4) == 3 && r[1] == 42 && word(4092) == 42, "interior resume");
    memory.protect(data + 4096,4096,4);
    check(run(0) == 1 && pc == code+1 && word(4092) == 42, "precise grouped refusal");
    check(run(0,4) == 1 && pc == code+7 && word(4096) == 42, "resume permission");
    check(run(3) == 2 && r[0] == 42 && r[1] == 42, "read-only range");
    memory.protect(data + 4096,4096,6);
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+4099,1}});
    check(run(0) == 1 && pc == code+1, "GPU fence");
    memory.release_gpu_pages();
    r[0] = 17;
    check(run(0) == 5 && word(4096) == 17, "GPU release");

    r[4] = data+64;
    r[1] = 88;
    check(run(1) == 4 && r[4] == data+64 && r[2] == 88 && r[3] == 17, "stack alias");
    r[7] = data+128;
    check(run(2) == 3 && r[5] == data+128 && r[1] == 0, "base clobber");
    check(run(4) == 1 && word(128) == 17 && pc == code+4*32+3 && !modified, "alignment");
    r[2] = 39;
    check(run(5) == 4 && r[1] == 39 && r[3] == 39, "aliased ranges");
    check(run(6) == 3 && r[4] == data+56 && word(56) == 17, "dual access");
    low[0] = 123;
    high[15] = 234;
    check(run(7) == 2 && low[16] == 123 && high[31] == 234 && modified == 2, "vector");
    r[5] = data+8191;
    check(run(3) == 0 && pc == code+3*32, "unmapped tail");
    r[5] = UINT64_MAX-3;
    check(run(3) == 0, "wrap");

    // Hot grant must come from one writable allocation only. The two
    // base registers may alias, point elsewhere, or wrap independently.
    r[4] = r[5] = data+8192-8;
    r[0] = 4321;
    check(run(8) == 2 && r[1] == r[0], "last stack slot");
    for (uint64_t invalid : {data-1, data+8192-7, UINT64_MAX-2, uint64_t{1}<<47, code}) {
        r[1] = 99;
        r[5] = invalid;
        check(run(8) == 1 && r[1] == 99 && pc == code+8*32+4, "stack reload bounds");
    }
    r[5] = r[4];
    memory.protect(data+4096,4096,4);
    r[0] = 0;
    check(run(9) == 1 && r[0] == 4321 && pc == code+9*32+4, "read-only stack");
    memory.protect(data+4096,4096,6);
    check(run(8) == 2, "new stack grant");
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+8191,1}});
    check(run(8) == 0 && run(9) == 0, "stack GPU revocation");
    memory.release_gpu_pages();
    check(run(8) == 2, "released stack");
    // Compare full blocks with one-instruction checked resumes, including
    // the dynamic return target and the exact prefix at each refusal.
    for (unsigned budget : {64u, 1u}) {
        auto execute = [&](unsigned which) {
            auto charged = run(which, 0, budget);
            while (budget == 1 && charged && dispatch.lookup(pc)) {
                check(charged < 6, "unexpected continuation");
                auto step = run(0, pc-code, 1);
                if (!step) break;
                charged += step;
            }
            return charged;
        };
        r[0] = 17;
        r[7] = 39;
        r[4] = data+64;
        check(execute(10) == 4 && r[4] == data+64 && r[1] == 39 && word(56) == 39, "aliased POP");
        r[5] = data+56;
        memory.protect(data,4096,4);
        r[1] = 88;
        check(execute(11) == 2 && pc == code+11*32+7 && r[0] == 39 && word(56) == 39, "read before refused write");
        memory.protect(data,4096,6);
        check(run(11,7) == 1 && word(56) == 88, "resume write");
        r[0] = data+56;
        check(execute(12) == 3 && r[4] == data+56 && r[1] == 88, "POP RSP pivot");
        r[5] = data+4088;
        r[0] = 123;
        memory.fence_gpu_pages(std::array{GpuWriteRange{data+4096,1}});
        check(execute(13) == 4 && pc == code+13*32+14 && r[1] == 123 && word(4088) == 123, "crossing fence");
        memory.release_gpu_pages();
        r[0] = 321;
        check(run(13,14) == 1 && word(4088) == 123, "no repeated store on resume");
        r[4] = data+64;
        check(execute(14) == 6 && pc == code+14*32+13 && r[4] == data+64 && r[0] == pc, "CALL and RET slot");
    }
    const auto push = code+10*32;
    r[0] = 73;
    check(run(10,0,64,push+4) == 0 && pc == push && r[4] == data+64, "service overlap");
    check(run(10,0,2) == 2 && pc == push+4 && r[4] == data+56, "short PUSH prefix");
    memory.protect(data,4096,4);
    check(run(10,4) == 0 && pc == push+4 && word(56) == 73, "revoked alias");
    memory.protect(data,4096,6);
    check(run(10,4) == 2 && r[4] == data+64 && r[1] == 39, "resume without second PUSH");
    r[4] = r[5] = data+56;

    // Compare a full block with one-instruction resumes, which bypass all
    // grouped operands. Include the refused instruction in the reference run.
    auto resume = [&](unsigned budget, uint64_t service = 0) {
        return run(0, pc-code, budget, service);
    };
    auto compare = [&](unsigned which, uint64_t base, unsigned retired, unsigned end) {
        pc = code + which * 32;
        r[7] = base;
        const auto initial = std::to_array(r);
        const auto status = flags;
        std::array<uint8_t,8192> before, expected;
        std::copy_n(host, before.size(), before.begin());
        for (unsigned i = 0; i < retired; ++i) check(resume(1) == 1, "checked data step");
        if (dispatch.lookup(pc)) check(!resume(1), "checked data refusal");
        check(pc == code + which * 32 + end, "checked data PC");
        const auto next = pc;
        const auto regs = std::to_array(r);
        const auto result = flags;
        std::copy_n(host, expected.size(), expected.begin());
        std::copy(before.begin(), before.end(), host);
        std::copy(initial.begin(), initial.end(), r);
        flags = status;
        const auto charges = dispatch.charges;
        check(run(which) == retired && dispatch.charges == charges + retired && pc == next &&
              flags == result && regs == std::to_array(r) &&
              std::equal(expected.begin(), expected.end(), host), "data span differential");
    };
    const uint64_t seed = 0x1122334455667788ULL;
    std::memcpy(host, &seed, sizeof(seed));
    memory.map(data+12288,4096,6);
    for (bool offsets : {false, true}) {
        dispatch.data_offsets = offsets;
        compare(16, data+4094, 5, 13);  // unaligned INC straddles pages
        compare(16, data+8188, 3, 7);   // second pair in a hole
        memory.protect(data+4096,4096,4);
        compare(16, data+4092, 3, 7);   // valid INC before a protected store
        memory.protect(data+4096,4096,6);
        memory.protect(data,4096,4);
        compare(17, data+4088, 5, 14);  // read-only prefix, writable tail
        compare(17, data+128, 3, 8);    // no write upgrade
        memory.protect(data,4096,6);
    }
    r[6] = data+128;
    r[3] = 0x12345678;
    compare(19, r[6], 4, 9);
    check(r[0] != r[3] && r[1] == r[3], "aliased store order");
    compare(20, UINT64_MAX, 3, 15);
    check(r[0] == word(0) && r[1] == word(4), "wrapped base");
    compare(21, data, 3, 7);
    check(r[0] == word(0) && r[1] == word(128), "partial base replacement");
    for (auto target : {data+128, data+8192}) {
        std::memcpy(host, &target, sizeof(target));
        const bool hole = target == data+8192;
        compare(18, data, hole ? 2 : 4, hole ? 6 : 11);
        check(r[7] == target, "pointer replacement");
    }

    // Hand the exact fault PC back to the owner. INC makes replay visible.
    const auto prior = word(4092);
    memory.fence_gpu_pages(std::array{GpuWriteRange{data+4096,1}});
    arm_native::Worker worker;
    auto fault = [&] { compare(16, data+4092, 3, 7); };
    worker.invoke(fault);
    memory.release_gpu_pages();
    const auto charges = dispatch.charges;
    check(!resume(2,pc) && resume(2) == 2 && dispatch.charges == charges+2 && pc == code+16*32+13 &&
          word(4092) == prior+1 && word(4096) == prior+1, "data resume replayed prefix");
    memory.discard_unpublished(data,8192);
    memory.map(data,8192,5);
    check(run(8) == 0 && run(9) == 0, "stack remapped as executable");
} catch (const std::exception& e) {
    std::fprintf(stderr, "native_spans %s\n",e.what());
    return 1;
}
