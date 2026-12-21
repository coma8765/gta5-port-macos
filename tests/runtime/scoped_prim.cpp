#include "scoped_prim.hpp"

using namespace ps5;
using namespace ps5::runtime::live_profile;

namespace {
constexpr uint64_t base = 0x9000000000, page = 0x4000, gs = base + 0x100;
constexpr uint64_t hs = base + 0x400, end = base + 2 * page;
constexpr uint64_t cx = base + 0x800, uc = base + page + 0x100;
constexpr uint64_t upper = 0xdeadbeef00000000;
constexpr std::string_view create = "D9sr1xGUriE", update = "Y3ymLfZ1384";
static_assert(scoped_prim_nids[0] == create && scoped_prim_nids[1] == update);
using Context = std::array<uint32_t, 4>;
using Primitive = std::array<uint32_t, 6>;
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_prim_test_failed");
}
}

int main() try {
    auto engine = cpu::unicorn();
    engine->map(base, 2 * page, 6);
    auto store = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    auto read = [&]<typename T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        engine->read(address, bytes);
        return std::bit_cast<T>(bytes);
    };
    auto call = [&](std::string_view nid, cpu::Registers args) {
        return scoped_prim(*engine, nid, args, {});
    };
    auto reject = [&](std::string_view nid, cpu::Registers args, std::string_view reason) {
        using Snapshot = std::array<uint8_t, 2 * page>;
        const auto before = read(base, Snapshot{});
        try { call(nid, args); }
        catch (const std::runtime_error& error) {
            check(reason == error.what() && read(base, Snapshot{}) == before);
            return;
        }
        throw std::runtime_error("invalid scoped primitive accepted");
    };
    check(!call(create, {}) && !call(update, {}));
    reject("Y3ymLfZ1384#B#C", {}, "unsupported_scoped_prim_nid");
    store(gs, 0x34333231u);
    store(gs + 4, 0x18u);
    store(gs + 40, gs + 328);
    store(gs + 64, 376u);
    store(gs + 88, uint16_t{48});
    store(gs + 90, uint8_t{2});
    std::array<uint32_t, 12> specials{0x25b, 0x123, 0x2d5, 0x10, 0, 0, 0, 0, 0x29b, 7, 0x25c, 13};
    store(gs + 328, specials);
    const cpu::Registers setup{.rdi=cx, .rsi=uc, .rcx=gs, .r8=upper | 4};
    check(!call(create, setup));
    check(read(cx, Context{}) == Context{0x2d5, 0x10, 0x29b, 2});
    check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 13, 0x242, 4});
    specials[3] = 0x20;
    store(gs + 328, specials);
    check(!call(create, {.rdi=cx, .rsi=uc, .rcx=gs, .r8=2}));
    check(read(cx, Context{}) == Context{0x2d5, 0x20, 0x29b, 7});
    check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 13, 0x242, 2});
    // AnyPS5 7251c7a8 PrimState.cpp chooses by GS bit, then HS pointer.
    // Setting HS enable alone with no HS pointer still uses the topology.
    specials[3] = 4;
    store(gs + 328, specials);
    check(!call(create, setup));
    check(read(cx, Context{}) == Context{0x2d5, 4, 0x29b, 2});
    specials[3] = 0;
    specials[2] = 1;
    store(gs + 328, specials);
    reject(create, setup, "invalid_agc_prim_register");

    constexpr Context old_cx{0x2d5, 0x10, 0x29b, 0xabcd0007};
    constexpr Primitive old_uc{0x25b, 22, 0x25c, 33, 0x242, 0xfedc001f};
    struct Mapping { uint32_t type, output; };
    constexpr Mapping mappings[]{
        {0,2}, {1,0}, {2,1}, {3,1}, {4,2}, {5,2}, {6,2}, {7,3}, {9,2},
        {10,1}, {11,1}, {12,2}, {13,2}, {17,4}, {18,1}, {19,2}, {20,2}, {21,2}};
    specials[2] = 0x2d5;
    specials[3] = 0x10;
    specials[8] = 0; // Ignored unless GS owns the output.
    store(gs + 328, specials);
    for (auto [type, output] : mappings) {
        check(!call(create, {.rdi=cx, .rsi=uc, .rcx=gs, .r8=upper | type}));
        check(read(cx, Context{}) == Context{0x2d5, 0x10, 0x29b, output});
        check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 13, 0x242, type});
    }
    store(cx, old_cx);
    store(uc, old_uc);
    check(!call(create, {.rdi=cx, .rcx=gs, .r8=7}));
    check(read(cx, Context{}) == Context{0x2d5, 0x10, 0x29b, 3});
    check(read(uc, Primitive{}) == old_uc);
    check(!call(create, {.rsi=uc, .rcx=gs, .r8=17}));
    check(read(cx, Context{}) == Context{0x2d5, 0x10, 0x29b, 3});
    check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 13, 0x242, 17});

    store(hs + 40, hs + 192);
    store(hs + 90, uint8_t{3});
    std::array<uint32_t, 12> hull{0, 0, 0x2d5, 4, 0, 0, 0, 0, 0x29b, 0xabc00001, 0x25c, 0x456};
    store(hs + 192, hull);
    const cpu::Registers patch{.rdi=cx, .rsi=uc, .rdx=hs, .rcx=gs, .r8=upper | 9};
    check(!call(create, patch));
    check(read(cx, Context{}) == Context{0x2d5, 0x14, 0x29b, 0xabc00001});
    check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 0x456, 0x242, 9});
    hull[8] = 0;
    store(hs + 192, hull);
    reject(create, patch, "invalid_agc_prim_register");
    specials[3] = 0x20;
    store(gs + 328, specials);
    reject(create, patch, "invalid_agc_prim_register");
    specials[8] = 0x29b;
    store(gs + 328, specials);
    check(!call(create, patch));
    check(read(cx, Context{}) == Context{0x2d5, 0x24, 0x29b, 7});
    check(read(uc, Primitive{}) == Primitive{0x25b, 0x123, 0x25c, 0x456, 0x242, 9});
    reject(create, {.rsi=uc, .rcx=gs, .r8=8}, "invalid_agc_primitive_type");
    reject(create, {.rdi=cx, .rcx=gs, .r8=0x10000004}, "invalid_agc_primitive_type");
    reject(create, {.rdi=cx, .r8=2}, "invalid_agc_prim_shader");
    reject(create, {.rdi=cx, .rcx=end - 88, .r8=2}, "invalid_agc_prim_shader");
    reject(create, {.rdi=cx, .rdx=gs, .rcx=gs, .r8=2}, "invalid_agc_prim_shader");
    reject(create, {.rdi=cx, .rcx=hs, .r8=2}, "invalid_agc_prim_shader");
    for (const auto bad : std::array<uint64_t, 3>{0, end - 44, UINT64_MAX - 3}) {
        store(hs + 40, bad);
        reject(create, patch, "invalid_agc_prim_shader");
    }
    store(hs + 40, hs + 192);
    store(hs + 192 + 8, 1u);
    reject(create, patch, "invalid_agc_prim_register");
    store(hs + 192, hull);
    store(gs + 328, 1u);
    reject(create, patch, "invalid_agc_prim_register");
    store(gs + 328, specials);
    for (const auto alias : {gs + 88, gs + 328, hs + 40, hs + 192 + 44}) {
        auto bad = patch;
        bad.rsi = alias;
        reject(create, bad, "invalid_agc_prim_output");
    }
    reject(create, {.rdi=cx, .rsi=cx + 12, .rcx=gs, .r8=1}, "invalid_agc_prim_output");
    reject(create, {.rdi=cx, .rsi=UINT64_MAX - 3, .rcx=gs, .r8=1}, "invalid_agc_prim_output");
    for (auto [type, output] : mappings) {
        store(cx, old_cx);
        store(uc, old_uc);
        check(!call(update, {.rdi=cx, .rsi=uc, .rdx=upper | type}));
        check(read(cx, Context{}) == Context{0x2d5, 0x10, 0x29b, 0xabcd0000 | output});
        check(read(uc, Primitive{}) == Primitive{0x25b, 22, 0x25c, 33, 0x242, 0xfedc0000 | type});
    }
    for (auto stage : {4u, 0x20u}) {
        auto active = old_cx;
        active[1] = stage;
        store(cx, active);
        check(!call(update, {.rdi=cx, .rsi=uc, .rdx=2}));
        check(read(cx, Context{}) == active && read(uc + 20, 0u) == 0xfedc0002);
    }
    store(cx, old_cx);
    check(!call(update, {.rsi=uc, .rdx=upper | 7}) && read(uc + 20, 0u) == 0xfedc0007);
    check(!call(update, {.rdi=cx, .rdx=1}) && read(cx + 12, 0u) == 0xabcd0000);
    reject(update, {.rdi=cx, .rsi=uc, .rdx=8}, "invalid_agc_primitive_type");
    reject(update, {.rdi=cx, .rsi=cx, .rdx=2}, "invalid_agc_prim_output");
    reject(update, {.rdi=cx, .rsi=UINT64_MAX-3, .rdx=2}, "invalid_agc_prim_output");
    engine->protect_data(base + page, page, 4);
    reject(update, {.rdi=cx, .rsi=uc, .rdx=2}, "agc_prim_unwritable");
    reject(create, setup, "agc_prim_unwritable");
    check(!engine->began_execution());
    return 0;
} catch (const std::runtime_error& e) {
    if (std::string_view(e.what()) == "unicorn_host_cache_unavailable") return 77;
    throw;
}
