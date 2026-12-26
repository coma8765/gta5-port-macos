// Exercise the same private Machine helpers used by generated blocks.
#include "arm_native.cpp"

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("native memory statistics mismatch");
}

static PS5_ARM_BLOCK void probe(Machine& m) {
    auto data = m.r[0];
    auto* base = m.stack_ram<true, false>(data, 8);
    if (!base) return;
    check(m.stack_ram<false, false>(data, 4) == base);
    check(m.stack_ram<false, true>(data, 4) == base);
    check(m.ram<false>(data, 4) == base);
    auto read = m.operand<false>(data, base, 0, 4, false);
    check(m.ram<false>(read, 4) == base && !m.ram<true>(read, 4));
    check(m.ram<false>(m.fixed_read(data), 4) == base);
    check(m.ram<false>(m.fixed_read(data + 4096), 8) == base + 4096);
    check(!m.ram<false>(m.fixed_read(data + 8192), 4));
    check(m.ram<false>(m.fixed_read(data + 4094), 4) == base + 4094);
    m.commit(m.pc + 1, m.left - 1);
}

int main() {
    FexMemory memory;
    Dispatcher dispatcher;
    for (auto span : spans)
        std::memcpy(memory.map(span.pc, 4096, 5), span.bytes.data(), span.bytes.size());
    uint64_t regs[16]{4096};
    memory.map(regs[0], 8192, 6);
    auto run = [&] {
        uint64_t pc = spans[0].pc;
        uint8_t lo[256]{}, hi[256]{}, cancel{};
        uint32_t mxcsr = 0x1f80, flags = 2;
        uint16_t dirty{};
        return dispatcher.execute(probe, memory, regs, lo, hi, mxcsr, dirty, flags, pc, 1, 0, 0, cancel);
    };
    auto& s = dispatcher.memory_stats;
    check(run() == 1 && !memory.native_stats && s.charges == 1);
    check(s.direct_hits == 1 && s.direct_misses == 1 && s.stack_hits == 1 && s.stack_misses == 2);
    check(s.stack_window_hits == 1 && s.window_hits == 3 && s.window_misses == 1 && !s.window_failures);
    check(s.ordinary4 == 2 && s.ordinary8 == 1 && s.ordinary_fills == 2 && s.ordinary_failures == 1);
    check(s.fills == 3 && s.region_searches == 3);
    dispatcher.report_memory(1);
    memory.protect(regs[0], 4096, 4);
    check(memory.ordinary_read(regs[0], 4) && !s.fills);
    check(run() == 0 && !s.charges && !s.stack_hits && s.stack_misses == 1);
    check(!s.stack_window_hits && !s.window_hits && s.window_misses == 1 && s.window_failures == 1);
    check(!s.ordinary4 && !s.ordinary_fills && s.fills == 1 && !s.region_searches);
    dispatcher.report_memory(2);

    // Identical permissions after revocation must still force a new grant.
    memory.protect(regs[0], 8192, 6);
    check(run() == 1 && s.window_misses == 1 && s.window_hits == 3);
    s = {};
    check(run() == 1 && !s.window_misses && s.window_hits == 4);
    s = {};
    const GpuWriteRange pending[] = {{regs[0] + 1, 1}};
    memory.fence_gpu_pages(pending);
    memory.release_gpu_pages();
    check(run() == 1 && s.window_misses == 1 && s.window_hits == 3);
}
