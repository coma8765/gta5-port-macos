// Exercise the same private Machine helpers used by generated blocks.
#include <array>
#include <cstdint>
#define PS5_ARM_FIXED_READ_PLAN 1
namespace ps5::cpu::arm_native {
static constexpr std::array<uint64_t, 2> fixed_read_pages{4096, 12288};
}
#define PS5_ARM_DATA_OFFSETS 1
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
    check(m.stack_ram<false, false>(data, 4, 1) == base);
    check(m.stack_ram<false, true>(data, 4, 2) == base);
    check(m.ram<false>(data, 4) == base);
    auto read = m.operand<false>(data, base, 0, 4, false);
    check(m.ram<false>(read, 4) == base && !m.ram<true>(read, 4));
    check(m.ram<false>(m.fixed_read(data), 4) == base);
    check(m.ram<false>(m.fixed_read(data + 4096), 8) == base + 4096);
    check(!m.ram<false>(m.fixed_read(data + 8192), 4));
    check(m.ram<false>(m.fixed_read(data + 4094), 4) == base + 4094);
    if (m.data_offsets) {
        auto* span = m.proven_ram<false>(data, 8, 16);
        check(span == base + 8);
        for (unsigned off : {0u, 8u})
            check(m.ram<false>(m.operand<false, true>(data+8+off, span, off, 8, false), 8) == span+off);
        for (auto off : {0, 0, 4, 8192}) {
            m.inventory(Machine::Kind::first, 1, 3);
            check(bool(m.ram<false>(data + off, 4)) == (off != 8192));
        }
        m.inventory(Machine::Kind::replacing, 2, 3);
        check(m.ram<false>(data, 8) == base);
        m.inventory(Machine::Kind::indexed, 3, 3, true);
        check(m.ram<false>(data, 4) == base);
        check(m.ram<true>(data, 8) == base);
        // The wrapped address would map successfully in the checked path.
        check(!m.affine_ram<false>(UINT64_MAX, 4097, 4));
        check(m.ram<false>(m.affine_operand<false>(data, nullptr, 0, 4, false), 4) == base);
    }
    m.commit(m.pc + 1, m.left - 1);
}

int main() {
    unsetenv("PS5_EXPERIMENT_ARM_DATA_OFFSETS");
    FexMemory memory;
    Dispatcher dispatcher;
    check(dispatcher.data_offsets);
    dispatcher.data_offsets = false;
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
    dispatcher.data_offsets = true;
    memory.protect(regs[0], 4096, 6);
    check(run() == 1);
    check(s.stack.accesses == 1 && s.stack.bytes == 4 && s.stack.validations == 3 && s.stack.refills == 1);
    check(s.sp.single == 1 && !s.sp.grouped && s.sp.probes == 1);
    check(!s.bp.single && s.bp.grouped == 1 && !s.bp.probes);
    check(s.fixed.accesses == 3 && s.fixed.bytes == 16 && s.fixed.validations == 4 && s.fixed.denials == 1);
    check(s.affine.accesses == 3 && s.affine.bytes == 20 && s.affine.validations == 3 && s.affine.denials == 1);
    check(s.arbitrary.accesses == 7 && s.arbitrary.bytes == 36 && s.arbitrary.validations == 8);
    for (auto kind : {Machine::Kind::first, Machine::Kind::object, Machine::Kind::changing,
                      Machine::Kind::replacing, Machine::Kind::indexed, Machine::Kind::stack}) {
        const auto index = static_cast<size_t>(kind);
        check(s.dynamic[index].accesses == 1 && s.graphs.at(3)[index].accesses == 1);
        check(s.dynamic[index].denials == (kind == Machine::Kind::changing));
    }
    check(s.dynamic[static_cast<size_t>(Machine::Kind::other)].accesses == 1);
    check(s.proven.accesses == 2 && s.proven.bytes == 16 &&
          s.proven.validations == 1 && !s.proven.denials);
    check(s.fills == s.stack.refills + s.fixed.refills + s.affine.refills + s.arbitrary.refills);
    dispatcher.report_memory(3);
    check(s.graphs.empty() && s.previous.empty());
    check(!s.stack.accesses && !s.fixed.bytes && !s.affine.validations && !s.arbitrary.refills);
    check(!s.proven.accesses && !s.proven.bytes && !s.proven.validations && !s.proven.denials);
    check(!s.sp.single && !s.sp.probes && !s.bp.grouped);

    WindowCache windows;
    uint8_t cancel{};
    Machine m{memory, windows, nullptr, nullptr, nullptr, 0, 0, 0, 0, 0, 2, cancel};
    memory.native_stats = &s;
    m.direct_memory = m.data_offsets = true;
    check(m.ram<false>(m.fixed_read<4096, true>(), 4));
    check(m.ram<false>(m.fixed_read<4100, true>(), 8));
    check(!m.ram<false>(m.fixed_read<12288, true>(), 4));
    check(s.pages.validations == 2 && s.pages.denials == 1 && s.pages.accesses == 2 && s.pages.bytes == 12);
    check(s.fixed.accesses == 2 && s.fixed.validations == 2 && s.direct_hits == 2);
    check(s.arbitrary.validations == 1 && s.arbitrary.denials == 1 && !s.arbitrary.accesses);
    // A compiled service can change permissions without leaving Machine.
    // Neither base may keep a writable grant across that boundary.
    m.r = regs;
    regs[4] = regs[5] = 4096;
    check(m.stack_ram<true, false>(regs[4], 8) && m.stack_ram<true, true>(regs[5], 8));
    NativeScalarService calls{.max_calls=1};
    ScalarRun scalar{calls, 8, &memory, [](ScalarRun& run, uint64_t, uint64_t, uint64_t,
                                         uint64_t rsp, uint8_t*) {
        static_cast<FexMemory*>(run.owner)->protect(rsp, 4096, 4);
        run.target = 123;
        return true;
    }};
    m.scalar = &scalar;
    m.left = 3;
    m.pc = 100;
    m.try_service(1, 2);
    check(calls.completed == 1 && scalar.closed == 6 && m.pc == 123 && m.left == 8 && regs[4] == 4104);
    check(!m.stack_ram<true, false>(regs[4], 8) && !m.stack_ram<true, true>(regs[5], 8));
    check(m.stack_ram<false, false>(regs[4], 8) && m.stack_ram<false, true>(regs[5], 8));
    memory.native_stats = nullptr;
}
