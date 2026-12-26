#include "scoped_agc_atomic.hpp"
#include <string>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x100000, page = 0x4000, rsp = base + 128;
constexpr uint64_t buffer = base + 456, start = base + 512;
using Page = std::array<uint8_t, page>;

void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped AGC atomic check at " + std::to_string(line));
}

template<class T> T read_at(cpu::Engine& engine, uint64_t address) {
    std::array<uint8_t, sizeof(T)> bytes{};
    engine.read(address, bytes);
    return std::bit_cast<T>(bytes);
}

void stack_event(cpu::Engine& engine) {
    // The ACB can follow its scratch words in a caller's stack frame.
    constexpr uint64_t bottom = rsp + 28, top = bottom + 108, acb = rsp + 240;
    constexpr ScopedStackBounds stack{base, base + page};
    using Descriptor = std::array<uint64_t, 7>;
    constexpr Descriptor initial{bottom, top, bottom, top, 0x401000};
    auto store = [&](uint64_t at, auto value) {
        engine.write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto event = [&](uint64_t address, ScopedStackBounds bounds) {
        return scoped_agc_atomic(engine, "cFazmnXpJOE", {.rsp=rsp, .rdi=address, .rsi=7}, bounds);
    };
    auto reject = [&](uint64_t address, Descriptor value, ScopedStackBounds bounds, std::string_view reason) {
        store(address, value);
        const auto before = read_at<Page>(engine, base);
        try { event(address, bounds); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && read_at<Page>(engine, base) == before);
            check(read_at<Descriptor>(engine, address) == value);
            return;
        }
        throw std::runtime_error("invalid_stack_event_accepted");
    };
    for (auto cursor : {bottom, top - 8}) {
        auto state = initial;
        state[2] = cursor;
        store(acb, state);
        store(cursor - 4, std::array<uint32_t, 4>{1, 2, 3, 4});
        check(event(acb, {rsp, acb + sizeof(state)}) == cursor);
        state[2] += 8;
        check(read_at<Descriptor>(engine, acb) == state);
        check(read_at<std::array<uint32_t, 4>>(engine, cursor - 4) ==
              std::array<uint32_t, 4>{1, 0xc0004600, 0x407, 4});
    }
    constexpr auto bad = "invalid_agc_scratch_descriptor";
    reject(acb, initial, {base, acb + sizeof(initial) - 1}, bad);
    reject(acb, {rsp + 4, top, rsp + 4, top, 1}, stack, bad);
    reject(acb, {bottom, acb + 4, bottom, acb + 4, 1}, stack, bad);
    reject(acb, {bottom, top + 1, bottom, top + 1, 1}, stack, bad);
    reject(acb + 0x400, {bottom, bottom + 0x404, bottom, bottom + 0x404, 1}, stack, bad);
    reject(acb, {bottom, top, top - 4, top, 1}, stack, "invalid_agc_scratch_cursor");
    // A read-only descriptor must not leave a packet behind on the writable page.
    engine.map(base + page, page, 4);
    store(top - 8, UINT64_MAX);
    reject(base + page, {bottom, top, top - 8, top, 1}, {base, base + 2*page}, "agc_cursor_unwritable");
    engine.protect_data(base + page, page, 6);
    reject(base + page - 48, initial, {base, base + 2*page}, bad);
    engine.unmap_data(base + page, page);
}

void packets(cpu::Engine& engine, ScopedStackBounds stack) {
    auto store = [&](uint64_t address, auto value) {
        engine.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    uint64_t cursor = start;
    const auto top = stack.top ? start + 0x400 : base + page;
    store(buffer, std::array<uint64_t, 7>{start, top, start, top, stack.top ? base : 0});
    auto expect = [&](std::string_view nid, cpu::Registers args, auto words) {
        check(scoped_agc_atomic(engine, nid, args, stack) == cursor);
        check(read_at<decltype(words)>(engine, cursor) == words);
        cursor += sizeof(words);
        check(read_at<uint64_t>(engine, buffer + 16) == cursor);
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view reason) {
        const auto before = read_at<Page>(engine, base);
        try { scoped_agc_atomic(engine, nid, args, stack); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && read_at<Page>(engine, base) == before);
            return;
        }
        throw std::runtime_error("invalid_scoped_agc_atomic_accepted");
    };

    auto short_stack = [&](std::string_view nid, cpu::Registers args, size_t extent) {
        args.rsp = base + page - extent + 1;
        reject(nid, args, "invalid_scoped_dcb_stack");
    };
    cpu::Registers r{.rsp=rsp, .rdi=buffer, .rsi=6, .rdx=0x2e1, .rcx=1, .r8=3, .r9=0x7a};
    store(rsp + 8, std::array<uint64_t, 6>{0x12222, 0x13333, 0xabcdef01, 0x12345678,
                                            0x1111222233334444, 0x5555666677778888});
    expect("zARR5aCmkoY", r, std::array<uint32_t, 11>{0xc0091d00, 0x80150061, 0x13a, 0x2222,
        0x3333, 0xcd0001, 0x12345678, 0x33334444, 0x11112222, 0x77778888, 0x55556666});
    short_stack("zARR5aCmkoY", r, 56);
    r = {.rsp=rsp, .rdi=buffer, .rsi=0x281, .rdx=0x100000001, .rcx=2, .r8=0x47, .r9=0x12345};
    store(rsp + 8, std::array<uint64_t, 5>{0x13333, 0xabcdef01, 0x12345678,
                                            0x1111222233334444, 0x5555666677778888});
    expect("gQkqkLttcpw", r, std::array<uint32_t, 11>{0xc0091d00, 0x30001, 7, 0x2345,
        0x3333, 0xcd0001, 0x12345678, 0x33334444, 0x11112222, 0x77778888, 0x55556666});
    short_stack("gQkqkLttcpw", r, 48);

    r = {.rsp=rsp, .rdi=buffer, .rsi=5, .rdx=0x1f3, .rcx=0x12, .r8=7, .r9=0xaaaa0000bbbb0000};
    store(rsp + 8, std::array<uint64_t, 3>{0x1111222233334444, 0x5555666677778888, 0x1ffff});
    expect("1-gUn1PI4Sw", r, std::array<uint32_t, 9>{0xc0071e00, 0x46000273, 0xbbbb0000, 0xaaaa0000,
        0x33334444, 0x11112222, 0x77778888, 0x55556666, 0x3ff});
    short_stack("1-gUn1PI4Sw", r, 26);
    r = {.rsp=rsp, .rdi=buffer, .rsi=0x1f3, .rdx=0x12, .rcx=0xaaaa0000bbbb0000, .r8=7,
         .r9=0x1111222233334444};
    store(rsp + 8, std::array<uint64_t, 2>{0x5555666677778888, 0x10041});
    expect("XKKuA6VkSRc", r, std::array<uint32_t, 9>{0xc0071e00, 0x06000273, 0xbbbb0000, 0xaaaa0000,
        0x33334444, 0x11112222, 0x77778888, 0x55556666, 1});
    short_stack("XKKuA6VkSRc", r, 18);

    r = {.rsp=rsp, .rdi=buffer, .rsi=6, .rdx=0x123456789abc, .rcx=0x100000010, .r8=0x1ff, .r9=3};
    store(rsp + 8, std::array<uint64_t, 2>{3, 0x1ff});
    expect("vuSXe69VILM", r, std::array<uint32_t, 5>{0xc0038e00, 16, 0x56789a80, 0x1234, 0x200ffffc});
    short_stack("vuSXe69VILM", r, 20);
    r = {.rsp=rsp, .rdi=buffer, .rsi=0x1f, .rdx=3, .rcx=0x123456789abc, .r8=0xffff};
    expect("jt3pl7EN17o", r, std::array<uint32_t, 5>{0xc0035d00, 0x4000000f, 0x56788000, 0x1234, 0x3fff});
    expect("szG7hz2yEhA", r, std::array<uint32_t, 5>{0xc0035d00, 15, 0x56788000, 0x1234, 0x3fff});

    r = {.rsp=rsp, .rdi=buffer, .rsi=1, .rdx=0x123456789abe};
    expect("RmaJwLtc8rY", r, std::array<uint32_t, 4>{0xc0021102, 1, 0x56789ab8, 0x1234});
    ++r.rdx;
    reject("RmaJwLtc8rY", r, "invalid_scoped_indirect_base");
    r.rsi = 0x123456789abc;
    expect("0o3VDdtA6nM", r, std::array<uint32_t, 4>{0xc0029100, 0x56789ab0, 0x1234, 0x9abf});
    r = {.rsp=rsp, .rdi=buffer, .rsi=3, .rdx=13, .rcx=3, .r8=0x123456789abc, .r9=UINT64_MAX};
    expect("bbFueFP+J4k", r, std::array<uint32_t, 4>{0xc0022000, 0x51100, 0x56789ab0, 0x1234});
    r.rsi = 0x107;
    expect("cFazmnXpJOE", r, std::array<uint32_t, 2>{0xc0004600, 0x407});
    r.rsi = 15;
    expect("cFazmnXpJOE", r, std::array<uint32_t, 2>{0xc0004600, 15});
    r.rsi = 0x39;
    reject("cFazmnXpJOE", r, "invalid_scoped_acb_event");
    r.rdx = 0;
    expect("cFazmnXpJOE", r, std::array<uint32_t, 2>{0xc0004600, 0x39});
    r.rsi = 0x100000040;
    reject("cFazmnXpJOE", r, "invalid_scoped_acb_event");
    expect("JrtiDtKeS38", r, std::array<uint32_t, 2>{0xc0001024, 0x40});

    r = {.rsp=rsp, .rdi=buffer, .rsi=0x1111111122222222, .rdx=3, .rcx=3, .r8=0xfe};
    expect("G0jrLdvEqDw", r, std::array<uint32_t, 8>{0xc0027900, 0x342, 0xc9021111, 0x22222222,
        0xc0023900, 0x22222220, 0x11111111, 0xc0110000});
    r.r8 = 6;
    store(cursor + 20, std::array<uint32_t, 2>{0x123, 0x456});
    expect("q4VuU-QsLOE", r, std::array<uint32_t, 11>{0xc0027900, 0x342, 0xc9011111, 0x22222222,
        0xc0011000, 0x123, 0x456, 0xc0023900, 0x22222220, 0x11111111, 0xc0110000});
    r.r8 = 7;
    for (auto nid : {std::string_view("G0jrLdvEqDw"), std::string_view("q4VuU-QsLOE")})
        expect(nid, r, std::array<uint32_t, 11>{0xc0027900, 0x342, 0xc9021111, 0x22222222,
            0xc0023900, 0x22222220, 0x11111111, 0xe0110000,
            nid == "G0jrLdvEqDw" ? 0xc0017904u : 0xc0017900u, 0x342, 0xc9000000});
    reject("unknown", r, "unsupported_scoped_agc_atomic");
    r.r8 = 4;
    store(buffer + 16, top - 40);
    reject("G0jrLdvEqDw", r, "invalid_scoped_semaphore_capacity");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, page, 6);
    stack_event(*engine);
    packets(*engine, {base, base + page});
    engine->protect_data(base, page, 6);
    packets(*engine, {});
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
