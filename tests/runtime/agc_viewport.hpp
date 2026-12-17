#pragma once
#include "runtime/agc_viewport.hpp"
#include "runtime/agc_pair.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_copy_guard.hpp"
#include "runtime/agc_surface_append.hpp"
#include "runtime/agc_compute_guard.hpp"
#include "runtime/agc_event.hpp"
#include "services/memory.hpp"
#include <map>

template<size_t Count>
inline void test_viewport_pairs() {
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    std::array<uint32_t, 2 * Count> pairs{};
    constexpr auto truncated = 16384 - sizeof(pairs) + sizeof(uint32_t);
    auto store = [&](uint64_t address) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(pairs)>>(pairs));
    };
    for (size_t i = 0; i < pairs.size(); i += 2) pairs[i] = uint32_t(0x100 + i);
    store(layout);
    for (size_t i = 1; i < pairs.size(); i += 2) pairs[i] = uint32_t(0x3f800000 + i);
    store(source);
    auto valid = [&](bool copied) { return runtime::valid_viewport<Count>(*engine, layout, source, table, copied); };
    if (valid(false)) throw std::runtime_error("CPU-only viewport table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false) || valid(true) ||
        runtime::valid_viewport<Count>(*engine, layout, source, table + truncated, false) ||
        runtime::valid_viewport<Count>(*engine, layout, source + truncated, table, false) ||
        runtime::valid_viewport<Count>(*engine, layout + truncated, source, table, false))
        throw std::runtime_error("invalid viewport pre-copy checks");
    services::guest_memcpy(engine->memory(), table, source, sizeof(pairs));
    if (!valid(true)) throw std::runtime_error("valid viewport copy rejected");
    for (size_t i = 0; i < pairs.size(); ++i) {
        pairs[i] ^= 0x80000000u;
        store(table);
        if (valid(true)) throw std::runtime_error("changed viewport copy accepted");
        store(source);
        if (valid(false) != bool(i & 1) || valid(true) != bool(i & 1))
            throw std::runtime_error("viewport register validation");
        pairs[i] ^= 0x80000000u;
        store(source);
    }
}

inline void test_outer_viewport() {
    using namespace ps5;
    constexpr uint64_t bias = 0x400000, sp = 0x100008, dcb = 0x200000, owner = 0x300000;
    runtime::OuterViewport viewport;
    std::map<uint64_t, uint64_t> saved{
        {sp + 0x100, dcb}, {sp + 0x138, sp + 0x1a8}, {sp + 0x140, bias + 0x2628fb},
        {sp + 0x188, owner}, {sp + 0x190, owner}, {sp + 0x1a8, sp + 0x228},
        {sp + 0x1b0, bias + 0x263b32}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto frame = [&] { return viewport.frame(sp, bias, dcb, owner, word); };
    if (!frame() || viewport.frame(UINT64_MAX - 0x228, bias, dcb, owner, word) ||
        viewport.frame(sp, UINT64_MAX, dcb, owner, word))
        throw std::runtime_error("outer viewport bounds");
    for (auto& pair : saved) {
        ++pair.second;
        if (frame()) throw std::runtime_error("changed outer viewport frame");
        --pair.second;
    }
    saved[sp + 0x140] = bias + 0x261efd;
    if (frame()) throw std::runtime_error("early viewport accepted after outer sync");

    constexpr uint64_t source = sp + 72, table = 0x500000;
    auto engine = cpu::unicorn();
    engine->map(sp - 8, 16384, 6);
    engine->map(table, 16384, 6);
    runtime::OuterViewport::Bytes bytes{};
    bytes.front() = 1;
    bytes.back() = 2;
    engine->write(source, bytes);
    if (viewport.check(*engine, source, table, true) ||
        viewport.check(*engine, source, UINT64_MAX, false) ||
        !viewport.check(*engine, source, table, false) ||
        viewport.check(*engine, source, table, false) ||
        viewport.check(*engine, source, table + 8, true))
        throw std::runtime_error("outer viewport copy ownership");
    services::guest_memcpy(engine->memory(), table, source, bytes.size());
    if (!viewport.check(*engine, source, table, true))
        throw std::runtime_error("outer viewport snapshot rejected");
    constexpr auto old_table = table - 61 * 8;
    constexpr auto next = table + 80;
    auto closes = [&] { return viewport.closes(*engine, old_table, 71, next); };
    if (!closes() || viewport.closes(*engine, old_table, 70, next - 8) ||
        viewport.closes(*engine, old_table, 72, next + 8) ||
        viewport.closes(*engine, old_table + 8, 71, next + 8) ||
        viewport.closes(*engine, old_table, 71, next - 8) ||
        viewport.closes(*engine, UINT64_MAX - 7, 71, 560) ||
        runtime::OuterViewport{}.closes(*engine, old_table, 71, next))
        throw std::runtime_error("incorrect viewport restart allocation");
    for (auto& byte : bytes) {
        byte ^= 1;
        engine->write(source, bytes);
        engine->write(table, bytes);
        if (closes() || viewport.check(*engine, source, table, true))
            throw std::runtime_error("rewritten outer viewport accepted");
        byte ^= 1;
    }
}

inline void test_restored_viewport() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, bias = 0x400000, dcb = 0x200000, owner = 0x300000;
    constexpr uint32_t exit_index = 11;
    OuterViewport viewport{};
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xc8, 320}, {sp + 0xd0, 180}, {sp + 0xe8, 320},
        {sp + 0xf0, 0x3f80000000000000ull}, {sp + 0x100, dcb},
        {sp + 0x138, sp + 0x1a8}, {sp + 0x140, bias + 0x262965},
        {sp + 0x158, 0x42b400000000000bull}, {sp + 0x160, 144ull << 32},
        {sp + 0x168, (11ull << 32) | 2544}, {sp + 0x188, owner},
        {sp + 0x190, owner}, {sp + 0x1a8, sp + 0x228},
        {sp + 0x1b0, bias + 0x263b32}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    auto valid = [&] {
        return viewport.frame(sp, bias, dcb, owner, word, true) &&
               viewport.next_tile(sp, word, exit_index);
    };
    if (!valid() || viewport.frame(sp, bias, dcb, owner, word) ||
        viewport.next_tile(sp, word, 1) || viewport.next_tile(sp, word, exit_index - 1) ||
        viewport.next_tile(sp, word, exit_index + 1))
        throw std::runtime_error("restore confused with loop body");
    for (auto& item : saved) {
        ++item.second;
        if (valid()) throw std::runtime_error("changed restore frame");
        --item.second;
    }
    // The next state frame starts 80 bytes above the viewport.
    constexpr auto context_sp = sp + 0x50;
    PostDrawContext selected{context_sp, bias + 0x26299d, bias + 0x2d773e0, 0x27};
    saved[owner + 0xe30] = selected.state;
    auto active = [&] {
        return selected.after_tiles(context_sp, bias, word) && selected.selected(owner, word);
    };
    if (!active()) throw std::runtime_error("post-loop context rejected");
    for (auto a : {sp + 0x158, sp + 0x160, sp + 0x168, owner + 0xe30}) {
        ++saved[a];
        if (active()) throw std::runtime_error("changed post-loop context");
        --saved[a];
    }
    selected.selector = 0x24;
    if (active()) throw std::runtime_error("reused prior selector at loop exit");
    selected.selector = 0x27;
    selected.resume = bias + 0x262830;
    if (active()) throw std::runtime_error("reused prior return at loop exit");
    saved[sp + 0x140] = bias + 0x2628fb;
    if (valid()) throw std::runtime_error("loop resume accepted at restore");
    saved[sp + 0x140] = bias + 0x262965;
    saved[sp + 0x168] = (10ull << 32) | 2400;
    saved[sp + 0x158] = 10;
    if (valid()) throw std::runtime_error("early viewport restore");
    saved[sp + 0x168] = (11ull << 32) | 2544;
    saved[sp + 0x158] = 11;
    saved[sp + 0xf0] = 0;
    if (!valid()) throw std::runtime_error("unrelated upper dword rejected");
    auto missing = [](uint64_t) -> uint64_t { throw std::runtime_error("unbounded restore read"); };
    if (viewport.restored(UINT64_MAX - 0x168, missing) ||
        viewport.frame(sp, UINT64_MAX - 0x2628fb, dcb, owner, missing, true))
        throw std::runtime_error("restore arithmetic overflow");
}

inline void test_second_viewport() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008;
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xc8, 640}, {sp + 0xd0, 180}, {sp + 0xe8, 640},
        {sp + 0xf0, (0x3f800000ull << 32) | 320},
        {sp + 0x160, 144ull << 32}, {sp + 0x168, (1ull << 32) | 1104}};
    OuterViewport viewport{};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto valid = [&] { return viewport.next_tile(sp, word); };
    if (!valid() || viewport.next_tile(0, word) || viewport.next_tile(UINT64_MAX - 0x168, word))
        throw std::runtime_error("second viewport bounds");
    for (auto& slot : saved) {
        ++slot.second;
        if (valid()) throw std::runtime_error("changed second viewport caller");
        --slot.second;
    }
    saved[sp + 0xf0] = 0;
    if (valid()) throw std::runtime_error("first viewport origin accepted");
    saved[sp + 0xf0] = 320;
    if (!valid()) throw std::runtime_error("unrelated packed value rejected");
    saved[sp + 0x168] = 1104;
    if (valid()) throw std::runtime_error("first viewport iteration reused");
    saved[sp + 0x168] = (1ull << 32) | 1104;
    saved[sp + 0x160] = 12ull << 32;
    if (valid()) throw std::runtime_error("stale streamed draw count");

    saved[sp + 0x160] = 144ull << 32;
    saved[sp + 0x168] = (2ull << 32) | 1248;
    saved[sp + 0xc8] = saved[sp + 0xe8] = 960;
    saved[sp + 0xf0] = 640;
    if (valid() || !viewport.next_tile(sp, word, 2))
        throw std::runtime_error("third viewport failed to advance");
    for (auto& item : saved) {
        ++item.second;
        if (viewport.next_tile(sp, word, 2)) throw std::runtime_error("changed viewport iteration");
        --item.second;
    }
    saved[sp + 0xc8] = 320;
    saved[sp + 0xd0] = 360;
    saved[sp + 0xe8] = (180ull << 32) | 320;
    saved[sp + 0xf0] = 0;
    saved[sp + 0x168] = (4ull << 32) | 1536;
    if (!viewport.next_tile(sp, word, 4)) throw std::runtime_error("second row rejected");
    saved[sp + 0xe8] = 320;
    if (viewport.next_tile(sp, word, 4)) throw std::runtime_error("first row accepted twice");
    for (auto index : {0u, ps5::gpu::outer_stream_limit, UINT32_MAX})
        if (viewport.next_tile(sp, word, index))
            throw std::runtime_error("invalid viewport index");
    for (uint32_t i = 0; i < ps5::gpu::outer_stream_limit; ++i) {
        const uint32_t start = 1104 + 144 * i;
        if (ps5::gpu::outer_first(i) != start || !ps5::gpu::typed_vertex_range(144, start) ||
            ps5::gpu::typed_vertex_range(144, start - 1) || ps5::gpu::typed_vertex_range(144, start + 1) ||
            ps5::gpu::typed_vertex_range(143, start))
            throw std::runtime_error("unbounded stream slice");
    }
    if (ps5::gpu::typed_vertex_range(144, ps5::gpu::outer_first(ps5::gpu::outer_stream_limit)))
        throw std::runtime_error("stream slice beyond register page");
}

inline void test_surface_frame() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, dcb = 0x200000, state = 0x300000;
    constexpr uint64_t old_return = 0x401234;
    const NestedSurface nested{sp, 0x402000, 0x403000, 0x501000, 0x601000};
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xd8, sp + 0xf8}, {sp + 0xe8, dcb}, {sp + 0xf0, nested.target},
        {sp + 0xf8, sp + 0x128}, {sp + 0x100, nested.resume},
        {sp + 0x110, nested.target}, {sp + 0x118, nested.storage},
        {sp + 0x128, sp + 0x198}, {sp + 0x130, nested.parent_resume}};
    auto word = [&](uint64_t address) {
        const auto it = saved.find(address);
        return it == saved.end() ? uint64_t{} : it->second;
    };
    auto valid = [&](uint64_t pass, const NestedSurface& site) {
        return valid_surface_frame(sp, dcb, pass, site, word);
    };
    if (!valid(0, nested)) throw std::runtime_error("nested surface frame rejected");
    // The direct restart reuses this stack and inner resume, with a
    // different outer caller and two references to a different target.
    auto direct = nested;
    direct.parent_resume += 0x100;
    direct.target += 0x200;
    saved[sp + 0x130] = direct.parent_resume;
    if (valid(0, direct) || valid(0, nested)) throw std::runtime_error("mixed target owners");
    saved[sp + 0xf0] = direct.target;
    if (valid(0, direct)) throw std::runtime_error("partial target switch");
    saved[sp + 0x110] = direct.target;
    if (!valid(0, direct) || valid(0, nested)) throw std::runtime_error("wrong direct target");
    saved[sp + 0xf0] = saved[sp + 0x110] = nested.target;
    saved[sp + 0x130] = nested.parent_resume;
    if (valid(old_return, nested) || valid(0, {}))
        throw std::runtime_error("unowned nested surface");
    for (auto& [address, value] : saved) {
        ++value;
        if (valid(0, nested)) throw std::runtime_error("changed nested surface frame");
        --value;
    }
    for (auto field : {&NestedSurface::sp, &NestedSurface::resume, &NestedSurface::parent_resume,
                       &NestedSurface::target, &NestedSurface::storage}) {
        auto wrong = nested;
        ++(wrong.*field);
        if (valid(0, wrong)) throw std::runtime_error("changed nested surface profile");
    }
    // Reject a wrapped frame before looking up any guest word.
    auto wrapped = nested;
    wrapped.sp = UINT64_MAX - 0x197;
    if (valid_surface_frame(wrapped.sp, dcb, 0, wrapped, [](uint64_t) -> uint64_t {
            throw std::runtime_error("read from wrapped surface frame");
        })) throw std::runtime_error("accepted wrapped surface frame");
    if (valid_surface_frame(sp, dcb + 8, 0, nested, word))
        throw std::runtime_error("wrong command buffer for nested surface");
    auto missing = nested;
    missing.target = 0;
    saved[sp + 0xf0] = saved[sp + 0x110] = 0;
    if (valid(0, missing)) throw std::runtime_error("missing nested surface target");
    saved[sp + 0xf0] = saved[sp + 0x110] = nested.target;

    // The regular path still requires its active pass and the target
    // pointer stored in the state object, even with a nested site present.
    saved[sp + 0xf8] = sp + 0x168;
    saved[sp + 0x100] = old_return;
    saved[sp + 0x148] = state;
    saved[state + 0x680] = nested.target;
    auto other = nested;
    other.sp += 0x30;
    if (!valid(old_return, other) || valid(0, other) || valid(old_return + 1, other) ||
        valid(old_return, nested)) throw std::runtime_error("mixed surface callers");
    // Replacing both storage and its selected target is self-consistent,
    // but cannot consume the pass opened by the post-draw selector.
    saved[sp + 0x168] = sp + 0x1e8;
    constexpr uint64_t post_target = 0x511000;
    saved[sp + 0xf0] = saved[state + 0x690] = post_target;
    saved[sp + 0x150] = state;
    auto post = [&] { return valid_surface_frame(sp, dcb, old_return, other, word, state, post_target); };
    if (!post()) throw std::runtime_error("post-draw surface rejected");
    if (valid_surface_frame(sp, dcb, old_return, other, word, state, 0) ||
        valid_surface_frame(sp, dcb, old_return, other, word, 0, post_target) ||
        valid_surface_frame(sp, dcb, old_return + 1, other, word, state, post_target) ||
        valid_surface_frame(sp, dcb, old_return, nested, word, state, post_target))
        throw std::runtime_error("mixed post-draw surface profile");
    saved[sp + 0x148] = state + 8;
    saved[state + 0x698] = post_target;
    if (post()) throw std::runtime_error("replaced post-draw storage accepted");
    saved[sp + 0x148] = state;
    ++saved[sp + 0x168];
    if (post()) throw std::runtime_error("changed post-draw parent accepted");
    --saved[sp + 0x168];
    ++saved[sp + 0x150];
    if (post()) throw std::runtime_error("changed second storage pointer accepted");
    --saved[sp + 0x150];
    saved[sp + 0xf0] = nested.target;
    if (post()) throw std::runtime_error("previous target accepted");
    saved[state + 0x690] = nested.target;
    if (post()) throw std::runtime_error("substituted post-draw target accepted");
    constexpr uint64_t restored_target = 0x522000, restored_return = old_return + 16;
    saved[sp + 0x100] = restored_return;
    saved[sp + 0xf0] = saved[state + 0x698] = restored_target;
    saved[state + 0x690] = post_target;
    auto restored = [&] {
        return valid_surface_frame(sp, dcb, restored_return, other, word, state, restored_target, 0x698);
    };
    if (!restored() || post()) throw std::runtime_error("restored target rejected");
    for (auto key : {sp + 0x100, sp + 0xf0, sp + 0x148, sp + 0x150, sp + 0x168, state + 0x698}) {
        ++saved[key];
        if (restored()) throw std::runtime_error("changed restored target accepted");
        --saved[key];
    }
    saved[state + 0x6e0] = restored_target;
    auto split = [&] {
        return valid_surface_frame(sp, dcb, restored_return, other, word, state, restored_target, 0x6e0);
    };
    if (!split()) throw std::runtime_error("split target rejected");
    ++saved[state + 0x6e0];
    if (split()) throw std::runtime_error("split accepted a target from another slot");
    constexpr uint64_t compute_target = 0x523000, compute_return = old_return + 32;
    saved[sp + 0xf0] = saved[state + 0x6d0] = compute_target;
    saved[sp + 0x100] = compute_return;
    auto compute = [&] {
        return valid_surface_frame(sp, dcb, compute_return, other, word, state, compute_target, 0x6d0);
    };
    if (!compute() || split() || restored()) throw std::runtime_error("post-compute surface rejected");
    for (auto key : {sp + 0xf0, sp + 0x100, sp + 0x148, sp + 0x150, sp + 0x168, state + 0x6d0}) {
        ++saved[key];
        if (compute()) throw std::runtime_error("changed compute surface accepted");
        --saved[key];
    }
    constexpr uint64_t pixel_target = 0x524000, pixel_return = old_return + 48;
    saved[sp + 0x100] = pixel_return;
    saved[sp + 0xf0] = saved[state + 0x6e8] = pixel_target;
    auto pixel = [&] {
        return valid_surface_frame(sp, dcb, pixel_return, other, word, state, pixel_target, 0x6e8);
    };
    if (!pixel() || compute() || split()) throw std::runtime_error("pixel target rejected");
    for (auto key : {sp + 0xf0, sp + 0x100, sp + 0x148, sp + 0x150, sp + 0x168, state + 0x6e8}) {
        ++saved[key];
        if (pixel()) throw std::runtime_error("changed pixel surface accepted");
        --saved[key];
    }
    // The viewport loop returns to another target on the same stack.
    constexpr uint64_t exit_target = 0x525000, exit_return = old_return + 64;
    saved[sp + 0x100] = exit_return;
    saved[sp + 0xf0] = saved[state + 0x6a0] = exit_target;
    auto exit_frame = [&] {
        return valid_surface_frame(sp, dcb, exit_return, other, word, state, exit_target, 0x6a0);
    };
    if (!exit_frame() || pixel() || compute() || restored())
        throw std::runtime_error("post-loop surface rejected");
    for (auto key : {sp + 0xf0, sp + 0x100, sp + 0x148, sp + 0x150, sp + 0x168, state + 0x6a0}) {
        ++saved[key];
        if (exit_frame()) throw std::runtime_error("changed post-loop surface accepted");
        --saved[key];
    }
    constexpr uint64_t sampled_target = 0x526000, sampled_return = old_return + 80;
    saved[sp + 0x100] = sampled_return;
    saved[sp + 0xf0] = saved[state + 0x6b0] = sampled_target;
    auto sampled = [&] {
        return valid_surface_frame(sp, dcb, sampled_return, other, word, state, sampled_target, 0x6b0);
    };
    if (!sampled() || exit_frame() || pixel()) throw std::runtime_error("sampled surface rejected");
    for (auto key : {sp + 0xf0, sp + 0x100, sp + 0x148, sp + 0x150, sp + 0x168, state + 0x6b0}) {
        ++saved[key];
        if (sampled()) throw std::runtime_error("changed sampled surface accepted");
        --saved[key];
    }
    constexpr uint64_t clear_target = 0x527000, clear_return = old_return + 96;
    saved[sp + 0x100] = clear_return;
    saved[sp + 0xf0] = saved[state + 0x680] = clear_target;
    auto cleared = [&] {
        return valid_surface_frame(sp, dcb, clear_return, other, word, state, clear_target, 0x680);
    };
    if (!cleared() || sampled() || exit_frame()) throw std::runtime_error("post-clear surface rejected");
    ++saved[state + 0x680];
    if (cleared()) throw std::runtime_error("changed post-clear target accepted");
    --saved[state + 0x680];
    saved[sp + 0x100] = restored_return;
    saved[sp + 0xf0] = saved[state + 0x698] = post_target;
    if (restored()) throw std::runtime_error("earlier surface reused after selector restore");
    saved[sp + 0x100] = old_return;
    saved[sp + 0xf0] = nested.target;
    ++saved[state + 0x680];
    if (valid(old_return, other)) throw std::runtime_error("changed surface target");
}

// Keep a valid restore beside each current frame. Matching its caller,
// owner and DCB cannot choose the current surface layout.
inline void test_surface_frame_matrix() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t owner = 0x300000, dcb = 0x200000, restore_sp = 0x140008;
    constexpr uint64_t restore_target = 0x513000, state_return = 0x404000, state_caller = 0x405000;
    const PostDrawContext restore{restore_sp, state_return, 0x520000, 0x20,
                                  {restore_target, 0x6e0, 0x406000, 0x407000}};
    const std::map<uint64_t, uint64_t> stale{
        {owner + 0x6e0, restore_target}, {owner + 0xd50, restore.state},
        {restore_sp + 0x68, restore_sp + 0xb8}, {restore_sp + 0x90, dcb},
        {restore_sp + 0xa0, restore.state}, {restore_sp + 0xb8, restore_sp + 0xe8},
        {restore_sp + 0xc0, state_caller}, {restore_sp + 0xd4, restore.selector},
        {restore_sp + 0xd8, owner}, {restore_sp + 0xe8, restore_sp + 0x138},
        {restore_sp + 0xf0, restore.resume}, {restore_sp + 0x128, restore_target},
        {restore_sp + 0x130, owner}, {restore_sp + 0x138, restore_sp + 0x1a8},
        {restore_sp + 0x140, restore.wrapper.resume}, {restore_sp + 0x188, owner},
        {restore_sp + 0x190, owner}, {restore_sp + 0x1a8, restore_sp + 0x228},
        {restore_sp + 0x1b0, restore.wrapper.outer},
    };

    constexpr NestedSurface nested{0x100008, 0x402000, 0x403000, 0x501000, owner};
    constexpr NestedSurface direct{nested.sp, nested.resume, 0x403100, 0x502000, owner};
    struct Profile {
        uint64_t sp, pass, owner, target, slot;
        NestedSurface direct;
    };
    constexpr std::array profiles{
        Profile{nested.sp, 0, 0, nested.target, 0, nested},
        Profile{direct.sp, 0, 0, direct.target, 0, direct},
        Profile{0x110008, 0x408000, 0, 0x503000, 0x680, nested},
        Profile{0x110008, 0x409000, owner, 0x504000, 0x698, nested},
    };
    for (const auto& current : profiles) {
        auto saved = stale;
        const auto sp = current.sp;
        saved[sp + 0xd8] = sp + 0xf8;
        saved[sp + 0xe8] = dcb;
        saved[sp + 0xf0] = current.target;
        if (!current.pass) {
            saved[sp + 0xf8] = sp + 0x128;
            saved[sp + 0x100] = current.direct.resume;
            saved[sp + 0x110] = current.target;
            saved[sp + 0x118] = owner;
            saved[sp + 0x128] = sp + 0x198;
            saved[sp + 0x130] = current.direct.parent_resume;
        } else {
            saved[sp + 0xf8] = sp + 0x168;
            saved[sp + 0x100] = current.pass;
            saved[sp + 0x148] = owner;
            saved[sp + 0x150] = owner;
            saved[sp + 0x168] = sp + 0x1e8;
            saved[owner + current.slot] = current.target;
        }
        auto word = [&](uint64_t at) {
            const auto it = saved.find(at);
            return it == saved.end() ? uint64_t{} : it->second;
        };
        auto matches = [&](const Profile& profile) {
            return valid_surface_frame(sp, dcb, profile.pass, profile.direct, word,
                                       profile.owner, profile.owner ? profile.target : 0, profile.slot);
        };
        if (!restore.matches(restore_sp, state_caller, owner, dcb, word))
            throw std::runtime_error("invalid retained surface restore fixture");
        for (const auto& candidate : profiles)
            if (matches(candidate) != (&candidate == &current))
                throw std::runtime_error("ambiguous generated surface layout");

        MainCall main;
        PlatformCall copy{Service::cx_copy, 1, 0x410000, sp, 16, sp + 72, 0x411000};
        auto add = copy;
        add.service = Service::cx_add;
        add.return_pc += 0x10;
        copy.callers = add.callers = PlatformCall::Callers{sp + 56, sp + 0xd8, copy.length, 0x412000};
        saved[sp + 56] = sp + 0xd8;
        saved[sp + 64] = copy.length;
        saved[sp + 0xe0] = copy.callers->parent_resume;
        main.update_calls = {copy, add};
        const cpu::Registers request{.rsp = sp, .rbp = sp + 56};
        RegisterList list{0x600000, 0x610000, 17, 0, 33};
        PublishedDraws published;
        auto accepts = [&](const PlatformCall& op, bool adding) {
            const auto site = select_update_callback(main, op.return_pc, request.rsp, word);
            if (site == main.update_calls.end()) return false;
            try {
                require_context_caller(true, *site, list, adding, request, main, published, word);
            } catch (const std::runtime_error&) {
                return false;
            }
            return matches(current);
        };
        if (!accepts(copy, false) || accepts(add, true))
            throw std::runtime_error("surface add admitted before its copy");
        list.pending = 16;
        if (accepts(copy, false) || !accepts(add, true))
            throw std::runtime_error("surface copy admitted twice");

        saved[sp + 0xe0] = restore.resume;
        if (select_update_callback(main, add.return_pc, sp, word) == main.update_calls.end() || accepts(add, true))
            throw std::runtime_error("registered surface callback accepted a stale parent");
        saved[sp + 0xe0] = copy.callers->parent_resume;

        saved[sp + 0xf0] = restore_target;
        saved[current.pass ? owner + current.slot : sp + 0x110] = restore_target;
        // The initial pass sources its target from the default slot. Its
        // frame check alone does not pin a stable target identity.
        if (accepts(add, true) != (current.pass && !current.owner) ||
            !restore.matches(restore_sp, state_caller, owner, dcb, word))
            throw std::runtime_error("wrong surface ownership after target replacement");
    }
}

inline void test_surface_append() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x600000, packet = base + 32, table = base + 16384;
    constexpr uint64_t descriptor = 0xb00000, source = descriptor + 512, layout = descriptor + 1024;
    constexpr uint64_t allocation_size = 4 * 1024 * 1024, end = base + 512;
    auto engine = cpu::unicorn();
    engine->map(base, allocation_size, 6);
    engine->protect_data(base, allocation_size, 6);
    engine->map(descriptor, 16384, 6);
    auto put = [&](uint64_t address, const auto& data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(data)>>(data));
    };
    std::array<uint32_t, 32> words{};
    for (unsigned i = 0; i < words.size(); ++i) words[i] = i + 1;
    put(source, words);
    put(layout, words);
    put(layout + sizeof(words), words);
    put(descriptor, std::array{base, base + allocation_size, end, table});

    for (uint64_t depth : {0u, 32u}) {
        const auto sp = descriptor + 0x808 + depth;
        PlatformCall copy{Service::cx_copy, 1, 0x410000, sp, 16, source, 0x411000};
        copy.callers = PlatformCall::Callers{sp + 56, sp + 216, copy.length, 0x412000 + depth};
        auto add = copy;
        add.service = Service::cx_add;
        add.return_pc += 16;
        MainCall main;
        main.update_calls = {copy, add};
        const auto& callers = *copy.callers;
        auto parent_resume = callers.parent_resume;
        auto word = [&](uint64_t at) {
            if (at == callers.rbp) return callers.parent;
            if (at == callers.rbp + 8) return callers.resume;
            return parent_resume;
        };
        RegisterList active{packet, table, 1, 0, 17};
        PublishedList saved{indirect::cx};
        put(packet, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000u, 1});
        std::array<uint32_t, 32> sentinel{};
        put(table + 8, sentinel);
        if (!saved.extend(*engine, active)) throw std::runtime_error("surface prefix missing");
        SurfaceAppend append;
        const CommandAllocation allocation{descriptor, base, 1, end, table};
        const cpu::Registers transfer{.rsp = sp, .rdi = table + 8, .rsi = source,
                                      .rdx = sizeof(words), .rbp = callers.rbp};
        const cpu::Registers publish{.rsp = sp, .rdi = packet, .rsi = 16, .rbp = callers.rbp};
        auto apply = [&](CommandAllocation current, const PlatformCall& site, const cpu::Registers& regs,
                         uint64_t source_layout) {
            const auto selected = select_update_callback(main, site.return_pc, regs.rsp, word);
            if (selected == main.update_calls.end()) throw std::runtime_error("unregistered surface callback");
            require_context_caller(true, *selected, active, site.service == Service::cx_add,
                                   regs, main, {}, word);
            return append.apply(*engine, current, *selected, regs, source_layout, active, saved);
        };
        auto reject = [&](auto&& operation) {
            const auto before = active;
            const auto prior = saved;
            std::array<uint8_t, sizeof(words)> destination{}, after{};
            auto& memory = engine->memory();
            if (memory.read(table + 8, destination) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable surface fixture");
            try { operation(); }
            catch (const std::runtime_error&) {
                indirect::verify_list(*engine, packet, indirect::cx, table, before.count);
                if (active.count == before.count && active.pending == before.pending &&
                    saved.list.count == prior.list.count && saved.list.pending == prior.list.pending &&
                    saved.bytes == prior.bytes &&
                    memory.read(table + 8, after) == cpu::CopyResult::ok && destination == after) return;
                throw std::runtime_error("surface rejection changed publication");
            }
            throw std::runtime_error("invalid surface append accepted");
        };
        reject([&] { apply(allocation, add, publish, layout); });
        auto bad_copy = transfer;
        bad_copy.rdi += 8;
        reject([&] { apply(allocation, copy, bad_copy, layout); });
        reject([&] { apply({descriptor, base, 1, end + 4, table}, copy, transfer, layout); });
        engine->protect_data(table, 16384, 4);
        reject([&] { apply(allocation, copy, transfer, layout); });
        engine->protect_data(table, 16384, 6);
        if (apply(allocation, copy, transfer, layout) != transfer.rdi ||
            active.count != 1 || active.pending != 16 || saved.list.pending != 16)
            throw std::runtime_error("surface copy published count early");
        reject([&] { apply(allocation, copy, transfer, layout); });
        reject([&] { apply({descriptor, base, 2, end, table}, add, publish, layout); });
        reject([&] { apply(allocation, add, publish, layout + sizeof(words)); });
        auto foreign = add;
        foreign.callers->parent_resume = ++parent_resume;
        main.update_calls[1] = foreign;
        reject([&] { apply(allocation, foreign, publish, layout); });
        main.update_calls[1] = add;
        parent_resume = callers.parent_resume;
        auto wrong_list = publish;
        wrong_list.rdi += 4;
        reject([&] { apply(allocation, add, wrong_list, layout); });
        put(table + 8, uint32_t{0});
        reject([&] { apply(allocation, add, publish, layout); });
        put(table + 8, words);
        if (apply(allocation, add, publish, layout) || active.count != 17 || active.pending ||
            !saved.retained(*engine))
            throw std::runtime_error("surface count publication failed");
        reject([&] { apply(allocation, add, publish, layout); });
    }
}

inline void test_restored_sampler() {
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x400000, sp = 0x100008, dcb = 0x200000, owner = 0x300000;
    constexpr uint64_t input = bias + 0x2d74c5c;
    constexpr PostDrawContext previous{sp + 16, bias + 0x26299d, bias + 0x2d773e0, 0x27};
    constexpr PostDrawContext next{sp + 16, bias + 0x262a32, bias + 0x2d77350, 0x21};
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xa0, dcb}, {sp + 0xa8, input}, {sp + 0xb8, input},
        {sp + 0xc8, sp + 0xf8}, {sp + 0xd0, bias + 0x35fa}, {sp + 0xd8, sp + 0xf8},
        {sp + 0xe0, input}, {sp + 0xe8, dcb}, {sp + 0xf8, sp + 0x168},
        {sp + 0x100, bias + 0x2629ca}, {sp + 0x118, 11}, {sp + 0x120, 144ull << 32},
        {sp + 0x128, (11ull << 32) | 2544}, {sp + 0x148, owner}, {sp + 0x150, owner},
        {sp + 0x168, sp + 0x1e8}, {owner + 0xe30, previous.state}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    auto active = [&] { return restored_sampler(sp, bias, dcb, owner, previous, word); };
    if (!active() || restored_sampler(sp, bias, dcb, owner, next, word) ||
        outer_sampler(sp, bias, dcb, owner, previous, word))
        throw std::runtime_error("restored sampler caller confused");
    for (auto& item : saved) {
        ++item.second;
        if (active()) throw std::runtime_error("changed restored sampler accepted");
        --item.second;
    }
    saved[sp + 0xe8] = owner;
    saved[sp + 0x100] = bias + 0x262848;
    if (active()) throw std::runtime_error("early sampler frame reused");
    saved[sp + 0xe8] = dcb;
    saved[sp + 0x100] = bias + 0x2629ca;
    saved[sp + 0xa8] = saved[sp + 0xb8] = saved[sp + 0xe0] = input + 8;
    if (active()) throw std::runtime_error("substituted sampler input");
    auto unreadable = [](uint64_t) -> uint64_t { throw std::runtime_error("wrapped sampler read"); };
    if (restored_sampler(UINT64_MAX - 0x1e8, bias, dcb, owner, previous, unreadable) ||
        restored_sampler(sp, UINT64_MAX, dcb, owner, previous, unreadable) ||
        restored_sampler(sp, bias, 0, owner, previous, unreadable))
        throw std::runtime_error("unbounded restored sampler");
    saved[owner + 0xd70] = previous.state;
    if (next.selected(owner, word)) throw std::runtime_error("stale sampled state selected");
    saved[owner + 0xd70] = next.state;
    if (!next.selected(owner, word)) throw std::runtime_error("sampled state rejected");
}

inline void test_outer_sampler() {
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x400000, sp = 0x100008, dcb = 0x200000, owner = 0x300000;
    constexpr uint64_t input = bias + 0x2d74c5c, target = 0x500000;
    constexpr PostDrawContext state{sp + 16, bias + 0x262830, 0x600000, 0x24};
    std::map<uint64_t, uint64_t> saved{
        {sp + 0xa0, dcb}, {sp + 0xa8, input}, {sp + 0xb0, state.state}, {sp + 0xb8, input},
        {sp + 0xc8, sp + 0xf8}, {sp + 0xd0, bias + 0x35fa}, {sp + 0xd8, sp + 0xf8},
        {sp + 0xe0, input}, {sp + 0xe8, owner}, {sp + 0xf8, sp + 0x168},
        {sp + 0x100, bias + 0x262848}, {sp + 0x148, owner}, {sp + 0x150, owner},
        {sp + 0x168, sp + 0x1e8}, {owner + 0xdd0, state.state}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto sampled = [&] { return outer_sampler(sp, bias, dcb, owner, state, word); };
    if (!sampled() || outer_sampler(sp, UINT64_MAX, dcb, owner, state, word) ||
        outer_sampler(UINT64_MAX - 15, bias, dcb, owner, state, word))
        throw std::runtime_error("invalid outer sampler bounds");
    for (auto& entry : saved) {
        ++entry.second;
        if (sampled()) throw std::runtime_error("changed outer sampler accepted");
        --entry.second;
    }
    auto earlier = state;
    earlier.resume = bias + 0x2623c8;
    if (outer_sampler(sp, bias, dcb, owner, earlier, word))
        throw std::runtime_error("earlier state accepted as outer sampler");
    saved[sp + 0xa8] = saved[sp + 0xb8] = saved[sp + 0xe0] = target;
    if (sampled()) throw std::runtime_error("target substituted for sampler input");

    // The viewport then overwrites the same stack with the destination.
    saved[sp + 0xe8] = dcb;
    saved[sp + 0xf0] = saved[owner + 0x6c0] = target;
    saved[sp + 0x100] = bias + 0x26285d;
    auto viewport = [&] {
        return valid_surface_frame(sp, dcb, bias + 0x26285d, {}, word, owner, target, 0x6c0);
    };
    if (!viewport() || sampled()) throw std::runtime_error("outer viewport caller confused");
    for (auto key : {sp + 0xf0, sp + 0x100, sp + 0x148, sp + 0x150, sp + 0x168, owner + 0x6c0}) {
        ++saved[key];
        if (viewport()) throw std::runtime_error("changed outer viewport accepted");
        --saved[key];
    }
}

inline void test_dispatched_surface() {
    using namespace ps5;
    constexpr uint64_t dcb = 0x100000, base = 0x200000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t packet = base + 128, table = top - 4 * 4096 - 3 * 512;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint32_t, 5> dispatch{0xc0031500, 32, 1, 1, 0x61};
    put(packet, dispatch);
    put(dcb, std::array<uint64_t, 4>{base, top, packet + 20, table});
    // A list restart consumes the dispatch directly, without the
    // viewport append required by the other compute path.
    constexpr uint64_t end = packet + sizeof(dispatch);
    const runtime::DispatchRestart restart{packet, table, 32};
    auto resumes = [&](const runtime::DispatchRestart& candidate) {
        return candidate.matches(*engine, dcb, base, end);
    };
    if (!resumes(restart) || resumes({}) ||
        resumes({packet, table, 0}) || resumes({packet, table, 33}) ||
        resumes({packet, 0, 32}) || resumes({packet, table + 512, 32}) ||
        resumes({packet + 4, table, 32}) || resumes({packet - 4, table, 32}) ||
        restart.matches(*engine, dcb, base, end + 4) ||
        restart.intact(*engine, packet + 4, end) ||
        restart.intact(*engine, base, packet - 4))
        throw std::runtime_error("wrong dispatch restart boundary");
    for (auto changed : {end - 4, end + 4}) {
        put(dcb + 16, changed);
        if (resumes(restart)) throw std::runtime_error("moved dispatch cursor accepted");
    }
    put(dcb + 16, end);
    put(dcb + 24, table - 512);
    if (resumes(restart)) throw std::runtime_error("moved dispatch tail accepted");
    put(dcb + 24, table);
    if (!resumes(restart)) throw std::runtime_error("restored dispatch rejected");
    const runtime::DispatchRestart wrapped{UINT64_MAX - 15, table, 32};
    if (wrapped.intact(*engine, base, 4))
        throw std::runtime_error("wrapped dispatch range accepted");

    // After the tiled draws the UC/SH tables and descriptor tail are
    // distinct from the active CX list, which already has 55 pairs.
    runtime::SurfaceSyncCursor restored_cursor;
    runtime::SurfaceUpload restored{end, table, 55};
    restored.descriptor_tail = table - 11 * 512;
    put(dcb + 24, restored.descriptor_tail);
    if (!restored.matches(*engine, dcb, base, table, 55, false, restored_cursor) ||
        restored.matches(*engine, dcb, base, table, 71, true, restored_cursor) ||
        restored.commit(*engine, table, 70) || !restored.commit(*engine, table, 71))
        throw std::runtime_error("restored surface publication");
    auto current = [&] { return restored.matches(*engine, dcb, base, table, 71, true, restored_cursor); };
    if (!current()) throw std::runtime_error("restored surface not retained");
    put(dcb + 24, table);
    if (current()) throw std::runtime_error("rewound descriptor tail accepted");
    put(dcb + 24, restored.descriptor_tail);
    put(table + 70 * 8 + 4, 1u);
    if (current()) throw std::runtime_error("changed restored surface pair accepted");
    put(table + 70 * 8 + 4, 0u);
    if (!current()) throw std::runtime_error("restored pair snapshot rejected");
    runtime::SurfaceUpload sampled{end, table, 116};
    sampled.descriptor_tail = restored.descriptor_tail;
    auto retained = [&](const runtime::SurfaceUpload& surface, uint64_t count) {
        return surface.retained(*engine, table, sampled.descriptor_tail, count);
    };
    if (!retained(restored, 71) || !retained(restored, 116) || retained(restored, 70) ||
        retained(restored, 513) || retained(sampled, 132) ||
        restored.retained(*engine, table + 8, sampled.descriptor_tail, 116) ||
        restored.retained(*engine, table, sampled.descriptor_tail + 512, 116) ||
        restored.retained(*engine, table, 0, 116))
        throw std::runtime_error("changed surface prefix ownership");
    if (!sampled.matches(*engine, dcb, base, table, 116, false, restored_cursor) ||
        !sampled.commit(*engine, table, 132) || !retained(sampled, 132) ||
        !retained(restored, 132))
        throw std::runtime_error("post-sample target publication");
    // The two snapshots are disjoint. A change in one may not be masked
    // by the newer publication, even when the table count is unchanged.
    for (auto index : {55, 70, 116, 131}) {
        const auto address = table + index * 8 + 4;
        put(address, 0x12345678u);
        if (retained(restored, 132) != (index >= 116) ||
            retained(sampled, 132) != (index < 116))
            throw std::runtime_error("surface snapshot alias");
        put(address, 0u);
    }
    if (!retained(restored, 132) || !retained(sampled, 132))
        throw std::runtime_error("restored snapshots rejected");
    put(dcb + 24, table);
    runtime::DispatchedSurface saved{packet, table, 100, 32};
    runtime::SurfaceSyncCursor cursor;
    auto valid = [&](bool committed) {
        return saved.matches(*engine, dcb, base, table, committed ? 116 : 100, committed, cursor);
    };
    if (!valid(false) || valid(true) ||
        runtime::DispatchedSurface{}.matches(*engine, dcb, base, table, 100, false, cursor) ||
        saved.matches(*engine, dcb, base, table, 116, false, cursor) ||
        saved.matches(*engine, dcb, base, table + 8, 100, false, cursor))
        throw std::runtime_error("unrelated count increase accepted as compute surface");
    const auto pending = saved;
    constexpr auto last_value = table + 115 * 8 + 4;
    put(last_value, 0x12345678u);
    if (saved.upload.commit(*engine, table, 115) || saved.upload.commit(*engine, table + 8, 116) ||
        !saved.upload.commit(*engine, table, 116) || valid(false) || !valid(true))
        throw std::runtime_error("unexpected compute surface publication");
    put(last_value, 0x12345679u);
    if (valid(true) || saved.upload.commit(*engine, table, 116))
        throw std::runtime_error("changed committed surface pair accepted");
    put(last_value, 0x12345678u);
    for (auto& word : dispatch) {
        word ^= 1;
        put(packet, dispatch);
        if (resumes(restart))
            throw std::runtime_error("modified dispatch accepted at register restart");
        if (pending.matches(*engine, dcb, base, table, 100, false, cursor) || valid(true))
            throw std::runtime_error("modified dispatch accepted");
        word ^= 1;
        put(packet, dispatch);
    }
    put(dcb + 24, table + 4096);
    if (valid(true)) throw std::runtime_error("lost context page accepted");
    put(dcb + 24, table);
    put(dcb + 16, packet + 28);
    if (valid(true)) throw std::runtime_error("skipped event accepted");
    put(dcb + 16, packet + 20);
    auto emit = [&](uint64_t type) {
        if (!valid(true)) return false;
        cpu::Registers args{};
        args.rdi = dcb;
        args.rsi = type;
        runtime::agc_event_write(*engine, args);
        cursor.event_written();
        return true;
    };
    if (!emit(16) || !valid(true)) throw std::runtime_error("first compute sync rejected");
    put(dcb + 16, packet + 20);
    std::array<uint8_t, 8> bytes{};
    if (emit(46) || engine->memory().read(packet + 20, bytes) != cpu::CopyResult::ok ||
        std::bit_cast<std::array<uint32_t, 2>>(bytes) != std::array{0xc0004600u, 0x410u} ||
        engine->memory().read(dcb + 16, bytes) != cpu::CopyResult::ok ||
        std::bit_cast<uint64_t>(bytes) != packet + 20)
        throw std::runtime_error("rewind overwrote first compute sync event");
    put(dcb + 16, packet + 28);
    if (!emit(46) || !valid(true)) throw std::runtime_error("second compute sync rejected");
    cursor.scratch_copied();
    if (valid(true)) throw std::runtime_error("missing scratch advance accepted");
    put(dcb + 16, packet + 36 + sizeof(runtime::scratch_words));
    if (!valid(true)) throw std::runtime_error("scratch advance rejected");
    cursor.acquired(false);
    put(dcb + 16, packet + 20);
    saved = pending;
    saved.upload.prefix = 497;
    if (saved.matches(*engine, dcb, base, table, 497, false, cursor))
        throw std::runtime_error("surface exceeds remaining page");
    saved.upload.prefix = 496;
    if (!saved.upload.commit(*engine, table, 512) || !saved.matches(*engine, dcb, base, table, 512, true, cursor))
        throw std::runtime_error("last surface slot rejected");

    // A restarted list begins at pair 458. The downward allocation now
    // belongs to a descriptor slot, not the first pair of this table.
    constexpr auto list = table + 458 * 8, slot = table - 512;
    runtime::SurfaceUpload restarted{packet + 20, list, 0};
    restarted.descriptor_tail = slot;
    put(dcb + 24, slot);
    auto matches = [&](bool published) {
        return restarted.matches(*engine, dcb, base, list, published ? 16 : 0, published, cursor);
    };
    if (!matches(false) || matches(true) || restarted.commit(*engine, table, 16) ||
        restarted.commit(*engine, list, 15) || !restarted.commit(*engine, list, 16) ||
        !matches(true) || matches(false))
        throw std::runtime_error("wrong nested publication phase");
    auto original = restarted;
    restarted.descriptor_tail = 0;
    if (matches(true)) throw std::runtime_error("register list substituted for descriptor allocation");
    restarted = original;
    for (auto address : {list, list + 127, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        put(address, uint8_t(byte.front() ^ 4));
        if (matches(true)) throw std::runtime_error("stale nested target accepted");
        engine->write(address, byte);
    }
    cursor.event_written();
    if (matches(true)) throw std::runtime_error("rewound nested target accepted");
    put(dcb + 16, packet + 28);
    if (!matches(true)) throw std::runtime_error("nested target event rejected");
    cursor.event_written();
    cursor.scratch_copied();
    cursor.acquired(true);
    put(dcb + 16, packet + 36 + sizeof(runtime::scratch_words) + 32);
    if (!matches(true)) throw std::runtime_error("nested range acquire rejected");
    put(dcb + 24, list);
    if (matches(true)) throw std::runtime_error("nested target lost descriptor slot");
}

inline void test_agc_viewport() {
    test_restored_sampler();
    test_outer_sampler();
    test_dispatched_surface();
    test_outer_viewport();
    test_second_viewport();
    test_restored_viewport();
    test_surface_frame();
    test_surface_frame_matrix();
    test_surface_append();
    test_viewport_pairs<10>();
    test_viewport_pairs<16>();
}
