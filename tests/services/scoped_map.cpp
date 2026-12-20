#include "services/scoped_map.hpp"

using namespace ps5;

namespace {
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_map_test_failed");
}
}

int main() try {
    constexpr uint64_t page = 0x4000, slot = 0x100000, base = 0x9000000000;
    constexpr uint32_t fault = 0x8002000e, invalid = 0x80020016, exhausted = 0x8002000c;
    auto engine = cpu::unicorn();
    engine->map(slot, page, 6);
    engine->map(slot + page, page, 4);
    auto& memory = engine->memory();
    services::ScopedMap mapper;
    auto owns = [](uint64_t start, uint64_t size) {
        return start >= base && start - base < 4 * page && size <= 4 * page - (start - base);
    };
    auto allocated = [](uint64_t start, uint64_t size) { return start < 4 * page && size <= 4 * page - start; };
    cpu::Registers regs{.rdi = slot, .rsi = 2 * page, .rdx = 0xc2, .rcx = 0x400010};
    auto map = [&](uint64_t target, const cpu::Registers& r) {
        auto in = std::bit_cast<std::array<uint8_t, 8>>(target);
        engine->write(r.rdi, in);
        auto result = mapper.map(*engine, r, owns, allocated);
        decltype(in) out{};
        check(memory.read(r.rdi, out) == cpu::CopyResult::ok && out == in);
        return result;
    };
    auto bad = regs;
    bad.rdi = slot + page - 4;
    check(map(base, bad) == fault);
    bad.rdi = UINT64_MAX - 3;
    check(mapper.map(*engine, bad, owns, allocated) == fault);
    for (auto prot : {0, 4, 7, 0x30, 0x12, 0x36, 0x132, 0xc6, 0xff}) {
        bad = regs;
        bad.rdx = prot;
        check(map(base, bad) == invalid);
    }
    bad = regs;
    bad.rcx = 0;
    check(map(base, bad) == invalid);
    bad = regs;
    bad.r9 = 3 * page;
    check(map(base, bad) == invalid);
    bad.r9 = 2 * page;
    check(map(base + page, bad) == invalid);
    bad = regs;
    bad.r8 = 3 * page;
    check(map(base, bad) == exhausted);
    bad.r8 = 1;
    check(map(base, bad) == invalid);
    bad = regs;
    bad.rsi = page - 1;
    check(map(base, bad) == invalid);
    check(map(base + 3 * page, regs) == exhausted);
    check(map(base + 1, regs) == invalid && map(slot, regs) == fault);
    check(!mapper.overlaps_virtual(base, 4 * page) && !mapper.overlaps_physical(0, 4 * page));
    std::array<uint8_t, 1> byte{123};
    check(memory.write(base, byte) == cpu::CopyResult::unmapped);
    check(!map(base, regs));
    check(memory.write(base + 2 * page - 1, byte) == cpu::CopyResult::ok);
    check(!engine->gpu_readable(base, page) && !engine->gpu_writable(base, page));
    check(mapper.overlaps_physical(page, 2 * page) && !mapper.overlaps_physical(2 * page, 1));
    check(mapper.overlaps_virtual(base - 1, 2) && !mapper.overlaps_virtual(base, 0));
    regs.r8 = page;
    check(map(base + 2 * page, regs) == exhausted);
    regs.r8 = 2 * page;
    check(map(base + page, regs) == exhausted);
    regs.rdx = 1;
    check(!map(base + 2 * page, regs));
    check(memory.write(base + 2 * page, byte) == cpu::CopyResult::protected_access);
    check(memory.read(base + 2 * page, byte) == cpu::CopyResult::ok && !byte[0]);

    // Independent containment callbacks accept this otherwise valid request.
    // It must fail on cumulative consumption before a large host allocation.
    check(mapper.mapped_bytes() == 4 * page);
    regs.rsi = services::ScopedMap::budget - 3 * page;
    regs.r8 = 4 * page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(base + 4 * page));
    auto all = [](uint64_t, uint64_t) { return true; };
    check(mapper.map(*engine, regs, all, all) == exhausted);
    check(!mapper.overlaps_virtual(base + 4 * page, page) && !engine->began_execution());
    check(mapper.mapped_bytes() == 4 * page);
    // Exact remaining budget reaches ownership validation. Avoid allocating it.
    regs.rsi -= page;
    bool verified = false;
    check(mapper.map(*engine, regs, [&](auto, auto) { verified = true; return false; }, all) == exhausted);
    check(verified && mapper.mapped_bytes() == 4 * page);
    auto reject_fill = [&](uint64_t start, uint64_t size, std::string_view reason) {
        try { mapper.fill(memory, start, 0, size); }
        catch (const std::runtime_error& e) { check(e.what() == reason); return; }
        throw std::runtime_error("unexpected_fill");
    };
    reject_fill(base + 2 * page, page, "memset_write_denied");
    reject_fill(base + page, page + 1, "memset_write_denied");
    check(memory.read(base + 2 * page - 1, byte) == cpu::CopyResult::ok && byte[0] == 123);
    reject_fill(base, UINT64_MAX, "unowned_direct_fill");
    regs.rsi = 128 * page;
    regs.rdx = 0xc2;
    check(!mapper.map(*engine, regs, all, all));
    const auto slab = base + 4 * page;
    check(mapper.fill(memory, slab, 0x1ff, regs.rsi) == slab);
    check(memory.read(slab, byte) == cpu::CopyResult::ok && byte[0] == 0xff);
    const auto last = slab + regs.rsi - 1;
    reject_fill(slab + 1, regs.rsi, "unowned_direct_fill");
    check(memory.read(last, byte) == cpu::CopyResult::ok && byte[0] == 0xff);
    regs.rsi = page;
    regs.r8 = 160 * page;
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(last + page + 1));
    check(!mapper.map(*engine, regs, all, all));
    reject_fill(last, page + 2, "unowned_direct_fill");
    engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(last + 1));
    regs.r8 += page;
    check(!mapper.map(*engine, regs, all, all));
    check(mapper.fill(memory, slab + 1, 23, last + page + 1 - slab) == slab + 1);
    check(memory.read(last + page + 1, byte) == cpu::CopyResult::ok && byte[0] == 23);
    for (auto prot : {0x32, 0x33, 0xf2, 0xf3}) {
        const auto address = base + (192 + uint64_t(prot)) * page;
        engine->write(slot, std::bit_cast<std::array<uint8_t, 8>>(address));
        regs.rdx = prot;
        regs.r8 = address - base;
        check(!mapper.map(*engine, regs, all, all));
        check(engine->gpu_readable(address, page) && engine->gpu_writable(address, page));
    }
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
