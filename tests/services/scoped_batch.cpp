#include "services/scoped_batch.hpp"
#include "services/scoped_map.hpp"

using namespace ps5;

namespace {
constexpr uint64_t page = 0x4000, entries = 0x100000, out = entries + 256, base = 0x1000000000;
constexpr uint32_t fault = 0x8002000e, invalid = 0x80020016, unsupported = 0x8002002d;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_batch_test_failed");
}

template<class T> T read(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(entries, page, 6);
    engine->map(entries + page, page, 4);
    auto put = [&](uint64_t at, uint64_t index, uint32_t op = 0, uint64_t length = page, uint8_t prot = 0xc2) {
        std::array<uint64_t, 4> words{base + index * page, index * page, length,
                                      (uint64_t(op) << 32) | 0xc00 | prot};
        engine->write(at, std::bit_cast<std::array<uint8_t, 32>>(words));
    };
    auto done = [&] { return read<uint32_t>(*engine, out); };
    unsigned calls = 0;
    cpu::Registers r{.rdi = entries, .rsi = 3, .rdx = out};
    auto batch = [&](const cpu::Registers& args) {
        return services::scoped_batch(*engine, args, [&](const cpu::Registers& a) -> uint32_t {
            check(a.rdi == args.rdi + 32 * calls && a.rsi == page && a.rdx == 0xc2);
            check(a.rcx == 0x10 && a.r8 == page * calls && !a.r9);
            return ++calls == 2 ? 0x8002000c : 0;
        });
    };
    put(entries, 0);
    put(entries + 32, 1);
    put(entries + 64, 2);
    engine->write(out, std::bit_cast<std::array<uint8_t, 8>>(UINT64_MAX));
    check(batch({.rsi = 1, .rdx = out}) == invalid);
    check(batch({.rdi = entries, .rsi = UINT32_MAX, .rdx = out}) == invalid);
    check(batch({.rdi = entries, .rsi = 8193, .rdx = out}) == invalid);
    check(batch({.rdi = entries, .rsi = 1, .rdx = entries + page - 2}) == fault);
    check(!calls && done() == UINT32_MAX);
    check(batch({.rdi = entries, .rdx = out}) == 0 && done() == 0);
    check(batch(r) == 0x8002000c && calls == 2 && done() == 1);
    check(read<uint32_t>(*engine, out + 4) == UINT32_MAX);
    calls = 0;
    check(batch({.rdi = UINT64_MAX - 8, .rsi = 1, .rdx = out}) == fault && !done());
    for (uint32_t op : {1u, 2u, 3u, 4u, 5u, UINT32_MAX}) {
        put(entries, 0, op);
        check(batch(r) == (op > 4 ? invalid : unsupported) && !calls && !done());
    }
    put(entries, 0, 0, 0);
    check(batch(r) == invalid && !calls);
    put(entries, 0, 0, page, 8);
    check(batch(r) == invalid && !calls);
    put(entries + 2 * page - 32, 0);
    check(batch({.rdi = entries + 2 * page - 32, .rsi = 2, .rdx = out}) == fault);
    check(calls == 1 && done() == 1);

    // Exercise the production mapper with a failing third entry. The first
    // two guest pages stay accessible and the third receives no mapping.
    put(entries, 0);
    put(entries + 64, 2, 1);
    services::ScopedMap mapper;
    auto map = [&](const cpu::Registers& args) {
        return mapper.map(*engine, args,
            [](uint64_t a, uint64_t n) { return a >= base && a < base + 3 * page && n == page; },
            [](uint64_t p, uint64_t n) { return p < 3 * page && n == page; });
    };
    check(services::scoped_batch(*engine, r, map) == unsupported && done() == 2);
    check(mapper.overlaps_virtual(base, page) && mapper.overlaps_physical(page, page));
    check(!mapper.overlaps_virtual(base + 2 * page, page));
    check(read<uint64_t>(*engine, entries + 32) == base + page);
    put(entries + 64, 2);
    check(!services::scoped_batch(*engine, {.rdi = entries + 64, .rsi = 1}, map));
    check(mapper.overlaps_virtual(base + 2 * page, page) && !engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
