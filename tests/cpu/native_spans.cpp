// Standalone synthetic native dispatch. No JIT or reference fallback.
#include "cpu/arm_native.hpp"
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
    auto run = [&](unsigned which, unsigned offset = 0) {
        pc = code + which * 32 + offset;
        auto b = dispatch.lookup(pc);
        check(b != nullptr, "missing entry");
        return dispatch.execute(b, memory, r, low.data(), high.data(), mxcsr, modified,
                                flags, pc, 64, 0, 0, cancel);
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
    memory.discard_unpublished(data,8192);
    memory.map(data,8192,5);
    check(run(8) == 0 && run(9) == 0, "stack remapped as executable");
} catch (const std::exception& e) {
    std::fprintf(stderr, "native_spans %s\n",e.what());
    return 1;
}
