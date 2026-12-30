#include "services/scoped_audio.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

using namespace ps5;

namespace {
constexpr uint64_t base = 0x9000000000, page = 0x4000, ro = base + page;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, page*2> data{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at-base > data.size() || out.size() > data.size()-(at-base)) return cpu::CopyResult::unmapped;
        std::copy_n(data.data()+(at-base), out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (at-base > page || in.size() > page-(at-base)) return cpu::CopyResult::protected_access;
        std::ranges::copy(in, data.data()+(at-base));
        return cpu::CopyResult::ok;
    }
};
void check(bool ok) {
    if (!ok) throw std::runtime_error("scoped_audio_test_failed");
}
}

int main() {
    // AnyPS5 7251c7a8 libSceAudioOut/src/AudioOut{,2Context,2User,2Port}.cpp
    // and SceTypes.hpp. Only the guest ABI is exercised. No audio device.
    constexpr std::array<std::string_view, 14> modern{
        "g2tViFIohHE", "t5YrizufpQc", "pDmme7Bgm6E", "0x6o1VVAYSY", "on6ZH7Abo10",
        "xywYcRB7nbQ", "IaZXJ9M79uo", "JK2wamZPzwM", "cd+Rtw+D1x8", "8XTArSPyWHk",
        "gatEUKG+Ea4", "aII9h5nli9U", "PE2zHMqLSHs", "R7d0F1g2qsU"};
    constexpr std::array<std::string_view, 6> legacy{
        "JfEPXVxhFqA", "ekNvsT22rsY", "s1--uE9mBFw", "QOQtbeDqsT4", "b+uAV89IlxE", "GrQ9s4IrNaQ"};
    static_assert(services::scoped_audio2_nids == modern && services::scoped_audio_nids == legacy);
    const auto& [init, reset, query, create, destroy, make_user, drop_user,
                 make_port, drop_port, attributes, state, push, advance, level] = modern;
    const auto& [legacy_init, open, close, output, volume, legacy_state] = legacy;
    constexpr uint32_t invalid = 0x80260502, stale = 0x80260503;
    constexpr auto params = base + 8, size = base + 96, ctx_slot = base + 112;
    constexpr auto user_slot = base + 128, port_slot = base + 144, levels = base + 160;
    constexpr auto port_params = base + 192, status = base + 272;
    Memory memory;
    services::ScopedAudio audio;
    auto call = [&](std::string_view nid, cpu::Registers args = {}) {
        return audio.dispatch(nid, memory, args);
    };
    auto store = [&](uint64_t address, auto value) {
        check(memory.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value)) == cpu::CopyResult::ok);
    };
    auto load = [&]<class T>(uint64_t address, T) {
        std::array<uint8_t, sizeof(T)> bytes{};
        check(memory.read(address, bytes) == cpu::CopyResult::ok);
        return std::bit_cast<T>(bytes);
    };
    using Block = std::array<uint32_t, 16>;
    constexpr uint64_t guard = UINT64_MAX;
    auto poison = [&](uint64_t address) {
        std::array<uint64_t, 10> bytes{};
        bytes.fill(guard);
        store(address - 8, bytes);
    };
    auto guarded = [&](uint64_t address, const Block& expected) {
        check(load(address - 8, guard) == guard && load(address + 64, guard) == guard &&
              load(address, Block{}) == expected);
    };

    check(!call(init) && call(init) == 0x80268004);
    poison(params);
    check(call(reset) == invalid && call(reset, {.rdi=ro}) == invalid);
    check(!call(reset, {.rdi=params}));
    guarded(params, {8, 0, 0, 1, 256});
    store(size, guard);
    check(call(query, {.rsi=size}) == invalid && load(size, guard) == guard);
    check(call(query, {.rdi=params}) == 0x80268001);
    check(call(query, {.rdi=params, .rsi=ro}) == invalid);
    store(ro - 4, uint32_t{0x12345678});
    check(call(query, {.rdi=params, .rsi=ro-4}) == invalid);
    check(load(ro - 4, uint32_t{}) == 0x12345678);
    check(!call(query, {.rdi=params, .rsi=size}) && load(size, guard) == 84492);
    store(params, Block{3, 0, 0, 2, 12001});
    store(ctx_slot, guard);
    check(call(create, {.rdi=params, .rcx=ctx_slot}) == invalid && load(ctx_slot, guard) == guard);
    store(params, Block{3, 0, 0, 2, 256});
    check(!call(query, {.rdi=params, .rsi=size}) && load(size, guard) == 69932);
    check(call(create, {.rdi=params, .rcx=ro}) == invalid);
    check(!call(create, {.rdi=params, .rcx=ctx_slot}));
    const auto ctx = load(ctx_slot, guard);
    check(ctx && ctx != guard);
    store(levels, guard);
    check(call(level, {.rsi=levels, .rdx=levels+4}) == stale && load(levels, guard) == guard);
    // AudioOut2Context.cpp copies the level first, then the available count.
    check(call(level, {.rdi=ctx, .rsi=levels, .rdx=ro}) == invalid);
    check(load(levels, guard) == (guard & 0xffffffff00000000ull));
    check(!call(level, {.rdi=ctx, .rsi=levels, .rdx=levels+4}));
    check(load(levels, guard) == (uint64_t{2} << 32));

    check(call(make_user, {.rdi=255, .rsi=ro}) == invalid);
    check(!call(make_user, {.rdi=255, .rsi=user_slot}));
    const auto user = load(user_slot, guard);
    check(user && user != guard);
    store(port_params, Block{0, 0x200, 48000, 0, uint32_t(user), uint32_t(user >> 32)});
    store(port_slot, guard);
    check(call(make_port, {.rsi=port_params, .rdx=port_slot}) == stale && load(port_slot, guard) == guard);
    check(!call(make_port, {.rdi=ctx, .rsi=port_params, .rdx=port_slot}));
    const auto port = load(port_slot, guard);
    check(port && port != guard);
    poison(status);
    check(call(state, {.rdi=port, .rsi=ro}) == invalid);
    check(!call(state, {.rdi=port, .rsi=status}));
    guarded(status, {0x20001, 127});
    check(call(attributes, {.rdi=port, .rdx=1}) == invalid);
    check(!call(attributes, {.rdi=port}));
    constexpr auto attr = base + 384, pcm_pointer = base + 416;
    store(attr, std::array<uint64_t, 3>{0, pcm_pointer, 8});
    store(pcm_pointer, ro + page - 2048);
    check(!call(attributes, {.rdi=port, .rsi=attr, .rdx=1}));
    store(pcm_pointer, ro + page - 2047);
    check(call(attributes, {.rdi=port, .rsi=attr, .rdx=1}) == invalid);
    check(!audio.delay_us(push, {.rdi=ctx, .rsi=1}));
    check(!call(advance, {.rdi=ctx}) && !call(push, {.rdi=ctx}));
    check(!call(drop_port, {.rdi=port}));
    check(call(state, {.rdi=port, .rsi=status}) == stale);
    check(!call(drop_user, {.rdi=user}));
    check(!call(destroy, {.rdi=ctx}));
    check(call(push, {.rdi=ctx}) == stale && call(destroy, {.rdi=ctx}) == stale);

    check(!call(legacy_init) && call(legacy_init) == 0x8026000e);
    check(call(legacy_state, {.rdi=1, .rsi=status}) == 0x80260003);
    check(call(legacy_state, {.rdi=UINT32_MAX}) == 0x80260004);
    check(call(open, {.rdi=255, .r8=48000, .r9=1}) == 0x80260006);
    const auto handle = call(open, {.rdi=255, .rcx=256, .r8=48000, .r9=1});
    check(handle && handle < 0x80000000);
    check(!call(volume, {.rdi=handle, .rsi=3, .rdx=base+512}));
    check(call(output, {.rdi=handle, .rsi=ro+page-1023}) == 0x80260004);
    check(call(output, {.rdi=handle, .rsi=base+1024}) == 256);
    check(!call(close, {.rdi=handle}));
    check(call(output, {.rdi=handle}) == 0x80260003);
    check(call(legacy_state, {.rdi=handle, .rsi=status}) == 0x80260001);
    // Query each legacy route with canaries. Its output is exactly 24 bytes,
    // independent of queue state, channel gain and the newer 64-byte ABI.
    struct Route { uint32_t type, format, expected; };
    for (auto route : {Route{0,0,0x10001}, {0,2,0x20001}, {1,1,0x20001}, {126,2,0x20001},
                       {2,1,0x10040}, {3,1,0x10040}, {4,1,0x10004}, {10,1,0x10004}, {127,2,0x80}}) {
        const auto port = call(open, {.rdi=255, .rsi=route.type, .rcx=256, .r8=48000, .r9=route.format});
        check(port == handle);
        poison(status);
        const auto prior = memory.data;
        for (uint64_t pointer : std::array<uint64_t,4>{0, ro, ro-23, UINT64_MAX-22})
            check(call(legacy_state, {.rdi=port, .rsi=pointer}) == 0x80260004 && memory.data == prior);
        check(!call(legacy_state, {.rdi=port, .rsi=status}));
        using LegacyState = std::array<uint32_t,6>;
        check(load(status, LegacyState{}) == LegacyState{route.expected,127} &&
              load(status-8,guard)==guard && load(status+24,guard)==guard);
        check(!call(legacy_state, {.rdi=port, .rsi=ro-24}));
        check(!call(close, {.rdi=port}));
        check(call(legacy_state, {.rdi=port, .rsi=status}) == (route.type ? 0x80260003 : 0x80260001));
    }
    services::ScopedAudio legacy_first;
    check(!legacy_first.dispatch(legacy_init, memory, {}));
    check(legacy_first.dispatch(init, memory, {}) == 0x80268004);
}
