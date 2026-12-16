#pragma once
#include "runtime/agc_pixel.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_prim.hpp"
#include "services/memory.hpp"
#include "prim_update.hpp"

#include <string_view>

inline void test_agc_pixel() {
    using namespace ps5;
    constexpr uint64_t gs = 0x100020000ull, ps = 0x100030000ull, stack = 0x40000;
    constexpr uint64_t rsp = stack + 8, dst = rsp + 8;
    const cpu::Registers args{.rsp = rsp, .rdi = dst, .rsi = gs, .rdx = ps, .rbp = rsp + 0x138};
    auto engine = cpu::unicorn();
    for (auto base : {gs, ps, stack}) engine->map(base, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(gs + 64, 376u);
    put(gs + 90, uint8_t{2});
    put(gs + 56, gs + 364);
    put(gs + 86, uint16_t{3});
    // Duplicate semantic 7 tests first-match behavior. Mapping uses five bits.
    put(gs + 364, std::array{0x00000007u, 0x00000907u, 0x00002502u});
    put(ps + 64, 368u);
    put(ps + 90, uint8_t{1});
    put(ps + 48, ps + 352);
    put(ps + 80, 4u);
    put(ps + 352, std::array{0x20000007u, 0x10400002u, 0x01000007u, 0x30400008u});
    std::array<uint32_t, 66> expected{};
    expected.front() = 0xfeed;
    expected.back() = 0xbeef;
    put(dst - 4, expected);
    auto verify = [&](uint64_t output) {
        std::array<uint8_t, sizeof(expected)> bytes{};
        engine->read(output - 4, bytes);
        if (std::bit_cast<decltype(expected)>(bytes) != expected)
            throw std::runtime_error("wrong pixel interpolant output");
    };
    auto reject = [&](const cpu::Registers& input, std::string_view reason,
                      runtime::PixelFrame frame = runtime::PixelFrame::bind) {
        try {
            runtime::agc_pixel(*engine, input, frame);
        } catch (const std::runtime_error& e) {
            if (e.what() != reason) throw;
            verify(dst);
            return;
        }
        throw std::runtime_error("invalid pixel mapping accepted");
    };
    auto wrong = args;
    wrong.rbp += 16;
    reject(wrong, "invalid_interpolant_frame");
    auto update = args;
    update.rsp += 512;
    update.rbp = update.rsp + 0x38;
    update.rdi = update.rsp + 0x60;
    put(update.rdi - 4, expected);
    reject(update, "invalid_interpolant_frame");
    reject(args, "invalid_interpolant_frame", runtime::PixelFrame::update);
    wrong = update;
    wrong.rdi = update.rsp + 8;
    reject(wrong, "invalid_interpolant_frame", runtime::PixelFrame::update);
    wrong = update;
    wrong.rbp = update.rsp + 0x138;
    reject(wrong, "invalid_interpolant_frame", runtime::PixelFrame::update);
    verify(update.rdi);
    put(ps + 80, 33u);
    reject(args, "invalid_interpolant_semantics");
    put(ps + 80, 4u);
    put(gs + 86, uint16_t{4});
    reject(args, "invalid_interpolant_semantics");
    put(gs + 86, uint16_t{3});
    put(ps + 364, 0x00200008u);
    reject(args, "unsupported_interpolant_f16");
    put(ps + 364, 0x30400008u);
    engine->protect_data(stack, 16384, 4);
    reject(args, "invalid_interpolant_output");
    engine->protect_data(stack, 16384, 6);
    for (uint32_t i = 0; i < 32; ++i) {
        expected[2 * i + 1] = 0x191 + i;
        expected[2 * i + 2] = i;
    }
    put(ps + 80, 0u);
    if (runtime::agc_pixel(*engine, args)) throw std::runtime_error("zero input mapping failed");
    verify(dst);
    put(ps + 80, 4u);
    expected[2] = 0x200; // matched hardware slot zero and PS default
    expected[4] = 0x505; // flat
    expected[6] = 0x420; // custom
    expected[8] = 0x320; // missing semantic
    if (runtime::agc_pixel(*engine, args)) throw std::runtime_error("pixel mapping failed");
    verify(dst);
    if (runtime::agc_pixel(*engine, update, runtime::PixelFrame::update))
        throw std::runtime_error("pixel update mapping failed");
    verify(update.rdi);

    // Continue the update on the same stack. Its primitive output follows
    // the 256-byte interpolant array and supplies the final CX pair.
    using namespace runtime;
    MainCall main{};
    live_profile::append_prim_update(main.stream_prim, 0x800000, update.rsp, live_profile::PrimitiveCaller::state);
    const auto* group = select_primitive_group(main, update.rsp);
    if (!group || group->front().service != Service::interpolant)
        throw std::runtime_error("missing update mapping");
    put(gs, 0x34333231u);
    put(gs + 4, 0x18u);
    put(gs + 40, gs + 312);
    put(gs + 88, uint16_t{48});
    put(gs + 312, std::array<uint32_t,12>{0x25b, 0x100, 0x2d5, 0x2412010, 0,0,0,0, 0x2ce,7,0x25c,9});
    const auto sp = group->at(1).rsp;
    if (agc_prim(*engine, {.rsp = sp, .rdi = sp + 0x120, .rsi = sp + 8, .rcx = gs, .r8 = 4}))
        throw std::runtime_error("wrapped primitive generation failed");
    constexpr uint64_t packet = stack + 0x1000, table = stack + 0x2000;
    RegisterList cx{packet, table, 114};
    put(packet, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000u, 114});
    PublishedDraws published;
    if (!published.context.extend(*engine, cx)) throw std::runtime_error("missing CX prefix");
    const auto dst_pair = table + 8*cx.count;
    services::guest_memcpy(engine->memory(), dst_pair, group->at(2).source, 8);
    cx.pending = 1;
    if (!published.context.copied(*engine, cx) || published.ready(*engine, packet))
        throw std::runtime_error("unpublished CX pair accepted");
    if (agc_cx_add(*engine, {.rdi = packet, .rsi = group->at(3).output}))
        throw std::runtime_error("CX count update failed");
    cx.pending = 0;
    ++cx.count;
    std::array<uint8_t,8> pair{};
    engine->read(dst_pair, pair);
    if (std::bit_cast<uint64_t>(pair) != (2ull << 32 | 0x29b) ||
        !published.context.extend(*engine, cx) || !published.ready(*engine, packet))
        throw std::runtime_error("wrong wrapped primitive publication");
    put(dst_pair + 4, 1u);
    if (published.ready(*engine, packet)) throw std::runtime_error("changed primitive pair accepted");
}
