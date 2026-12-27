// Exercise the private Machine entry used by generated integer instructions.
#include "arm_native.cpp"
#include <array>
#include <cstdio>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

namespace {
constexpr uint64_t page = 4096, base = 128 * page, end = 1ULL << 47;

void check(bool ok) {
    if (!ok) throw std::runtime_error("native scalar read mismatch");
}

struct Fixture {
    FexMemory memory;
    WindowCache windows, reference;
    uint8_t cancel{};
    uint64_t regs[16]{};
    Machine m{memory, windows, regs, nullptr, nullptr, 0, 0, 0, 0, 0, 2, cancel};
    unsigned accepted{}, denied{};

    template<unsigned Width>
    void compare(uint64_t address) {
        const auto* old = reference.select(address).access<false>(memory, address, Width);
        const auto* oracle = address <= end - Width ? memory.ordinary_read(address, Width) : nullptr;
        check(old == oracle);
        uint64_t expected = UINT64_MAX;
        if (old) {
            expected = 0;
            std::memcpy(&expected, old, Width);
        }
        for (unsigned i = 0; i < 2; ++i) {
            uint64_t value = UINT64_MAX;
            check(m.read(address, Width, value) == bool(oracle));
            check(value == expected);
            ++(old ? accepted : denied);
        }
    }
    void sweep() {
        for (uint64_t p : {uint64_t{0}, base, base + page, base + 2*page, base + 3*page,
                           2*base, 3*base, end - page, end}) {
            for (int d = -9; d <= 9; ++d) {
                compare<8>(p+d);
                compare<4>(p+d);
                compare<2>(p+d);
                compare<1>(p+d);
            }
        }
    }
};
}

int main() {
    Fixture f;
    auto& mem = f.memory;
    f.sweep();
    auto* bytes = mem.map(base, 3*page, 6);
    std::memset(bytes, 0xd7, 3*page);
    mem.map(base + 3*page, page, 4);
    mem.map(0, page, 4);
    mem.map(2*base, page, 5);
    mem.map(3*base, page, 2);
    mem.map(end - page, 2*page, 6);
    f.sweep();
    mem.protect(base + page, page, FexMemory::gpu_only);
    f.sweep();
    mem.protect(base + page, page, 4);
    f.sweep();
    mem.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{base + page + 7, 1}}});
    f.sweep();
    mem.release_gpu_pages();
    f.sweep();
    mem.unmap_data(base + page, page, []{});
    f.sweep();
    *mem.map(base + page, page, 4) = 19;
    f.sweep();
    mem.discard_unpublished(base + page, page);
    f.sweep();

    // The operand can alias the input register. The first failed load
    // leaves that register and all subsequent destinations unchanged.
    for (unsigned fail = 0; fail <= 4; ++fail) {
        constexpr unsigned widths[] = {8, 4, 2, 1};
        for (unsigned i = 0; i < 4; ++i) f.regs[i] = base + (i == fail ? page : 1);
        unsigned i = 0;
        for (; i < 4 && f.m.read(f.regs[i], widths[i], f.regs[i]); ++i) {}
        check(i == fail);
        for (i = 0; i < 4; ++i) {
            uint64_t expected = base + (i == fail ? page : 1);
            if (i < fail) {
                expected = 0;
                std::memcpy(&expected, bytes + 1, widths[i]);
            }
            check(f.regs[i] == expected);
        }
    }
    uint64_t value = 17;
    check(!f.m.read(base, 0, value) && !f.m.read(base, 9, value) && value == 17);
    check(f.m.read(base, 3, value) && value == 0xd7d7d7);
    value = 17;
    FexMemory other;
    check(!f.windows.select(base).read_scalar<1>(other, base, value) && value == 17);
    check(f.m.write(base, 1, 11) && f.m.read(base, 1, value) && value == 11);
    check(!f.m.read(f.m.operand<false>(base, bytes, 0, 2, false), 4, value) && value == 11);
    check(f.m.read(f.m.fixed_read(base), 4, value) && value == 0xd7d7d70b);
    check(f.accepted && f.denied);
    std::printf("scalar accepted=%u denied=%u\n", f.accepted, f.denied);
}
