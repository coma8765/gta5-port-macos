#include "scoped_interp.hpp"

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string_view>

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr std::string_view create = "HV4j+E0MBHE", update = "k0E7vkgqAuE";
static_assert(scoped_interp_nids[0] == create && scoped_interp_nids[1] == update);
constexpr uint64_t base = 0x9000000000, page = 0x4000, end = base + 2 * page;
constexpr uint64_t gs = base + 0x100, ps = base + 0x200, inputs = base + 0x300;
constexpr uint64_t outputs = base + 0x400, regs = base + 0x800;
using Pairs = std::array<uint32_t, 64>;

void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_interp_test_failed");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, 2 * page, 6);
    auto store = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    using Snapshot = std::array<uint8_t, 2 * page>;
    auto snapshot = [&] {
        Snapshot bytes{};
        engine->read(base, bytes);
        return bytes;
    };
    auto expect = [&](std::string_view nid, cpu::Registers args, const Pairs& pairs) {
        Pairs prior{};
        prior.fill(0xa5a5a5a5);
        store(regs, prior);
        auto expected = snapshot();
        std::memcpy(expected.data() + (regs - base), pairs.data(), sizeof(pairs));
        check(scoped_interp(*engine, nid, args, {}) == 0);
        check(snapshot() == expected);
    };
    auto reject = [&](std::string_view nid, cpu::Registers args,
                      std::string_view reason = "invalid_scoped_interp") {
        const auto before = snapshot();
        try { scoped_interp(*engine, nid, args, {}); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && snapshot() == before);
            return;
        }
        throw std::runtime_error("invalid scoped interpolation accepted");
    };

    // AnyPS5 7251c7a8 Shader/src/InterpolantMapping.cpp and ShaderUtils.cpp.
    Pairs identity{}, untouched{};
    untouched.fill(0xa5a5a5a5);
    for (uint32_t i = 0; i < 32; ++i) {
        identity[2 * i] = 0x191 + i;
        identity[2 * i + 1] = i;
    }
    store(gs + 90, uint8_t{2});
    store(ps + 90, uint8_t{1});
    const cpu::Registers args{.rdi=regs, .rsi=gs, .rdx=ps};
    expect(create, {.rdi=regs}, identity);
    expect(create, args, identity);
    expect(update, {.rdi=regs, .rdx=ps}, untouched);
    reject(update, {.rdi=regs, .rsi=gs});
    reject(create, {});
    reject(update, {.rdx=ps});
    reject("HV4j+E0MBHE#B#C", args, "unsupported_scoped_interp");

    // Custom, f16 low, absent f16 high, full f16, flat, unmatched custom.
    // Duplicate semantic 1 must choose the first producer and mask its slot to 5 bits.
    store(ps + 48, inputs);
    store(gs + 56, outputs);
    store(ps + 80, 6u);
    store(gs + 86, uint16_t{5});
    store(inputs, std::array<uint32_t, 6>{
        0x21000001, 0x50100002, 0x80200003, 0xf1300004, 0x00400005, 0x31000006});
    store(outputs, std::array<uint32_t, 5>{
        0x00002501, 0x00300904, 0x00100702, 0x00000a01, 0x00000b05});
    constexpr std::array<uint32_t, 6> values{
        0x625, 0x01380107, 0x02580020, 0x03680709, 0x40b, 0x320};
    auto created = identity;
    auto updated = untouched;
    for (uint32_t i = 0; i < values.size(); ++i) {
        updated[2 * i] = created[2 * i];
        updated[2 * i + 1] = created[2 * i + 1] = values[i];
    }
    expect(create, args, created);
    auto split = created;
    split[5] = 0x02480220;
    expect("dbOlWdppb4o", args, split);
    store(outputs + 12, 0x00200a03u);
    split[5] = 0x0248020a;
    expect("dbOlWdppb4o", args, split);
    store(outputs + 12, 0x00000a01u);
    reject("dbOlWdppb4o", {.rdi=UINT64_MAX, .rsi=gs, .rdx=ps});
    expect(update, args, updated);
    // Snapshot all source semantics before overwriting the input array.
    auto aliased = snapshot();
    std::memcpy(aliased.data() + (inputs - base), updated.data(), 48);
    check(scoped_interp(*engine, update, {.rdi=inputs, .rsi=gs, .rdx=ps}, {}) == 0);
    check(snapshot() == aliased);

    for (const auto nid : scoped_interp_nids) {
        reject(nid, {.rdi=regs, .rdx=ps});
        reject(nid, {.rdi=regs, .rsi=end - 88, .rdx=ps});
        reject(nid, {.rdi=regs, .rsi=gs, .rdx=end - 88});
        store(ps + 80, 33u);
        reject(nid, args);
        store(ps + 80, 6u);
        for (uint64_t bad : std::array<uint64_t, 3>{0, end - 4, UINT64_MAX - 3}) {
            store(ps + 48, bad);
            reject(nid, args);
            store(ps + 48, inputs);
            store(gs + 56, bad);
            reject(nid, args);
            store(gs + 56, outputs);
        }
    }

    store(ps + 80, 32u);
    store(gs + 86, uint16_t{0});
    store(gs + 56, uint64_t{0});
    store(inputs, std::array<uint32_t, 32>{});
    auto missing = identity;
    for (uint32_t i = 0; i < 32; ++i) missing[2 * i + 1] = 0x20;
    expect(create, args, missing);
    expect(update, args, missing);

    // Exactly six pairs fit before the read-only page. Only Update may succeed.
    store(ps + 80, 6u);
    engine->protect_data(base + page, page, 4);
    const uint64_t edge = base + page - 48;
    reject(create, {.rdi=edge, .rsi=gs, .rdx=ps});
    reject(update, {.rdi=edge + 8, .rsi=gs, .rdx=ps});
    auto expected = snapshot();
    std::memcpy(expected.data() + (edge - base), missing.data(), 48);
    check(scoped_interp(*engine, update, {.rdi=edge, .rsi=gs, .rdx=ps}, {}) == 0);
    check(snapshot() == expected);
    return 0;
} catch (const std::exception& error) {
    if (std::string_view(error.what()) == "unicorn_host_cache_unavailable") return 77;
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
