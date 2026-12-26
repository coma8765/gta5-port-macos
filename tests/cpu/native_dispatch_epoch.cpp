// Exercise the real dispatch boundary with the synthetic native_trace.hpp text.
#include "arm_native.cpp"
#include <chrono>
#include <string_view>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

static void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

static void install(FexMemory& memory) {
    for (auto span : spans)
        std::memcpy(memory.map(span.pc, 4096, 5), span.bytes.data(), span.bytes.size());
}

struct Driver {
    Dispatcher dispatcher;
    uint64_t r[16]{};
    uint8_t lo[256]{}, hi[256]{}, cancel{};
    uint32_t mxcsr = 0x1f80, flags = 2;
    uint16_t dirty{};

    uint64_t run(FexMemory& memory, Block block) {
        uint64_t pc = spans[0].pc;
        auto retired = dispatcher.execute(block, memory, r, lo, hi, mxcsr, dirty,
                                          flags, pc, 1, 0, 0, cancel);
        check(pc == spans[0].pc + retired, "imprecise exit");
        return retired;
    }
};

static PS5_ARM_BLOCK void probe(Machine& m) {
    const auto addr = m.r[0];
    const auto width = static_cast<unsigned>(m.r[1]);
    auto* p = m.r[2] ? m.ram<true>(addr, width) : m.ram<false>(addr, width);
    if (!p) return m.refuse(m.pc, m.left);
    m.r[3] = reinterpret_cast<uintptr_t>(p);
    m.commit(m.pc + 1, m.left - 1);
}

constexpr uint64_t page = 4096, base = 4 * page;
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
static PS5_ARM_BLOCK void callback(Machine& m) {
    check(m.ram<true>(base, 8), "callback grant");
    auto rejected = [](auto action, std::string_view reason = "active_native_dispatch") {
        try { action(); }
        catch (const std::logic_error& e) {
            check(std::string_view(e.what()) == reason, "wrong rejection");
            return;
        }
        throw std::runtime_error("mutation accepted");
    };
    rejected([&] { m.memory.protect(base, page, 4); });
    rejected([&] { m.memory.fence_gpu_pages({}); });
    rejected([&] { m.memory.release_gpu_pages(); });
    rejected([&] { m.memory.discard_unpublished(base, 2 * page); });
    rejected([&] { m.memory.map(10 * page, page, 6); });
    rejected([&] { m.memory.bump_text_epoch(); });
    Driver nested;
    rejected([&] { nested.run(m.memory, probe); }, "nested_native_dispatch");
    check(!nested.dispatcher.validations, "nested memory validated");
    auto& outer = *reinterpret_cast<Driver*>(m.r[4]);
    auto& other = *reinterpret_cast<FexMemory*>(m.r[5]);
    const auto validations = outer.dispatcher.validations;
    rejected([&] { outer.run(other, probe); }, "nested_native_dispatch");
    FexMemory invalid;
    rejected([&] { outer.run(invalid, probe); }, "nested_native_dispatch");
    check(outer.dispatcher.validations == validations, "replaced outer validation");
    check(m.ram<true>(base, 8), "lost outer grant");
    throw std::runtime_error("synthetic unwind");
}
#endif

static void verify() {
    FexMemory a, b;
    Driver driver;
    WindowCache reference;
    check(!driver.run(a, probe), "invalid text");
    install(a);
    install(b);
    a.map(base, 2 * page, 6);
    b.map(base, 2 * page, 4);
    auto visit = [&](FexMemory& memory, uint64_t addr, unsigned width, bool write, bool allowed) {
        auto& w = reference.select(addr);
        auto* expected = write ? w.access<true>(memory, addr, width)
                               : w.access<false>(memory, addr, width);
        check(bool(expected) == allowed, "reference permission");
        driver.r[0] = addr;
        driver.r[1] = width;
        driver.r[2] = write;
        driver.r[3] = 0;
        check(driver.run(memory, probe) == allowed &&
              driver.r[3] == reinterpret_cast<uintptr_t>(expected), "dispatch mismatch");
    };
    visit(a, base, 8, true, true);
    visit(a, base + page, 8, true, true);
    visit(b, base, 8, true, false);
    visit(b, base + page, 8, false, true);
    visit(a, base, 8, true, true);
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
    driver.r[4] = reinterpret_cast<uintptr_t>(&driver);
    driver.r[5] = reinterpret_cast<uintptr_t>(&b);
    try {
        driver.run(a, callback);
        check(false, "missing unwind");
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "synthetic unwind", "callback failure");
    }
#endif
    const auto edge = base + page - 4;
    a.protect(base + page, page, 4);
    visit(a, edge, 8, false, true);
    visit(a, edge, 8, true, false);
    visit(a, edge, 4, true, true);
    visit(a, edge, 5, true, false);
    visit(a, edge, 8, false, true);
    visit(a, edge, 8, true, false);
    a.protect(base, 2 * page, 6);
    visit(a, edge, 8, true, true);
    visit(a, base + page, 8, true, true);
    const GpuWriteRange ranges[] = {{base + page + 99, 1}};
    a.fence_gpu_pages(ranges);
    visit(a, edge, 8, false, false);
    visit(a, base + page, 8, true, false);
    visit(a, edge, 4, true, true);
    a.release_gpu_pages();
    visit(a, edge, 8, true, true);
    visit(a, base, 0, false, false);
    visit(a, base, ~0u, true, false);
    visit(a, base + 2 * page - 1, 1, true, true);
    a.map(base + 2 * page, page, 6);
    visit(a, base + 2 * page - 1, 2, false, false);
    a.discard_unpublished(base, 2 * page);
    visit(a, base, 8, false, false);
    a.map(base, 2 * page, 4);
    visit(a, base, 8, true, false);
    visit(a, base, 8, false, true);
    visit(a, spans[0].pc, 1, false, false);
    constexpr auto end = uint64_t{1} << 47;
    a.map(end - page, 2 * page, 6);
    visit(a, end - 8, 8, true, true);
    visit(a, end - 8, 9, false, false);
    visit(a, end, 1, false, false);
    visit(a, UINT64_MAX, 2, true, false);
}

// Reuse 64 pages, alternating a conflicting page every 256 visits.
static PS5_ARM_BLOCK void batch(Machine& m) {
    auto sum = m.r[0];
    const auto end = m.r[1] + m.r[2];
    for (auto i = m.r[1]; i < end; ++i) {
        auto slot = (i * 37) % 64;
        if (!slot && (i & 256)) slot += 128;
        const auto addr = base + slot * page + ((i * 24) % page);
        auto* p = (i & 7) ? m.ram<false>(addr, 8) : m.ram<true>(addr, 8);
        if (!p) return;
        sum += *p;
        if (!(i & 7)) *p = static_cast<uint8_t>(sum);
    }
    m.r[0] = sum;
    m.r[1] = end;
    m.commit(m.pc + 1, m.left - 1);
}

int main(int argc, char** argv) {
    verify();
    if (argc != 2 || std::string_view(argv[1]) != "--bench") return 0;
#ifdef PS5_EXPERIMENT_ARM_DISPATCH_EPOCH
    constexpr auto mode = "bound";
#else
    constexpr auto mode = "ordinary";
#endif
    for (unsigned visits : {1u, 8u, 32u, 128u, 512u}) {
        FexMemory memory;
        install(memory);
        // Uniform allocations grant their entire extent. Use a second
        // allocation so slot zero really does miss on each changeover.
        std::memset(memory.map(base, 64 * page, 6), 1, 64 * page);
        std::memset(memory.map(base + 128 * page, page, 6), 1, page);
        Driver driver;
        driver.r[2] = visits;
        constexpr unsigned count = 1u << 22;
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        for (unsigned i = 0; i < count; i += visits)
            check(driver.run(memory, batch) == 1, "batch exit");
        const auto ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
        std::printf("%s visits/execute=%u ns/visit=%.3f checksum=%llu\n",
                    mode, visits, ns / count, static_cast<unsigned long long>(driver.r[0]));
    }
}
