// Two synthetic fixed pages, deliberately in reverse address order.
#include <array>
#include <cstdint>
#define PS5_ARM_FIXED_READ_PLAN 1
namespace ps5::cpu::arm_native {
static constexpr std::array<uint64_t, 2> fixed_read_pages{0x201000, 0x200000};
}
#include "arm_native.cpp"

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, page = 4096;
void check(bool ok) {
    if (!ok) throw std::runtime_error("fixed page proof mismatch");
}

static PS5_ARM_BLOCK void probe(Machine& m) {
    // Every dispatch, including one on the same owner, starts empty.
    check(m.page_grants[0] == nullptr && m.page_grants[1] == nullptr);
    check(m.enter(code, 3, 3));
    if (!m.read(m.fixed_read<data + 8>(), 8, m.r[0])) {
        check(m.page_grants[1] == nullptr);
        return m.refuse(code, m.left);
    }
    check(m.page_grants[1] && !m.page_grants[0]);
    // An aliased write must be visible even when the page grant is reused.
    if (!m.write(data + 8, 4, 0x12345678)) return m.refuse(code + 1, m.left - 1);
    check(m.read(m.fixed_read<data + 8>(), 4, m.r[1]));
    if (!m.read(m.fixed_read<data + page>(), 8, m.r[2])) {
        check(!m.page_grants[0]);
        return m.refuse(code + 2, m.left - 2);
    }
    check(m.page_grants[0] && m.page_grants[1]);
    m.commit(code + 3, 0);
}

void setup(FexMemory& memory) {
    std::memcpy(memory.map(code, page, 5), image, sizeof(image));
}

void run(Dispatcher& d, FexMemory& mem, unsigned done) {
    auto* first = mem.ordinary_read(data + 8, 8);
    auto* second = mem.ordinary_read(data + page, 8);
    uint64_t old = 0, next = 0;
    if (first) std::memcpy(&old, first, 8);
    if (second) std::memcpy(&next, second, 8);
    uint64_t regs[16]{7, 8, 9}, pc = code;
    uint8_t cancel = 0;
    uint16_t dirty = 0;
    uint32_t flags = 2, mxcsr = 0x1f80;
    const auto n = d.execute(probe, mem, regs, nullptr, nullptr, mxcsr, dirty,
                             flags, pc, 3, 0, 0, cancel);
    check(n == done && pc == code + done && flags == 2 && !dirty);
    check(regs[0] == (done ? old : 7) && regs[1] == (done >= 2 ? 0x12345678 : 8));
    check(regs[2] == (done == 3 ? next : 9));
}
}

int main() {
    Dispatcher dispatch;
    FexMemory mem, other;
    setup(mem);
    setup(other);
    run(dispatch, mem, 0);
    auto* bytes = mem.map(data, 2*page, 6);
    bytes[8] = 17;
    bytes[page] = 91;
    run(dispatch, mem, 3);
    run(dispatch, other, 0);
    other.map(data, page, 6)[8] = 12;
    other.map(data + page, page, 5);
    run(dispatch, other, 2);
    mem.protect(data, page, 4);
    run(dispatch, mem, 1);
    mem.protect(data, page, FexMemory::gpu_only);
    run(dispatch, mem, 0);
    mem.protect(data, page, 6);
    mem.fence_gpu_pages(std::array<GpuWriteRange, 1>{{{data + 2*page - 1, 1}}});
    run(dispatch, mem, 2);
    mem.release_gpu_pages();
    run(dispatch, mem, 3);
    mem.unmap_data(data + page, page, []{});
    run(dispatch, mem, 2);
    mem.map(data + page, page, 4)[0] = 0xcd;
    run(dispatch, mem, 3);
    mem.discard_unpublished(data + page, page);
    run(dispatch, mem, 2);

    WindowCache windows;
    uint8_t cancel{};
    Machine m{mem, windows, nullptr, nullptr, nullptr, 0, 0, 0, 0, 0, 2, cancel};
    uint64_t value = 13;
    check(!m.read(m.fixed_read<data + page - 4>(), 8, value) && value == 13);
    check(!m.page_grants[1]);
    check(m.read(m.fixed_read<data + page - 4>(), 4, value) && m.page_grants[1]);
    check(!m.read(m.fixed_read<data + page - 4>(), 8, value));
    check(!m.read(m.fixed_read<1ULL << 47>(), 4, value));
    check(m.read(m.fixed_read<data + 8>(), 2, value) && value == 0x5678);
    check(!m.read(m.fixed_read<data + 2*page>(), 4, value));
    std::puts("fixed page grants, aliases, boundaries and dispatch invalidation passed");
}
