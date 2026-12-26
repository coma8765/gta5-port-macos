// Synthetic generated-block ABI, independent of any private native image.
#include "arm_native.cpp"

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("native window replay mismatch");
}

static constexpr uint64_t data_base = 4096;
static constexpr uint64_t crossing = data_base + 4094;

static PS5_ARM_BLOCK void probe(Machine& m) {
    auto* base = m.stack_ram<true, false>(data_base, 8);
    check(base && m.stack_ram<false, false>(data_base, 4) == base);
    check(m.ram<false>(m.fixed_read(data_base), 4) == base);
    check(m.ram<false>(m.fixed_read(crossing), 4) == base + 4094);
    check(m.ram<false>(m.operand<false>(data_base, base, 0, 4, false), 4) == base);
    for (unsigned i = 0; i < 580; ++i) {
        check((i % 2 ? m.ram<true>(crossing, 4) : m.ram<false>(data_base, 8)) ==
              base + (i % 2 ? 4094 : 0));
    }
    m.commit(m.pc + 1, m.left - 1);
}

static PS5_ARM_BLOCK void refused(Machine& m) {
    check(!m.ram<true>(crossing, 4));
    if (!m.ram<false>(crossing, 4)) throw std::runtime_error("mixed read failed");
    check(m.ram<false>(crossing, 4) && !m.ram<true>(crossing, 4));
    check(!m.ram<false>(UINT64_MAX, 2) && !m.ram<false>(data_base, 0));
    check(!m.ram<false>(data_base + 8190, 4));
    m.refuse(m.pc, m.left);
}

struct Interrupted {};
static PS5_ARM_BLOCK void interrupted(Machine& m) {
    auto* base = m.stack_ram<true, false>(data_base, 8);
    check(base != nullptr);
    if (m.replay) {
        for (unsigned i = 0; i < 65; ++i)
            check(m.ram<true>(data_base, 4) == base);
        throw Interrupted{};
    }
    m.commit(m.pc + 1, m.left - 1);
}

int main() {
    check(setenv("PS5_ARM_WINDOW_REPLAY", "0", 1) == 0);
    check(!Dispatcher{}.replay);
    check(setenv("PS5_ARM_WINDOW_REPLAY", "1", 1) == 0);
    Dispatcher dispatcher;
    check(bool(dispatcher.replay));
    FexMemory memory;
    for (auto span : spans)
        std::memcpy(memory.map(span.pc, 4096, 5), span.bytes.data(), span.bytes.size());
    auto* bytes = memory.map(data_base, 8192, 6);
    memory.map(data_base + 8192, 4096, 6);
    auto& s = dispatcher.replay->stats;
    auto sample = [&](Block block, uint64_t retired) {
        for (unsigned attempt = 0; attempt < 4096 && !s.sampled; ++attempt) {
            uint64_t pc = spans[0].pc, regs[16]{};
            uint8_t lo[256]{}, hi[256]{}, cancel{};
            uint32_t mxcsr = 0x1f80, flags = 2;
            uint16_t dirty{};
            check(dispatcher.execute(block, memory, regs, lo, hi, mxcsr, dirty, flags, pc,
                                     1, 0, 0, cancel) == retired);
            check(pc == spans[0].pc + retired);
        }
        check(s.sampled == 1);
    };
    sample(probe, 1);
    check(s.stack == 2 && s.fixed == 2 && s.direct == 1 && !s.misses);
    check(s.hits == 580 && s.measured == 580 && s.batches == 2 && !s.rejected);
    check(s.checked_ns && s.control_ns);
    dispatcher.report_windows(1);
    check(!s.dispatches && !s.measured);
    // The exception must propagate and the entire pending batch must be
    // rejected before a frame report or the next permission change.
    bool caught = false;
    try { sample(interrupted, 1); }
    catch (const Interrupted&) { caught = true; }
    check(caught && s.sampled == 1 && s.hits == 65 && s.rejected == s.hits);
    check(!s.short_hits && !s.measured && !s.batches && !s.control_ns && !s.checked_ns);
    dispatcher.report_windows(2);
    memory.protect(data_base + 4096, 4096, 4);
    sample(refused, 0);
    check(s.denied == 5 && s.hits == s.short_hits && s.hits + s.misses == 7);
    check(!s.measured && !s.rejected && !bytes[4094] && !bytes[4096]);

    // Deliberately violate the unchanged-grant precondition in isolation.
    // A rejected batch must contribute neither time nor operations.
    WindowReplay replay;
    WindowCache windows;
    for (unsigned i = 0; i < 65; ++i)
        check(replay.access<false>(windows, memory, crossing, 4) == bytes + 4094);
    memory.protect(data_base, 4096, 4);
    replay.flush(windows, memory);
    check(replay.stats.rejected == 64 && !replay.stats.measured &&
          !replay.stats.checked_ns && !replay.stats.control_ns);
    check(!replay.access<true>(windows, memory, data_base, 4));
    check(replay.stats.denied == 1);

    // Refill the same slot after an epoch change. The backing and rights
    // are identical, so pointer equality alone cannot catch stale probes.
    for (unsigned i = 0; i < 65; ++i)
        check(replay.access<false>(windows, memory, crossing, 4) == bytes + 4094);
    GpuWriteRange fence{data_base + 8192, 1};
    memory.fence_gpu_pages({&fence, 1});
    check(windows.select(crossing).access<false>(memory, crossing, 4) == bytes + 4094);
    replay.flush(windows, memory);
    check(replay.stats.rejected == 128 && !replay.stats.measured && !replay.stats.batches);
    memory.release_gpu_pages();
}
