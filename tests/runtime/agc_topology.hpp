#pragma once
#include "runtime/agc_topology.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "prim_update.hpp"
#include "runtime/agc_pixel_frame.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "runtime/agc_uc_pair.hpp"
#include "runtime/agc_compute_guard.hpp"

inline void test_agc_topology() {
    using namespace ps5;
    constexpr uint64_t sp = 0x100008, state = 0x110000, bias = 0x800000, dcb = bias + 0x2d74368;
    auto engine = cpu::unicorn();
    engine->map(0x100000, 16384, 6);
    engine->map(state, 16384, 6);
    engine->map(dcb & ~uint64_t{16383}, 16384, 6);
    auto store = [&](uint64_t address, auto word) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(word)>>(word));
    };
    auto valid = [&] { return runtime::valid_topology(*engine, sp, dcb, bias); };
    store(sp + 0x1a8, sp + 0x1d8);
    store(sp + 0x1b0, bias + 0x1c839);
    store(sp + 0x1c8, dcb);
    store(sp + 0x1d4, 0u);
    store(sp + 0x1d8, sp + 0x208);
    store(sp + 0x1e0, bias + 0x26165a);
    store(sp + 0x1f4, 0x26u);
    store(sp + 0x1f8, state);
    store(sp + 0x208, sp + 0x278);
    store(sp + 0x210, bias + 0x2621e1);
    store(sp + 0x258, state);
    store(state + 0xe08, 0u);
    store(dcb + 0x41c, 4u);
    store(sp + 0x288, state);
    if (!valid()) throw std::runtime_error("valid topology rejected");
    store(sp + 0x210, bias + 0x2622b2);
    if (valid()) throw std::runtime_error("second topology accepted with optional draw input");
    store(sp + 0x288, uint64_t{0});
    if (!valid()) throw std::runtime_error("second topology rejected");
    store(sp + 0x210, bias + 0x262224);
    if (valid()) throw std::runtime_error("unexpected topology caller accepted");
    store(sp + 0x210, bias + 0x2622b2);
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1c8, sp + 0x1d4, sp + 0x1d8,
                         sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208, sp + 0x210,
                         sp + 0x258, state + 0xe08, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (valid()) throw std::runtime_error("changed topology caller or state accepted");
        engine->write(address, byte);
    }
    for (uint64_t bad : {state + 16384, UINT64_MAX - 0xe07}) {
        store(sp + 0x1f8, bad);
        store(sp + 0x258, bad);
        if (valid()) throw std::runtime_error("invalid selector address accepted");
    }

    // The post-draw selector shares the outer frame size with the first
    // two passes, but has its own owner, state slot and return.
    constexpr runtime::PostDrawContext post{sp + 0x120, bias + 0x262334, state + 4096};
    store(sp + 0x1c0, post.state);
    store(sp + 0x1f4, 0x20u);
    store(sp + 0x1f8, state);
    store(sp + 0x210, post.resume);
    store(sp + 0x258, state);
    store(sp + 0x278, sp + 0x2f8);
    store(state + 0xd48, 0u);
    store(state + 0xd50, post.state);
    auto after = [&] { return runtime::valid_topology(*engine, sp, dcb, bias, nullptr, nullptr, &post, state); };
    if (!after() || valid()) throw std::runtime_error("post-draw topology rejected");
    // Ordinary state and topology helpers reuse one context's temporary
    // frame. This does not establish a successor for any stream operation.
    {
        constexpr uint64_t base = 0x1000000, bytes = 4 * 1024 * 1024;
        constexpr uint64_t end = base + 512, tail = base + bytes - 16384;
        constexpr uint64_t packet = base + 128, table = base + 256, source = base + 64;
        constexpr uint64_t caller = bias + 0x100;
        engine->map(base, bytes, 6);
        engine->protect_data(base, bytes, 6);
        store(dcb, std::array<uint64_t, 4>{base, base + bytes, end, tail});
        store(base + 32, std::array<uint32_t, 2>{0x242, 0});
        store(post.state + 16, 4u);
        store(source, std::array<uint32_t, 2>{0x242, 4});
        store(table, std::array<uint32_t, 2>{0x242, 4});
        store(packet, runtime::indirect::Packet{runtime::indirect::uc, uint32_t(table), 0, 0x80000000u, 1});
        runtime::PublishedList saved{runtime::indirect::uc};
        runtime::RegisterList list{packet, table, 1, 0, 4};
        if (!saved.extend(*engine, list)) throw std::runtime_error("missing durable UC fixture");
        auto word = [&](uint64_t at) {
            std::array<uint8_t, 8> data{};
            engine->read(at, data);
            return std::bit_cast<uint64_t>(data);
        };
        auto context = [&] { return post.matches(post.sp, caller, state, dcb, word); };
        auto durable = [&] {
            return post.selected(state, word) && saved.retained(*engine) &&
                   runtime::valid_command_buffer(*engine, dcb, base, end, false, tail) &&
                   runtime::valid_uc_pair(*engine, base + 32, post.state + 16, source, table, true) &&
                   runtime::valid_uc_pair(*engine, base + 32, dcb + 0x41c, source, table, true);
        };
        std::array<uint8_t, 16384> topology_frame{};
        engine->read(0x100000, topology_frame);
        store(post.sp + 0x68, post.sp + 0xb8);
        store(post.sp + 0x90, dcb);
        store(post.sp + 0xa0, post.state);
        store(post.sp + 0xb8, post.sp + 0xe8);
        store(post.sp + 0xc0, caller);
        store(post.sp + 0xd4, post.selector);
        store(post.sp + 0xd8, state);
        store(post.sp + 0xe8, post.sp + 0x158);
        store(post.sp + 0xf0, post.resume);
        store(post.sp + 0x138, state);
        store(post.sp + 0x158, post.sp + 0x1d8);
        if (!context() || after() || !durable())
            throw std::runtime_error("ordinary state phase lost durable graphics state");
        engine->write(0x100000, topology_frame);
        if (context() || !after() || !durable())
            throw std::runtime_error("topology frame reuse lost durable graphics state");
        // A topology parent and identical UC words do not establish the
        // initiating operation. Compare the two ordinary producer contracts
        // at one synthetic depth without registering either in the session.
        using namespace runtime;
        auto copy_site = [&](live_profile::PrimitiveCaller role) {
            std::vector<PlatformCall> group, updates;
            live_profile::append_prim_update(group, bias, sp, role);
            live_profile::append_uc_update(updates, bias, sp, group.front().callers->parent_resume);
            return updates.front();
        };
        const auto topology = copy_site(live_profile::PrimitiveCaller::topology);
        const auto nested = copy_site(live_profile::PrimitiveCaller::state);
        const auto& frame = *topology.callers;
        store(frame.rbp, frame.parent);
        store(frame.rbp + 8, frame.resume);
        store(topology.source, UcPair{0x242, 4});
        cpu::Registers request{.rsp = sp, .rdi = table + list.count * sizeof(UcPair),
                               .rsi = topology.source, .rdx = sizeof(UcPair), .rbp = frame.rbp};
        MainCall main{};
        main.stream_restore.context = post;
        main.nested_surface.storage = state;
        auto snapshot = [&] {
            std::array<uint8_t, 4 * 16384> pages{};
            std::span<uint8_t> bytes = pages;
            for (auto start : {uint64_t{0x100000}, state, dcb & ~uint64_t{16383}, base}) {
                engine->read(start, bytes.first(16384));
                bytes = bytes.subspan(16384);
            }
            return pages;
        };
        auto observe = [&] {
            const auto before = snapshot();
            RestoreChecks checks{.stream_restore = true};
            compare_uc_operation(checks, *engine, main, nested, request, dcb, word);
            if (snapshot() != before) throw std::runtime_error("UC observation changed guest data");
            return checks;
        };
        auto check_operation = [&](bool same_source, bool same_state) {
            // Every case preserves both pair calculations, the published
            // list, the selected state and the topology-only parent match.
            if (!durable() || context() || !frame.matches(request, word) ||
                nested.callers->matches(request, word) ||
                !valid_uc_pair(*engine, base + 32, post.state + 16, request.rsi, request.rdi, false) ||
                !valid_uc_pair(*engine, base + 32, dcb + 0x41c, request.rsi, request.rdi, false))
                throw std::runtime_error("ordinary UC comparison lost shared evidence");
            const auto checks = observe();
            if (checks.source != same_source || checks.topology != same_state || checks.target ||
                after() != same_state || !saved.retained(*engine))
                throw std::runtime_error("wrong initiating topology operation");
        };
        check_operation(true, true);
        request.rsi = source; // identical pair at an unrelated source
        check_operation(false, true);
        request.rsi = topology.source;
        for (auto address : {sp + 0x1c0, sp + 0x1c8, sp + 0x1d4, sp + 0x1f4, state + 0xd48}) {
            std::array<uint8_t, 1> byte{};
            engine->read(address, byte);
            store(address, uint8_t(byte.front() ^ 1));
            check_operation(true, false);
            engine->write(address, byte);
            check_operation(true, true);
        }
        store(dcb + 0x41c, 2u);
        if (observe().topology != false || after()) throw std::runtime_error("changed topology mode retained");
        store(dcb + 0x41c, 4u);
        request.rsi = 0;
        const auto no_source = observe();
        if (no_source.source || no_source.topology != true)
            throw std::runtime_error("missing source hid readable topology");
        request.rsi = topology.source;
        request.rsp = end + bytes; // outside the generated mappings
        const auto unreadable = observe();
        if (unreadable.source != true || unreadable.topology)
            throw std::runtime_error("unavailable topology classified");
        request.rsp = sp;
        // Full validation must still reject a changed outer owner even
        // when every measured graphics condition holds.
        store(sp + 0x258, uint64_t{});
        if (after() || observe().topology != true)
            throw std::runtime_error("topology data substituted for full validation");
        engine->write(0x100000, topology_frame);
        // The state helper saves the DCB where topology saves its return.
        // Restoring that old local breaks topology, without changing graphics.
        store(post.sp + 0x90, dcb);
        if (after() || !durable()) throw std::runtime_error("old state local accepted by topology");
        engine->write(0x100000, topology_frame);
        for (auto at : {state + 0xd50, dcb + 16, dcb + 0x41c, packet + 16, table, post.state + 16}) {
            const auto prior = word(at);
            store(at, prior ^ 1);
            if (durable()) throw std::runtime_error("changed durable graphics state accepted");
            store(at, prior);
        }
        if (!after() || !durable()) throw std::runtime_error("durable negative control not restored");
    }
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1c0, sp + 0x1c8, sp + 0x1d4,
                         sp + 0x1d8, sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208,
                         sp + 0x210, sp + 0x258, sp + 0x278, state + 0xd48, state + 0xd50, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (after()) throw std::runtime_error("changed post-draw topology accepted");
        engine->write(address, byte);
    }

    for (auto field : {&runtime::PostDrawContext::sp, &runtime::PostDrawContext::resume,
                       &runtime::PostDrawContext::state}) {
        auto bad = post;
        ++(bad.*field);
        if (runtime::valid_topology(*engine, sp, dcb, bias, nullptr, nullptr, &bad, state))
            throw std::runtime_error("changed post-draw profile accepted");
    }
    if (runtime::valid_topology(*engine, sp, dcb, bias, nullptr, nullptr, &post, 0) ||
        runtime::valid_topology(*engine, sp, dcb, bias, nullptr, nullptr, &post, UINT64_MAX - 0xd50))
        throw std::runtime_error("missing or wrapped post-draw owner accepted");

    // The frame depth is identical after the streamed draw. The caller,
    // selected state and selector storage must change together.
    constexpr runtime::PostDrawContext second{sp + 0x120, bias + 0x262381, state + 8192, 0x28};
    auto selected = [&](const auto& profile) {
        return runtime::valid_topology(*engine, sp, dcb, bias, nullptr, nullptr, &profile, state);
    };
    if (selected(second)) throw std::runtime_error("first topology reused by second caller");
    store(sp + 0x1b0, bias + 0x1c826);
    store(sp + 0x1c0, second.state | (1ull << 32));
    store(sp + 0x1f4, second.selector);
    store(sp + 0x210, second.resume);
    store(state + 0xe48, 1u);
    store(sp + 0x1d4, 1u);
    store(dcb + 0x41c, 2u);
    store(state + 0xe50, second.state);
    if (!selected(second) || after() || valid())
        throw std::runtime_error("wrong streamed topology owner");
    for (auto address : {sp + 0x1c0, sp + 0x1c4, sp + 0x1f4, sp + 0x210, state + 0xe48, state + 0xe50}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(second)) throw std::runtime_error("changed streamed topology accepted");
        engine->write(address, byte);
    }
    // The next surface update returns to the same line-list state
    // through a different call site on the same stack.
    auto later = second;
    later.resume = bias + 0x26245d;
    if (selected(later)) throw std::runtime_error("early line-list return accepted");
    store(sp + 0x210, later.resume);
    if (!selected(later) || selected(second))
        throw std::runtime_error("later line-list caller rejected");
    for (auto key : {sp + 0x1b0, sp + 0x1c0, sp + 0x1c4, sp + 0x1d4,
                     sp + 0x1f4, sp + 0x210, state + 0xe48, state + 0xe50, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(key, byte);
        store(key, uint8_t(byte[0] ^ 1));
        if (selected(later)) throw std::runtime_error("changed later line-list frame accepted");
        engine->write(key, byte);
    }
    for (auto resume : {0x262428, 0x26243d, 0x26245c, 0x26245e}) {
        auto other = later;
        other.resume = bias + resume;
        store(sp + 0x210, other.resume);
        if (selected(other)) throw std::runtime_error("crossed later line-list return");
    }
    store(sp + 0x210, second.resume);
    auto repeated = later;
    repeated.resume = bias + 0x2624c6;
    store(sp + 0x210, repeated.resume);
    if (!selected(repeated) || selected(later) || selected(second))
        throw std::runtime_error("line-list return after restore rejected");
    for (auto wrong : {0x26247d, 0x2624c5, 0x2624c7}) {
        auto invalid = repeated;
        invalid.resume = bias + wrong;
        store(sp + 0x210, invalid.resume);
        if (selected(invalid)) throw std::runtime_error("wrong line-list continuation");
    }
    store(sp + 0x210, second.resume);
    auto compute_lines = repeated;
    compute_lines.resume = bias + 0x2625d3;
    store(sp + 0x210, compute_lines.resume);
    if (!selected(compute_lines) || selected(second) || selected(later) || selected(repeated))
        throw std::runtime_error("line state after compute rejected");
    for (auto wrong : {0x262501, 0x2625c1, 0x2625d2, 0x2625d4}) {
        auto invalid = compute_lines;
        invalid.resume = bias + wrong;
        store(sp + 0x210, invalid.resume);
        if (selected(invalid)) throw std::runtime_error("crossed compute line return");
    }
    store(sp + 0x210, second.resume);
    auto mixed = second;
    mixed.resume = post.resume;
    store(sp + 0x210, mixed.resume);
    if (selected(mixed)) throw std::runtime_error("crossed topology returns accepted");
    store(sp + 0x210, second.resume);
    auto unknown = second;
    unknown.selector = 0x29;
    store(sp + 0x1f4, unknown.selector);
    store(state + 0xe70, second.state);
    if (selected(unknown)) throw std::runtime_error("unsupported selector accepted");

    store(sp + 0x1d4, 0u);
    store(dcb + 0x41c, 4u);

    store(sp + 0x1b0, bias + 0x1c839);
    // No intervening draw: the restore selects the first state again
    // through a distinct return site on the same stack.
    auto restore = post;
    restore.resume = bias + 0x2623a1;
    store(sp + 0x1c0, restore.state);
    store(sp + 0x1f4, restore.selector);
    store(sp + 0x210, restore.resume);
    if (!selected(restore) || selected(second) || after())
        throw std::runtime_error("restored triangle state rejected");
    for (auto key : {sp + 0x1b0, sp + 0x1c0, sp + 0x1d4, sp + 0x1f4,
                     sp + 0x210, state + 0xd48, state + 0xd50, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(key, byte);
        store(key, uint8_t(byte[0] ^ 1));
        if (selected(restore)) throw std::runtime_error("changed triangle restore accepted");
        engine->write(key, byte);
    }

    // The next synchronized state uses the same triangle mode but its
    // own state and selector slot. A matching mode is insufficient.
    constexpr runtime::PostDrawContext following{sp + 0x120, bias + 0x2623c8, state + 12288, 0x24};
    store(sp + 0x1c0, following.state);
    store(sp + 0x1f4, following.selector);
    store(sp + 0x210, following.resume);
    store(state + 0xdc8, 0u);
    store(state + 0xdd0, following.state);
    if (!selected(following) || selected(restore) || selected(second) || after())
        throw std::runtime_error("following topology rejected");
    for (auto address : {sp + 0x1b0, sp + 0x1c0, sp + 0x1f4, sp + 0x210, state + 0xdc8,
                         state + 0xdd0, sp + 0x258, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(following)) throw std::runtime_error("changed following topology accepted");
        engine->write(address, byte);
    }
    // After the sixth draw the same state is reached through another caller.
    auto outer = following;
    outer.resume = bias + 0x262830;
    if (selected(outer)) throw std::runtime_error("early outer topology accepted");
    store(sp + 0x210, outer.resume);
    if (!selected(outer) || selected(following))
        throw std::runtime_error("outer topology return confused with earlier pass");
    store(state + 0xdd0, restore.state);
    if (selected(outer)) throw std::runtime_error("stale outer topology accepted");
    store(state + 0xdd0, outer.state);
    store(sp + 0x1f4, restore.selector);
    if (selected(outer)) throw std::runtime_error("wrong outer selector accepted");
    store(sp + 0x1f4, outer.selector);
    auto crossed = following;
    crossed.resume = restore.resume;
    store(sp + 0x210, crossed.resume);
    if (selected(crossed)) throw std::runtime_error("wrong following topology profile accepted");

    constexpr runtime::PostDrawContext tiled{sp + 0x120, bias + 0x26299d, state + 0x830, 0x27};
    store(sp + 0x1c0, tiled.state);
    store(sp + 0x1f4, tiled.selector);
    store(sp + 0x210, tiled.resume);
    store(state + 0xe28, 0u);
    store(state + 0xe30, tiled.state);
    store(sp + 0x228, 0x42b400000000000bull);
    store(sp + 0x230, 144ull << 32);
    store(sp + 0x238, (11ull << 32) | 2544);
    if (!selected(tiled) || selected(outer) || selected(following))
        throw std::runtime_error("post-loop triangle topology rejected");
    for (auto address : {sp + 0x1b0, sp + 0x1c0, sp + 0x1f4, sp + 0x210, sp + 0x228,
                         sp + 0x230, sp + 0x234, sp + 0x238, sp + 0x23c, sp + 0x258,
                         state + 0xe28, state + 0xe30, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(tiled)) throw std::runtime_error("changed post-loop triangle owner");
        engine->write(address, byte);
    }
    auto early = tiled;
    early.resume = outer.resume;
    store(sp + 0x210, early.resume);
    if (selected(early)) throw std::runtime_error("early triangle return at loop exit");

    constexpr runtime::PostDrawContext sampled_state{sp + 0x120, bias + 0x262a32, state + 0x848, 0x21};
    store(sp + 0x1c0, sampled_state.state);
    store(sp + 0x1f0, uint32_t(bias + 0x2d74c5c));
    store(sp + 0x1f4, sampled_state.selector);
    store(sp + 0x210, sampled_state.resume);
    store(state + 0xd68, 0u);
    store(state + 0xd70, sampled_state.state);
    if (!selected(sampled_state) || selected(tiled)) throw std::runtime_error("post-sampler topology");
    for (auto address : {sp + 0x1f0, sp + 0x1f4, sp + 0x210, sp + 0x238, state + 0xd70}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(sampled_state)) throw std::runtime_error("changed sampler caller accepted");
        engine->write(address, byte);
    }

    auto restored_input = sampled_state;
    restored_input.resume = bias + 0x262c64;
    if (selected(restored_input)) throw std::runtime_error("stale input restore return");
    store(sp + 0x210, restored_input.resume);
    if (!selected(restored_input) || selected(sampled_state))
        throw std::runtime_error("wrong input restore topology");
    for (auto at : {sp + 0x1f0, sp + 0x1f4, sp + 0x210, sp + 0x238, state + 0xd70}) {
        std::array<uint8_t, 1> saved{};
        engine->read(at, saved);
        store(at, uint8_t(saved[0] ^ 1));
        if (selected(restored_input)) throw std::runtime_error("changed input restore topology");
        engine->write(at, saved);
    }

    constexpr runtime::PostDrawContext stream_input{sp + 0x120, bias + 0x262c84, bias + 0x2d77248, 0x16};
    store(sp + 0x1c0, stream_input.state);
    store(sp + 0x1f4, stream_input.selector);
    store(sp + 0x210, stream_input.resume);
    store(state + 0xc08, 0u);
    store(state + 0xc10, stream_input.state);
    if (!selected(stream_input) || selected(restored_input)) throw std::runtime_error("wrong streamed topology");
    for (auto at : {sp + 0x1c0, sp + 0x1f4, sp + 0x210, sp + 0x238, state + 0xc08, state + 0xc10}) {
        std::array<uint8_t, 1> saved{};
        engine->read(at, saved);
        store(at, uint8_t(saved[0] ^ 1));
        if (selected(stream_input)) throw std::runtime_error("changed streamed topology accepted");
        engine->write(at, saved);
    }

    // Three consecutive triangle states share the same list after the
    // third draw. The third selection restores the original state.
    constexpr std::array chain{
        runtime::PostDrawContext{sp + 0x120, bias + 0x2623e8, state + 0x800, 0x22},
        runtime::PostDrawContext{sp + 0x120, bias + 0x262408, state + 0x818, 0x23},
        runtime::PostDrawContext{sp + 0x120, bias + 0x262428, post.state, 0x20}};
    for (const auto& profile : chain) {
        const uint64_t slot = state + 0x948 + profile.selector * 32;
        store(sp + 0x1c0, profile.state);
        store(sp + 0x1f4, profile.selector);
        store(sp + 0x210, profile.resume);
        store(slot, 0u);
        store(slot + 8, profile.state);
        if (!selected(profile) || selected(restore) || after())
            throw std::runtime_error("third draw topology rejected");
        for (const auto& wrong : chain) {
            if (wrong.resume == profile.resume) continue;
            auto altered = profile;
            altered.resume = wrong.resume;
            store(sp + 0x210, wrong.resume);
            if (selected(altered)) throw std::runtime_error("wrong third draw return accepted");
        }
        store(sp + 0x210, profile.resume);
        store(slot + 8, profile.state + 8);
        if (selected(profile)) throw std::runtime_error("changed third draw state accepted");
        store(slot + 8, profile.state);
    }

    // Both restores use the original triangle state. Each frame
    // still has to match its own specific return.
    auto final_restore = restore;
    final_restore.resume = bias + 0x26247d;
    if (selected(final_restore)) throw std::runtime_error("restore reused a previous return");
    store(sp + 0x210, final_restore.resume);
    if (!selected(final_restore) || selected(later) || selected(restore) ||
        selected(chain.back()) || after())
        throw std::runtime_error("triangle restore after relocation rejected");
    for (auto address : {sp + 0x1b0, sp + 0x1c0, sp + 0x1c8, sp + 0x1d4,
                         sp + 0x1f4, sp + 0x1f8, sp + 0x210, sp + 0x258,
                         state + 0xd48, state + 0xd50, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(final_restore)) throw std::runtime_error("changed final restore accepted");
        engine->write(address, byte);
    }
    for (auto resume : {0x26245d, 0x26247c, 0x26247e}) {
        auto other = final_restore;
        other.resume = bias + resume;
        store(sp + 0x210, other.resume);
        if (selected(other)) throw std::runtime_error("wrong final restore caller");
    }
    store(sp + 0x210, final_restore.resume);
    auto sampler = final_restore;
    sampler.resume = bias + 0x262501;
    store(sp + 0x210, sampler.resume);
    if (!selected(sampler) || selected(final_restore) || selected(restore))
        throw std::runtime_error("post-sampler triangle state rejected");
    store(sp + 0x1c0, second.state);
    if (selected(sampler)) throw std::runtime_error("post-sampler line state accepted");
    store(sp + 0x1c0, sampler.state);
    store(sp + 0x1f4, second.selector);
    if (selected(sampler)) throw std::runtime_error("post-sampler selector changed");
    store(sp + 0x1f4, sampler.selector);
    auto compute_restore = sampler;
    compute_restore.resume = bias + 0x2625f3;
    store(sp + 0x210, compute_restore.resume);
    if (!selected(compute_restore) || selected(sampler) || selected(compute_lines))
        throw std::runtime_error("compute triangle restore rejected");
    for (auto wrong : {0x2625c1, 0x2625d3, 0x2625f2, 0x2625f4}) {
        auto invalid = compute_restore;
        invalid.resume = bias + wrong;
        store(sp + 0x210, invalid.resume);
        if (selected(invalid)) throw std::runtime_error("incorrect compute triangle return");
    }
    store(sp + 0x210, compute_restore.resume);
    auto duplicate = compute_restore;
    duplicate.resume = bias + 0x262613;
    if (selected(duplicate)) throw std::runtime_error("repeated topology started too early");
    store(sp + 0x210, duplicate.resume);
    if (!selected(duplicate) || selected(compute_restore))
        throw std::runtime_error("repeated triangle caller rejected");
    for (auto address : {sp + 0x1b0, sp + 0x1c0, sp + 0x1f4, sp + 0x210,
                         state + 0xd48, state + 0xd50, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (selected(duplicate)) throw std::runtime_error("repeated topology mutated");
        engine->write(address, byte);
    }
    auto pixel = duplicate;
    pixel.selector = 0x31;
    pixel.resume = bias + 0x262633;
    pixel.state += 0x198;
    store(sp + 0x210, pixel.resume);
    store(sp + 0x1f4, pixel.selector);
    store(sp + 0x1c0, pixel.state);
    store(state + 0xf68, 0u);
    store(state + 0xf70, pixel.state);
    if (!selected(pixel) || selected(duplicate)) throw std::runtime_error("pixel topology rejected");
    store(state + 0xf70, duplicate.state);
    if (selected(pixel)) throw std::runtime_error("stale pixel selection");
    store(state + 0xf70, pixel.state);
    pixel.resume = duplicate.resume;
    store(sp + 0x210, pixel.resume);
    if (selected(pixel)) throw std::runtime_error("reused triangle return");

    auto restore_pixel = duplicate;
    restore_pixel.resume = bias + 0x2626c1;
    store(sp + 0x210, restore_pixel.resume);
    store(sp + 0x1f4, restore_pixel.selector);
    store(sp + 0x1c0, restore_pixel.state);
    if (!selected(restore_pixel) || selected(duplicate)) throw std::runtime_error("pixel restore rejected");
    auto next_pixel = pixel;
    next_pixel.resume = bias + 0x2626e1;
    next_pixel.selector = 0x32;
    next_pixel.state += 24;
    store(sp + 0x210, next_pixel.resume);
    store(sp + 0x1f4, next_pixel.selector);
    store(sp + 0x1c0, next_pixel.state);
    store(state + 0xf88, 0u);
    store(state + 0xf90, next_pixel.state);
    if (!selected(next_pixel) || selected(restore_pixel)) throw std::runtime_error("next pixel topology rejected");
    store(state + 0xf90, pixel.state);
    if (selected(next_pixel)) throw std::runtime_error("stale next pixel topology");

    // The nested selector returns to the shorter target-setting frame.
    constexpr runtime::NestedSurface surface{sp + 0x110, bias + 0x261d85, bias + 0x262322,
                                              0x200000, state};
    constexpr runtime::NestedContext nested{sp + 0x120, bias + 0x261d95, 0x300000};
    store(sp + 0x1f4, 0x25u);
    store(sp + 0x1f8, state);
    store(sp + 0x208, sp + 0x238);
    store(sp + 0x210, nested.resume);
    store(sp + 0x220, surface.target);
    store(sp + 0x228, state);
    store(sp + 0x238, sp + 0x2a8);
    store(sp + 0x240, surface.parent_resume);
    store(state + 0xde8, 0u);
    store(state + 0xdf0, nested.state);
    auto inner = [&] { return runtime::valid_topology(*engine, sp, dcb, bias, &nested, &surface); };
    if (!inner() || valid()) throw std::runtime_error("nested topology frame rejected");
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1c8, sp + 0x1d4, sp + 0x1d8,
                         sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208, sp + 0x210, sp + 0x220,
                         sp + 0x228, sp + 0x238, sp + 0x240, state + 0xde8, state + 0xdf0, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (inner()) throw std::runtime_error("changed nested topology accepted");
        engine->write(address, byte);
    }

    // The new nested state uses the same wrapper but another selector,
    // target and continuation. Keep both profiles mutually exclusive.
    auto nested_pass = surface;
    nested_pass.parent_resume = bias + 0x262786;
    nested_pass.target += 0x228;
    auto nested_state = nested;
    nested_state.selector = 0x17;
    nested_state.state += 0x100;
    auto nested_valid = [&] {
        return runtime::valid_topology(*engine, sp, dcb, bias, &nested_state, &nested_pass);
    };
    if (nested_valid()) throw std::runtime_error("earlier nested target reused");
    store(sp + 0x1f4, nested_state.selector);
    store(sp + 0x220, nested_pass.target);
    store(sp + 0x240, nested_pass.parent_resume);
    store(state + 0xc28, 0u);
    store(state + 0xc30, nested_state.state);
    if (!nested_valid() || inner()) throw std::runtime_error("wrong nested topology selector");
    for (auto address : {sp + 0x1f4, sp + 0x220, sp + 0x240, state + 0xc28, state + 0xc30}) {
        std::array<uint8_t, 1> before{};
        engine->read(address, before);
        store(address, uint8_t(before[0] ^ 1));
        if (nested_valid()) throw std::runtime_error("nested topology substitution");
        engine->write(address, before);
    }
    nested_state.selector = 0x19;
    if (nested_valid()) throw std::runtime_error("unknown nested selector");
    store(sp + 0x1f4, nested.selector);
    store(sp + 0x220, surface.target);
    store(sp + 0x240, surface.parent_resume);
    if (!inner()) throw std::runtime_error("earlier nested topology not restored");

    // After the clear the same helper returns through a different caller.
    // Both live slots must still identify this state and its render target.
    auto cleared = surface;
    cleared.parent_resume = bias + 0x262ac2;
    cleared.target = bias + 0x2d76134;
    auto clear_state = nested;
    clear_state.selector = 0x1d;
    clear_state.state = bias + 0x2d772f0;
    auto clear_topology = [&] {
        return runtime::valid_topology(*engine, sp, dcb, bias, &clear_state, &cleared);
    };
    store(state + 0x6d8, cleared.target);
    store(state + 0xce8, 0u);
    store(state + 0xcf0, clear_state.state);
    if (clear_topology()) throw std::runtime_error("post-clear topology reused initial frame");
    store(sp + 0x1c0, clear_state.state);
    store(sp + 0x1f4, clear_state.selector);
    store(sp + 0x21c, clear_state.selector);
    store(sp + 0x288, state);
    store(sp + 0x290, state);
    store(sp + 0x2a8, sp + 0x328);
    store(sp + 0x2b0, bias + 0x263b32);
    store(sp + 0x220, cleared.target);
    store(sp + 0x240, cleared.parent_resume);
    if (!clear_topology() || inner()) throw std::runtime_error("post-clear topology rejected");
    auto reject_change = [&](auto check, std::initializer_list<uint64_t> addresses) {
        for (auto address : addresses) {
            std::array<uint8_t, 1> before{};
            engine->read(address, before);
            store(address, uint8_t(before[0] ^ 1));
            if (check()) throw std::runtime_error("changed post-clear caller or selection accepted");
            engine->write(address, before);
        }
        if (!check()) throw std::runtime_error("restored post-clear frame rejected");
    };
    reject_change(clear_topology, {sp + 0x1a8, sp + 0x1b0, sp + 0x1c8, sp + 0x1d4,
        sp + 0x1d8, sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208, sp + 0x210,
        sp + 0x220, sp + 0x228, sp + 0x238, sp + 0x240, state + 0x6d8, state + 0xce8,
        sp + 0x1c0, sp + 0x21c, sp + 0x288, sp + 0x290, sp + 0x2a8, sp + 0x2b0,
        state + 0xcf0, dcb + 0x41c});
    clear_state.state = nested.state;
    store(sp + 0x1c0, nested.state);
    store(state + 0xcf0, nested.state);
    if (clear_topology()) throw std::runtime_error("substituted post-clear state accepted");
    clear_state.state = bias + 0x2d772f0;
    store(sp + 0x1c0, clear_state.state);
    store(state + 0xcf0, clear_state.state);
    clear_state.resume += 8;
    store(sp + 0x210, clear_state.resume);
    if (clear_topology()) throw std::runtime_error("unrelated nested return accepted");
    clear_state.resume -= 8;
    store(sp + 0x210, clear_state.resume);

    // Matching stack and profile substitutions must not turn the previous
    // surface into the post-clear target or redirect the update return.
    cleared.target = surface.target;
    store(state + 0x6d8, cleared.target);
    store(sp + 0x220, cleared.target);
    if (clear_topology()) throw std::runtime_error("unrelated post-clear target accepted");
    cleared.target = bias + 0x2d76134;
    store(state + 0x6d8, cleared.target);
    store(sp + 0x220, cleared.target);
    cleared.parent_resume = nested_pass.parent_resume;
    store(sp + 0x240, cleared.parent_resume);
    if (clear_topology()) throw std::runtime_error("earlier target continuation accepted");
    cleared.parent_resume = bias + 0x262ac2;
    store(sp + 0x240, cleared.parent_resume);
    for (auto field : {&runtime::NestedSurface::resume, &runtime::NestedSurface::storage,
                       &runtime::NestedSurface::sp}) {
        ++(cleared.*field);
        if (clear_topology()) throw std::runtime_error("unrelated post-clear surface accepted");
        --(cleared.*field);
    }
    if (!clear_topology()) throw std::runtime_error("post-clear topology not restored");

    // Selector 0x1f keeps the preceding target. The saved return, live
    // selector slot and two selector indices must all advance together.
    auto next_surface = cleared;
    next_surface.parent_resume = bias + 0x262b4e;
    auto next_state = clear_state;
    next_state.selector = 0x1f;
    next_state.state = bias + 0x2d77320;
    auto next_topology = [&] {
        return runtime::valid_topology(*engine, sp, dcb, bias, &next_state, &next_surface);
    };
    store(state + 0xd28, 0u);
    store(state + 0xd30, next_state.state);
    if (next_topology()) throw std::runtime_error("static draw reused the preceding frame");
    store(sp + 0x1c0, next_state.state);
    store(sp + 0x1f4, next_state.selector);
    store(sp + 0x21c, next_state.selector);
    if (next_topology() || clear_topology()) throw std::runtime_error("mixed static return");
    store(sp + 0x240, next_surface.parent_resume);
    if (!next_topology() || clear_topology()) throw std::runtime_error("static topology rejected");
    reject_change(next_topology, {sp + 0x1a8, sp + 0x1b0, sp + 0x1c0, sp + 0x1c8,
        sp + 0x1d4, sp + 0x1d8, sp + 0x1e0, sp + 0x1f4, sp + 0x1f8, sp + 0x208,
        sp + 0x210, sp + 0x21c, sp + 0x220, sp + 0x228, sp + 0x238, sp + 0x240,
        sp + 0x288, sp + 0x290, sp + 0x2a8, sp + 0x2b0, state + 0x6d8,
        state + 0xd28, state + 0xd30, dcb + 0x41c});
    next_surface.parent_resume = cleared.parent_resume;
    store(sp + 0x240, next_surface.parent_resume);
    if (next_topology()) throw std::runtime_error("earlier static caller accepted");
    next_surface.parent_resume = bias + 0x262b4e;
    store(sp + 0x240, next_surface.parent_resume);
    next_state.state = clear_state.state;
    store(sp + 0x1c0, next_state.state);
    store(state + 0xd30, next_state.state);
    if (next_topology()) throw std::runtime_error("earlier static state accepted");
    next_state.state = bias + 0x2d77320;
    store(sp + 0x1c0, next_state.state);
    store(state + 0xd30, next_state.state);
    if (!next_topology()) throw std::runtime_error("static topology not restored");

    // The input pass retains the outer frame but replaces both live slots.
    auto inputs = next_surface;
    runtime::NestedContext input_state{sp + 0x120, nested.resume, bias + 0x2d77248, 0x16, 0xc10};
    auto input_topology = [&] {
        return runtime::valid_topology(*engine, sp, dcb, bias, &input_state, &inputs);
    };
    auto bind_inputs = [&](uint64_t parent, uint64_t target, uint64_t record) {
        store(sp + 0x240, inputs.parent_resume = parent);
        store(sp + 0x220, inputs.target = target);
        store(state + 0x6f0, target);
        store(sp + 0x1c0, input_state.state = record);
        store(state + 0xc10, record);
    };
    store(sp + 0x1f4, input_state.selector);
    store(sp + 0x21c, input_state.selector);
    store(state + 0xc08, 0u);
    constexpr auto parent_pc = bias + 0x262c3a, input_target = bias + 0x2d7635c, input_record = bias + 0x2d77248;
    bind_inputs(parent_pc, input_target, input_record);
    if (!input_topology() || next_topology()) throw std::runtime_error("wrong input topology route");
    reject_change(input_topology, {sp + 0x1c0, sp + 0x1f4, sp + 0x21c, sp + 0x220, sp + 0x240,
        sp + 0x288, sp + 0x290, sp + 0x2a8, sp + 0x2b0, state + 0x6f0,
        state + 0xc08, state + 0xc10, dcb + 0x41c});
    input_state.selector_slot = 0xd30;
    if (input_topology()) throw std::runtime_error("stale input topology slot accepted");
    input_state.selector_slot = 0xc10;
    bind_inputs(next_surface.parent_resume, input_target, input_record);
    if (input_topology()) throw std::runtime_error("static parent accepted for input topology");
    bind_inputs(parent_pc, next_surface.target, input_record);
    if (input_topology()) throw std::runtime_error("static target accepted for input topology");
    bind_inputs(parent_pc, input_target, next_state.state);
    if (input_topology()) throw std::runtime_error("static state accepted for input topology");

    // The direct target caller uses one fewer frame. Both saved storage
    // pointers and the target must agree with the nested surface.
    constexpr runtime::NestedSurface target{sp + 0xd0, bias + 0x261d85, bias + 0x262322,
                                            0x200000, state};
    constexpr uint64_t resume = bias + 0x261d9f;
    store(sp + 0x1a8, sp + 0x1c8);
    store(sp + 0x1b0, bias + 0x1c85f);
    store(sp + 0x1b8, state);
    store(sp + 0x1c0, dcb);
    store(sp + 0x1c8, sp + 0x1f8);
    store(sp + 0x1d0, resume);
    store(sp + 0x1dc, 0x25u);
    store(sp + 0x1e0, target.target);
    store(sp + 0x1e8, state);
    store(sp + 0x1f8, sp + 0x268);
    store(sp + 0x200, target.parent_resume);
    auto direct = [&] { return runtime::valid_target_topology(*engine, sp, dcb, bias, target); };
    if (!direct() || inner() || valid()) throw std::runtime_error("direct target topology rejected");
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1b8, sp + 0x1c0, sp + 0x1c8, sp + 0x1d0,
                         sp + 0x1dc, sp + 0x1e0, sp + 0x1e8, sp + 0x1f8, sp + 0x200, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (direct()) throw std::runtime_error("changed direct target state accepted");
        engine->write(address, byte);
    }
    if (runtime::valid_target_topology(*engine, sp, dcb, bias, surface) ||
        runtime::valid_target_topology(*engine, sp, dcb + 8, bias, target) ||
        runtime::valid_target_topology(*engine, UINT64_MAX - 0x267, dcb, bias, target))
        throw std::runtime_error("invalid direct target profile");

    nested_pass.sp = target.sp;
    store(sp + 0x1e0, nested_pass.target);
    store(sp + 0x200, nested_pass.parent_resume);
    auto new_target = [&] {
        return runtime::valid_target_topology(*engine, sp, dcb, bias, nested_pass, 0x17);
    };
    if (new_target() || direct()) throw std::runtime_error("stale target selector accepted");
    store(sp + 0x1dc, 0x17u);
    if (!new_target() || direct()) throw std::runtime_error("new target selector rejected");
    store(sp + 0x1dc, 0x25u);
    store(sp + 0x1e0, target.target);
    store(sp + 0x200, target.parent_resume);
    store(sp + 0x1b8, state | (5ull << 32));
    store(sp + 0x1c8, sp + 0x238);
    store(sp + 0x1d0, bias + 0x26273c);
    store(sp + 0x218, state);
    store(sp + 0x220, state);
    store(sp + 0x238, sp + 0x2b8);
    store(sp + 0x240, bias + 0x263b32);
    auto update = [&] { return runtime::valid_direct_topology(*engine, sp, dcb, bias, state); };
    if (!update() || direct()) throw std::runtime_error("direct update topology rejected");
    for (auto address : {sp + 0x1a8, sp + 0x1b0, sp + 0x1b8, sp + 0x1bc, sp + 0x1c0,
                         sp + 0x1c8, sp + 0x1d0, sp + 0x218, sp + 0x220, sp + 0x238,
                         sp + 0x240, dcb + 0x41c}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (update()) throw std::runtime_error("changed direct update topology accepted");
        engine->write(address, byte);
    }
    if (runtime::valid_direct_topology(*engine, sp, dcb, bias, state | (5ull << 32)) ||
        runtime::valid_direct_topology(*engine, UINT64_MAX - 0x2b7, dcb, bias, state))
        throw std::runtime_error("invalid direct update extent");

    constexpr auto writer = sp + 0x110;
    store(writer + 0x68, writer + 0x98);
    store(writer + 0x70, bias + 0x24edd);
    auto writing = [&] { return runtime::valid_direct_writer(*engine, writer, dcb, bias, state); };
    if (writing()) throw std::runtime_error("primitive writer accepted topology return");
    store(writer + 0xa0, bias + 0x1c87c);
    if (!writing() || update() || runtime::valid_primitive_frame(*engine, writer, bias))
        throw std::runtime_error("direct resource writer rejected");
    for (auto offset : {0x68, 0x70, 0x98, 0xa0, 0xa8, 0xb0, 0xb8, 0xc0, 0x108, 0x110, 0x128, 0x130}) {
        std::array<uint8_t, 1> byte{};
        engine->read(writer + offset, byte);
        store(writer + offset, uint8_t(byte[0] ^ 1));
        if (writing()) throw std::runtime_error("changed primitive writer accepted");
        engine->write(writer + offset, byte);
    }
    constexpr uint64_t first = 0x300000, packet = first + 256;
    constexpr uint64_t header = (uint64_t{0x8c} << 32) | 0xc00c7600;
    engine->map(first, 16384, 6);
    engine->protect_data(first, 16384, 6);
    store(first, header);
    store(packet, header);
    store(dcb + 16, packet + 56);
    cpu::Registers copy{};
    copy.rsp = writer + 32;
    copy.rbp = copy.rsp + 0x48;
    copy.rdi = packet + 8;
    copy.rsi = first + 8;
    copy.rdx = 48;
    store(copy.rsp + 8, packet);
    store(copy.rsp + 16, copy.rdi);
    auto clone = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet, false, true);
    };
    if (!clone()) throw std::runtime_error("valid direct primitive copy rejected");
    for (auto address : {copy.rsp + 8, copy.rsp + 16, writer + 0xc0, dcb + 16, first, packet}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (clone()) throw std::runtime_error("stale direct primitive copy accepted");
        engine->write(address, byte);
    }
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx, &cpu::Registers::rbp}) {
        ++(copy.*field);
        if (clone()) throw std::runtime_error("changed direct copy argument accepted");
        --(copy.*field);
    }

    // The next primitive clone keeps the target-setting frame. It must
    // never qualify as a clone made directly by the update caller.
    auto nested_writer = [&] {
        return runtime::valid_nested_writer(*engine, writer, dcb, bias, nested_pass);
    };
    auto nested_copy = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                             true, true, &nested_pass);
    };
    if (nested_writer() || nested_copy()) throw std::runtime_error("direct owner reused as nested");
    store(writer + 0xa8, state);
    store(writer + 0xb8, writer + 0xe8);
    store(writer + 0xc0, resume);
    store(writer + 0xcc, 0x17u);
    store(writer + 0xd0, nested_pass.target);
    store(writer + 0xd8, nested_pass.storage);
    store(writer + 0xe8, writer + 0x158);
    store(writer + 0xf0, nested_pass.parent_resume);
    if (writing() || clone() || !nested_writer() || !nested_copy())
        throw std::runtime_error("wrong nested primitive owner");
    for (auto offset : {0x68, 0x70, 0x98, 0xa0, 0xa8, 0xb0, 0xb8, 0xc0, 0xcc, 0xd0, 0xd8, 0xe8, 0xf0}) {
        std::array<uint8_t, 1> byte{};
        engine->read(writer + offset, byte);
        store(writer + offset, uint8_t(byte[0] ^ 1));
        if (nested_writer() || nested_copy()) throw std::runtime_error("changed nested writer link");
        engine->write(writer + offset, byte);
    }
    for (auto address : {copy.rsp + 8, copy.rsp + 16, dcb + 16, first, packet, first + 4, packet + 4}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (nested_copy()) throw std::runtime_error("changed nested writer payload");
        engine->write(address, byte);
    }
    for (auto field : {&cpu::Registers::rdi, &cpu::Registers::rsi, &cpu::Registers::rdx,
                       &cpu::Registers::rbp, &cpu::Registers::rsp}) {
        ++(copy.*field);
        if (nested_copy()) throw std::runtime_error("changed nested copy register");
        --(copy.*field);
    }
    for (auto field : {&runtime::NestedSurface::sp, &runtime::NestedSurface::parent_resume,
                       &runtime::NestedSurface::storage, &runtime::NestedSurface::target}) {
        ++(nested_pass.*field);
        if (nested_writer() || nested_copy()) throw std::runtime_error("wrong nested writer profile");
        --(nested_pass.*field);
    }
    if (runtime::valid_nested_writer(*engine, 0x110, dcb, bias, nested_pass) ||
        runtime::valid_nested_writer(*engine, UINT64_MAX, dcb, bias, nested_pass) ||
        runtime::valid_nested_writer(*engine, writer, dcb + 8, bias, nested_pass) ||
        runtime::valid_nested_writer(*engine, writer, dcb, bias + 8, nested_pass))
        throw std::runtime_error("unbounded nested primitive writer");
    store(writer + 0xa0, bias + 0x1c85f);
    if (nested_writer() || nested_copy()) throw std::runtime_error("wrong nested writer return");
    store(writer + 0xa0, bias + 0x1c87c);
    if (!nested_writer() || !nested_copy()) throw std::runtime_error("nested copy not restored");

    auto sampled_pass = nested_pass;
    sampled_pass.target = bias + 0x2d7663c;
    sampled_pass.parent_resume = bias + 0x2627bb;
    auto sampled_copy = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                             true, true, &sampled_pass, 0x18);
    };
    if (sampled_copy()) throw std::runtime_error("earlier primitive frame accepted");
    store(writer + 0xd0, sampled_pass.target);
    store(writer + 0xf0, sampled_pass.parent_resume);
    if (nested_copy() || sampled_copy()) throw std::runtime_error("mixed primitive profile");
    store(writer + 0xcc, 0x18u);
    if (!sampled_copy() || nested_copy())
        throw std::runtime_error("sampled primitive clone rejected");
    for (auto offset : {0x68, 0x70, 0x98, 0xa0, 0xb0, 0xcc, 0xd0, 0xd8, 0xf0}) {
        std::array<uint8_t, 1> byte{};
        engine->read(writer + offset, byte);
        store(writer + offset, uint8_t(byte[0] ^ 1));
        if (sampled_copy()) throw std::runtime_error("stale sampled primitive owner");
        engine->write(writer + offset, byte);
    }

    // Only the inner return changes when the resource writer takes over.
    cleared.sp = target.sp;
    auto clear_target = [&] {
        return runtime::valid_target_topology(*engine, sp, dcb, bias, cleared, 0x1d);
    };
    auto clear_writer = [&] {
        return runtime::valid_nested_writer(*engine, writer, dcb, bias, cleared, 0x1d);
    };
    auto clear_copy = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                             true, true, &cleared, 0x1d);
    };
    if (clear_target() || clear_writer() || clear_copy())
        throw std::runtime_error("sampled pass used as post-clear writer");
    store(writer + 0xa0, bias + 0x1c85f);
    store(writer + 0xcc, 0x1du);
    store(writer + 0xd0, cleared.target);
    store(writer + 0xf0, cleared.parent_resume);
    store(writer + 0x138, state);
    store(writer + 0x140, state);
    store(writer + 0x158, writer + 0x1d8);
    store(writer + 0x160, bias + 0x263b32);
    if (!clear_target() || clear_writer() || clear_copy() || sampled_copy() || new_target())
        throw std::runtime_error("post-clear target return confused with writer");
    auto check_target = [&](auto check, uint64_t target_slot = 0x6d8, uint64_t state_slot = 0xcf0) {
        reject_change(check, {writer + 0x98, writer + 0xa0, writer + 0xa8, writer + 0xb0,
            writer + 0xb8, writer + 0xc0, writer + 0xcc, writer + 0xd0, writer + 0xd8,
            writer + 0xe8, writer + 0xf0, writer + 0x138, writer + 0x140, writer + 0x158,
            writer + 0x160, state + target_slot, state + state_slot - 8, state + state_slot, dcb + 0x41c});
    };
    check_target(clear_target);
    store(writer + 0xa0, bias + 0x1c87c);
    if (clear_target() || !clear_writer() || !clear_copy() || sampled_copy() || nested_copy())
        throw std::runtime_error("post-clear primitive clone rejected");
    check_target(clear_writer);
    check_target(clear_copy);
    reject_change(clear_copy, {writer + 0x68, writer + 0x70, copy.rsp + 8, copy.rsp + 16,
                               dcb + 16, first, packet});
    store(writer + 0xa0, bias + 0x1c887);
    if (clear_target() || clear_writer() || clear_copy())
        throw std::runtime_error("configuration return accepted during post-clear clone");

    for (auto stage : {runtime::DirectReturn::config, runtime::DirectReturn::draw}) {
        store(writer + 0xa0, bias + uint64_t(stage));
        auto valid_stage = [&] {
            return runtime::valid_target_topology(*engine, sp, dcb, bias, cleared, 0x1d, stage);
        };
        if (!valid_stage() || clear_copy() || clear_target() || clear_writer())
            throw std::runtime_error("wrong post-clear descriptor stage");
        check_target(valid_stage);
    }

    // The input target uses the same outer frames through the views writer.
    inputs.sp = target.sp;
    auto input_direct = [&] {
        return runtime::valid_target_topology(*engine, sp, dcb, bias, inputs, 0x16);
    };
    auto input_writer = [&] {
        return runtime::valid_nested_writer(*engine, writer, dcb, bias, inputs, 0x16);
    };
    store(writer + 0xa0, bias + 0x1c85f);
    store(writer + 0xcc, 0x16u);
    store(writer + 0xd0, inputs.target);
    store(writer + 0xf0, inputs.parent_resume);
    store(state + 0x6f0, inputs.target);
    store(state + 0xc08, 0u);
    store(state + 0xc10, next_state.state);
    if (input_direct()) throw std::runtime_error("static state reused for input target");
    store(state + 0xc10, input_record);
    if (!input_direct() || input_writer() || clear_target())
        throw std::runtime_error("wrong input target return");
    check_target(input_direct, 0x6f0, 0xc10);
    store(writer + 0xa0, bias + 0x1c87c);
    if (input_direct() || !input_writer() || clear_writer())
        throw std::runtime_error("wrong input views return");
    check_target(input_writer, 0x6f0, 0xc10);
    reject_change(input_writer, {writer + 0x68, writer + 0x70});
    store(writer + 0xa0, bias + 0x1c887);
    if (input_direct() || input_writer()) throw std::runtime_error("input configuration accepted as views");

    // The viewport writer takes the short path back to the update.
    // A nested frame cannot authorize it, even with a valid packet pair.
    auto outer_frame = [&] {
        return runtime::valid_outer_writer(*engine, writer, dcb, bias, state);
    };
    auto outer_copy = [&] {
        return runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                             true, true, nullptr, 0x17, true);
    };
    if (outer_frame() || outer_copy()) throw std::runtime_error("nested writer used as outer");
    store(writer + 0x98, writer + 0xd8);
    store(writer + 0xa0, bias + 0x1a242);
    store(writer + 0xb8, dcb);
    store(writer + 0xd8, writer + 0x148);
    store(writer + 0xe0, bias + 0x262935);
    store(writer + 0x128, state);
    store(writer + 0x130, state);
    store(writer + 0x148, writer + 0x1c8);
    store(writer + 0x150, bias + 0x263b32);
    if (!outer_frame() || !outer_copy() || sampled_copy() || nested_copy() || clone())
        throw std::runtime_error("outer writer return confused with nested path");
    for (auto offset : {0x68, 0x70, 0x98, 0xa0, 0xb8, 0xd8, 0xe0, 0x128, 0x130, 0x148, 0x150}) {
        std::array<uint8_t, 1> byte{};
        engine->read(writer + offset, byte);
        store(writer + offset, uint8_t(byte[0] ^ 1));
        if (outer_frame() || outer_copy()) throw std::runtime_error("changed outer writer frame");
        engine->write(writer + offset, byte);
    }
    if (runtime::valid_outer_writer(*engine, 0, dcb, bias, state) ||
        runtime::valid_outer_writer(*engine, UINT64_MAX - 0x1c8, dcb, bias, state) ||
        runtime::valid_outer_writer(*engine, writer, dcb, UINT64_MAX, state) ||
        runtime::valid_outer_writer(*engine, writer, dcb + 8, bias, state) ||
        runtime::valid_outer_writer(*engine, writer, dcb, bias, state + 8) ||
        runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                      true, false, nullptr, 0x17, true) ||
        runtime::valid_primitive_copy(*engine, copy, bias, state, dcb, first, packet,
                                      true, true, &sampled_pass, 0x18, true))
        throw std::runtime_error("invalid outer primitive profile");
    for (auto address : {first, packet, dcb + 16, copy.rsp + 8, copy.rsp + 16}) {
        std::array<uint8_t, 1> byte{};
        engine->read(address, byte);
        store(address, uint8_t(byte[0] ^ 1));
        if (outer_copy()) throw std::runtime_error("changed outer primitive packet");
        engine->write(address, byte);
    }
    copy.rsi += 4;
    if (outer_copy()) throw std::runtime_error("shifted outer primitive source");
    copy.rsi -= 4;
    copy.rdi -= 4;
    if (outer_copy()) throw std::runtime_error("shifted outer primitive destination");
    copy.rdi += 4;
    copy.rbp += 8;
    if (outer_copy()) throw std::runtime_error("shifted outer primitive caller");
    copy.rbp -= 8;
    copy.rdx = 44;
    if (outer_copy()) throw std::runtime_error("short outer primitive copy");
    copy.rdx = 48;
    if (!outer_copy()) throw std::runtime_error("restored outer primitive copy rejected");
}
