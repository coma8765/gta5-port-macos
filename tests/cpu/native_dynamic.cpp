// Signed, synthetic generated owner graph. Compare every register, fault
// boundary and output byte to the same graph using ordinary windows.
#include "arm_native.cpp"
#include <array>
#include <source_location>

using namespace ps5::cpu;
using namespace ps5::cpu::arm_native;

namespace {
constexpr uint64_t code = 0x100000, data = 0x200000, output = 0x220000, literal = 0x230000;
constexpr unsigned span = 16384;
constexpr uint64_t high = uint64_t{1} << 31;

void check(bool ok, std::source_location site = std::source_location::current()) {
    if (!ok) throw std::runtime_error("dynamic arena graph mismatch at line " + std::to_string(site.line()));
}

struct Result {
    std::array<uint64_t, 16> regs{};
    uint64_t pc{code}, retired{};
    uint32_t flags{3}, mxcsr{0x1f80};
    uint16_t dirty{};
    std::array<uint8_t, span> bytes{};
    bool operator==(const Result&) const = default;
};

struct EngineCase {
    FexMemory memory;
    Dispatcher dispatch;
    uint8_t* bytes;
    explicit EngineCase(bool direct) {
        if (direct) check(memory.reserve_arena());
        auto* text = memory.map(code, 4096, 5);
        for (auto s : spans) std::memcpy(text + (s.pc-code), s.bytes.data(), s.bytes.size());
        dispatch.data_offsets = true;
        dispatch.direct_memory = direct;
        memory.map(data, 2*span, 6);
        memory.map(data+2*span, 2*span, 6);
        bytes = memory.map(output, span, 6);
        memory.map(literal, span, 4)[0] = 53;
        memory.map(high, span, 6);
        // Permute 64 links across two allocations. Every new pointer is
        // guest data, including values loaded through an unaligned slot.
        for (unsigned i = 0; i < 64; ++i)
            link(data + 1024*i, data + 1024*((37*i+1) % 64));
    }
    void link(uint64_t at, uint64_t next) {
        auto* p = memory.lookup(at, 8, 6);
        check(p);
        std::memcpy(p, &next, 8);
    }
    Result run(uint64_t start, unsigned count, unsigned budget) {
        check(dispatch.admit(memory));
        Result r;
        r.regs[1] = count;
        r.regs[6] = start;
        r.regs[7] = output;
        uint8_t cancel{};
        dispatch.memory_stats = {};
        r.retired = dispatch.execute(dispatch.lookup(code), memory, r.regs.data(), nullptr, nullptr,
                                     r.mxcsr, r.dirty, r.flags, r.pc, budget, 0, 0, cancel, false, true);
        std::memcpy(r.bytes.data(), bytes, span);
        return r;
    }
};
}

int main() {
    EngineCase control(false), direct(true);
    auto compare = [&](uint64_t start, unsigned count = 1, unsigned budget = 4096) {
        auto result = direct.run(start, count, budget);
        check(result == control.run(start, count, budget));
        return result;
    };
    auto result = compare(data, 64);
    check(result.retired == 384 && result.regs[6] == data && result.regs[3] == 53);
    const auto& stats = direct.dispatch.memory_stats;
    const auto replacing = static_cast<size_t>(Machine::Kind::replacing);
    const auto indexed = static_cast<size_t>(Machine::Kind::indexed);
    if (getpagesize() == span) {
        check(stats.direct_hits == 256 && stats.arena_fixed.accesses == 64 &&
              stats.arena_graphs.at(1)[replacing].accesses == 64 &&
              stats.arena_graphs.at(1)[indexed].accesses == 128 &&
              !stats.window_hits && !stats.window_misses);
    }
    check(!control.dispatch.memory_stats.direct_hits);
    for (unsigned cut = 0; cut <= 18; ++cut) compare(data, 3, cut);
    for (auto address : {data+4*span-7, data+4*span, UINT64_MAX})
        check(compare(address).retired == 0);
    auto link = [&](uint64_t at, uint64_t next) {
        control.link(at, next);
        direct.link(at, next);
    };
    link(data+span-4, data);
    check(compare(data+span-4).retired == 6 && !stats.arena_dynamic[replacing].accesses);
    link(high, data);
    check(compare(high).retired == 6 && !stats.arena_dynamic[replacing].accesses);
    for (auto denied : {high+span, data+4*span, UINT64_MAX-1}) {
        link(data, denied);
        auto fault = compare(data);
        check(fault.pc == code+3 && fault.retired == 1 && fault.regs[6] == denied);
    }
    // Aliasing and a later GPU dependency must preserve the committed store.
    link(data, output+8);
    for (auto* e : {&control, &direct}) {
        e->bytes[9] = 0xcc;
        e->memory.fence_gpu_pages(std::array{GpuWriteRange{literal+1, 1, 7}});
    }
    auto fault = compare(data);
    check(fault.pc == code+10 && fault.retired == 3 && fault.bytes[1] == 0xcc &&
          !stats.arena_fixed.accesses);
    for (auto* e : {&control, &direct}) {
        e->memory.release_gpu_pages();
        e->memory.protect(output, 4096, 4);
    }
    check(compare(data).retired == 2);
    for (auto* e : {&control, &direct}) {
        e->memory.protect(output, 4096, 6);
        e->memory.unmap_data(literal, span, [] {});
    }
    check(compare(data).retired == 3);
    for (auto* e : {&control, &direct}) e->memory.map(literal, span, 4)[0] = 97;
    check(compare(data).regs[3] == 97);
}
