// Two synthetic fixed pages, deliberately in reverse address order.
#include <array>
#include <cstdint>
#include <ctime>
#define PS5_ARM_FIXED_READ_PLAN 1
#define PS5_ARM_OWNER_GRAPHS 2
#define PS5_ARM_IMAGE_RANGE 0x100000, 4096
#define PS5_ARM_PROGRAM_ABI 1
#define PS5_ARM_GENERATOR_VERSION 1
// native_trace.hpp followed by the zero-filled remainder of the RX page.
#define PS5_ARM_IMAGE_SHA256 {106,31,193,20,122,67,50,182,115,132,52,60,138,11,181,111,87,17,64,122,150,176,254,48,217,143,114,63,41,120,236,46}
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

template<unsigned Width>
static void scalar_transfers() {
    FexMemory mem;
    auto* bytes = mem.map(data, 2*page, 6);
    WindowCache windows;
    uint8_t cancel{};
    Machine m{mem, windows, nullptr, nullptr, nullptr, 0, 0, 0, 0, 0, 2, cancel};
    constexpr uint64_t pattern = 0xfedcba9876543281ULL;
    constexpr uint64_t expected = pattern & (UINT64_MAX >> (64 - 8*Width));
    // Start one byte before the boundary for every multi-byte operand.
    constexpr auto offset = page - (Width > 1);
    constexpr auto addr = data + offset;
    auto transfer = [&](auto operand) {
        std::memset(bytes + offset - 1, 0xaa, 10);
        check(m.write<Width>(operand, pattern));
        check(bytes[offset - 1] == 0xaa && bytes[offset + Width] == 0xaa);
        for (unsigned i = 0; i < Width; ++i)
            check(bytes[offset + i] == uint8_t(pattern >> (8*i)));
        uint64_t value = UINT64_MAX;
        check(m.read<Width>(operand, value) && value == expected);
    };
    transfer(addr);
    auto* p = m.ram<true>(addr, Width);
    check(p == bytes + offset);
    transfer(m.operand<false>(addr, p, 0, Width, true));
    check(!m.write<Width>(m.operand<false>(addr, p, 0, Width, false), 0));
    uint64_t value = 42;
    check(!m.read<Width>(m.operand<false>(addr, p, 0, Width+1, false), value) && value == 42);

    mem.protect(data + page, page, 4);
    check(!m.write<Width>(addr, 0) && m.read<Width>(addr, value) && value == expected);
    mem.protect(data + page, page, 6);
    mem.fence_gpu_pages(std::array{GpuWriteRange{data + page, 1}});
    auto retry = m.affine_operand<false>(addr, nullptr, 0, Width, true);
    value = 42;
    check(!m.write<Width>(retry, 0) && !m.read<Width>(retry, value) && value == 42);
    mem.release_gpu_pages();
    check(m.read<Width>(addr, value) && value == expected);
    transfer(retry);
}

static PS5_ARM_BLOCK void probe(Machine& m) {
    // Every dispatch, including one on the same owner, starts empty.
    check(m.page_grants[0] == nullptr && m.page_grants[1] == nullptr);
    check(m.enter(code, 3, 3));
    if (!m.read<8>(m.fixed_read<data + 8>(), m.r[0])) {
        check(m.page_grants[1] == nullptr);
        return m.refuse(code, m.left);
    }
    check(m.page_grants[1] && !m.page_grants[0]);
    // An aliased write must be visible even when the page grant is reused.
    if (!m.write<4>(data + 8, 0x12345678)) return m.refuse(code + 1, m.left - 1);
    check(m.read<4>(m.fixed_read<data + 8>(), m.r[1]));
    if (!m.read<8>(m.fixed_read<data + page>(), m.r[2])) {
        check(!m.page_grants[0]);
        return m.refuse(code + 2, m.left - 2);
    }
    check(m.page_grants[0] && m.page_grants[1]);
    m.commit(code + 3, 0);
}

static PS5_ARM_BLOCK void ordinary(Machine& m) {
    check(m.direct_memory == bool(m.r[1]));
    check(!m.page_grants[0] && !m.page_grants[1]);
    if (!m.read<8>(m.fixed_read<data+8, true>(), m.r[0])) {
        check(!m.page_grants[1]);
        return m.refuse(code, m.left);
    }
    check(bool(m.page_grants[1]) == m.direct_memory);
    if (!m.write<4>(data+8, 0x42)) return m.refuse(code+1, m.left-1);
    check(m.read<4>(m.fixed_read<data+8, true>(), m.r[2]) && m.r[2] == 0x42);
    m.commit(code+3, 0);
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

static void ordinary_reads() {
    unsetenv("PS5_EXPERIMENT_ARM_DATA_OFFSETS");
    constexpr auto option = "PS5_EXPERIMENT_ARM_DIRECT_MEMORY";
    setenv(option, "0", 1);
    Dispatcher control;
    setenv(option, "invalid", 1);
    Dispatcher invalid;
    setenv(option, "1", 1);
    Dispatcher enabled_owner;
    unsetenv(option);
    Dispatcher candidate;
    FexMemory mem;
    setup(mem);
    auto run = [&](Dispatcher& owner, bool owned, bool enabled, unsigned done, uint64_t expected) {
        check(owner.admit(mem));
        uint64_t regs[16]{0xab, enabled}, pc = code;
        uint32_t flags = 2, mxcsr = 0x1f80;
        uint16_t dirty{};
        uint8_t cancel{};
        check(owner.execute(ordinary, mem, regs, nullptr, nullptr, mxcsr, dirty, flags,
                            pc, 3, 0, 0, cancel, false, owned) == done);
        check(pc == code+done && regs[0] == expected && !dirty && flags == 2);
    };
    mem.map(data, 2*page, 6)[8] = 23;
    run(control, true, false, 3, 23);
    run(invalid, true, false, 3, 0x42);
    run(enabled_owner, true, true, 3, 0x42);
    run(candidate, false, false, 3, 0x42);
    run(candidate, true, true, 3, 0x42);
    mem.protect(data, page, 4);
    run(candidate, true, true, 1, 0x42);
    const std::array<GpuWriteRange,1> fence{{{data+page-1,1}}};
    mem.watch_gpu_reads(fence);
    run(candidate, true, true, 0, 0xab);
    mem.watch_gpu_reads({});
    mem.fence_gpu_pages(fence);
    run(candidate, true, true, 0, 0xab);
    mem.release_gpu_pages();
    mem.unmap_data(data, page, []{});
    run(candidate, true, true, 0, 0xab);
    mem.map(data, page, 6)[8] = 29;
    run(candidate, true, true, 3, 29);
    FexMemory changed;
    changed.map(code, page, 5)[0] = 0xcc;
    check(!candidate.admit(changed));
    run(candidate, true, true, 3, 0x42);
}

// ADD RAX,[RIP+0x100001], JMP back. Time only the call and its body.
// The two cases share the same block, fixed read specialization and state.
[[gnu::noinline]] static PS5_ARM_BLOCK void linked_add(Machine& m) {
    if (!m.enter(code, 9, 2)) return;
    uint64_t word;
    if (!m.read<8>(m.fixed_read<data + 8>(), word)) return m.refuse(code, m.left);
    m.r[0] = m.add(m.r[0], word, 64, false);
    m.commit(code, m.left - 2);
}

static PS5_ARM_BLOCK void progress_block(Machine& m) {
    if (m.pc == code) return m.refuse(m.pc, m.left);
    m.commit(m.pc + 1, m.left - 1);
}

static void owner_progress() {
    static constexpr uint8_t bytes[]{0x90, 0x90, 0x90, 0x90, 0xcc};
    static constexpr Span text[]{{code, bytes}};
    static constexpr Entry entries[]{{code, progress_block}, {code + 2, progress_block}};
    FexMemory mem;
    std::memcpy(mem.map(code, page, 5), bytes, sizeof(bytes));
    Program program{text, entries};
    program.descriptor.ownership = Ownership::owner;
    program.descriptor.image = {code, sizeof(bytes)};
    CC_SHA256(bytes, sizeof(bytes), program.descriptor.image.sha256.data());
    Dispatcher d(std::make_shared<const Program>(program));
    check(d.admit(mem));
    uint8_t cancel{};
    auto step = [](void*, Bank& bank) {
        ++bank.pc;
        --bank.left;
        return true;
    };
    for (bool trace : {false, true}) {
        d.trace_links = trace;
        Bank bank{.pc = code, .left = 5};
        check(d.run(bank, mem, 0, 0, cancel, false, false, nullptr, step) == arm_native::Exit::service);
        check(bank.pc == code + 5 && !bank.left);
        const auto& p = d.progress;
        check(p.zero == trace && p.refusals == trace && p.missing == 2u * trace);
        check(p.steps == 3u * trace && p.reentries == trace && p.dynamic_misses == trace);
    }
    Bank bank{.pc = code + 1, .left = 1};
    check(d.run(bank, mem, 0, 0, cancel, false, false, nullptr,
                [](void*, Bank&) { return false; }) == arm_native::Exit::unsupported);
    check(d.progress.missing == 3 && d.progress.steps == 3 && bank.left == 1);
}

static void benchmark() {
    static constexpr uint8_t bytes[]{0x48, 0x03, 0x05, 0x01, 0x00, 0x10, 0x00, 0xeb, 0xf7};
    static constexpr Span text[]{{code, bytes}};
    static constexpr Entry entries[]{{code, linked_add}};
    FexMemory mem;
    std::memcpy(mem.map(code, page, 5), bytes, sizeof(bytes));
    mem.map(data, page, 6)[8] = 3;
    Program program{text, entries};
    program.descriptor.ownership = Ownership::owner;
    program.descriptor.image = {code, sizeof(bytes)};
    CC_SHA256(bytes, sizeof(bytes), program.descriptor.image.sha256.data());
    Dispatcher d(std::make_shared<const Program>(program));
    check(d.admit(mem));
    const auto entry = d.lookup(code);
    check(entry != nullptr);
    constexpr uint64_t calls = 262144;
    std::array<uint64_t, 31> direct{}, bound{};
    auto sample = [&](bool resolved) {
        WindowCache windows;
        uint64_t regs[16]{};
        uint8_t cancel{};
        Machine m{mem, windows, regs, nullptr, nullptr, 0, code, 2*calls, 0, 0, 2, cancel};
        m.owned = true;
        const auto start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        if (resolved) {
            for (uint64_t i=0; i<calls; ++i) entry(m);
        } else {
            for (uint64_t i=0; i<calls; ++i) linked_add(m);
        }
        const auto elapsed = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - start;
        check(m.blocks == calls && regs[0] == 3*calls && !m.left && m.pc == code &&
              m.page_grants[1] && d.validations == 1);
        return elapsed;
    };
    sample(false);
    sample(true);
    for (size_t i=0; i<direct.size(); ++i) {
        const auto first = sample(i%2);
        const auto second = sample(!(i%2));
        direct[i] = i%2 ? second : first;
        bound[i] = i%2 ? first : second;
    }
    std::ranges::sort(direct);
    std::ranges::sort(bound);
    std::printf("calls=%llu samples=%zu direct_median_ns=%llu direct_p95_ns=%llu "
                "bound_median_ns=%llu bound_p95_ns=%llu validations=%llu\n",
                calls, direct.size(), direct[15], direct[29], bound[15], bound[29], d.validations);
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--benchmark") {
        benchmark();
        return 0;
    }
    scalar_transfers<1>();
    scalar_transfers<2>();
    scalar_transfers<4>();
    scalar_transfers<8>();
    ordinary_reads();
    owner_progress();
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
    check(!m.read<8>(m.fixed_read<data + page - 4>(), value) && value == 13);
    check(!m.page_grants[1]);
    check(m.read<4>(m.fixed_read<data + page - 4>(), value) && m.page_grants[1]);
    check(!m.read<8>(m.fixed_read<data + page - 4>(), value));
    check(!m.read<4>(m.fixed_read<1ULL << 47>(), value));
    check(m.read<2>(m.fixed_read<data + 8>(), value) && value == 0x5678);
    check(!m.read<4>(m.fixed_read<data + 2*page>(), value));
    m.direct_memory = true;
    check(!m.read<8>(m.fixed_read<data + page - 4, true>(), value));
    check(!m.read<8>(m.fixed_read<UINT64_MAX - 2, true>(), value));
    std::puts("fixed page grants, aliases, boundaries and dispatch invalidation passed");
}
