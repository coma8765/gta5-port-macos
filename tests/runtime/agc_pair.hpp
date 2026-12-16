#pragma once
#include "runtime/agc_pair.hpp"
#include "runtime/agc_update_guards.hpp"
#include "runtime/native_startup.hpp"
#include "services/memory.hpp"
#include <map>

inline void test_pending_context() {
    using namespace ps5;
    constexpr uint64_t table = 0x100000, packet = table + 0x100, source = 0x200000;
    constexpr uint64_t frame = source - 0x50, wrapper = 0x400010;
    auto engine = cpu::unicorn();
    engine->map(table, 16384, 6);
    engine->protect_data(table, 16384, 6);
    engine->map(source, 16384, 6);
    const runtime::indirect::Packet initial{runtime::indirect::cx, uint32_t(table), 0, 0x80000000u, 0};
    engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
    auto copy = [&](uint64_t pair) {
        engine->write(source, std::bit_cast<std::array<uint8_t, 8>>(pair));
        services::guest_memcpy(engine->memory(), table, source, 8);
    };
    constexpr uint64_t original = 0x12345678000001e0, changed = 0x12000001e1;
    copy(original);
    runtime::PendingContextPair pending;
    pending.copied(frame, wrapper, source, original);
    auto add = [&](uint64_t sp, uint64_t caller, uint64_t address) {
        std::array<uint8_t, 8> bytes{};
        engine->read(address, bytes);
        return pending.add(*engine, {.rsp = sp, .rdi = packet, .rsi = 1},
                           caller, address, std::bit_cast<uint64_t>(bytes));
    };
    auto reject = [&](uint64_t sp, uint64_t caller, uint64_t address, uint64_t count = 0) {
        try {
            add(sp, caller, address);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) != "invalid_context_add") throw;
            runtime::indirect::verify_list(*engine, packet, runtime::indirect::cx, table, count);
            return;
        }
        throw std::runtime_error("crossed context add published a register");
    };
    reject(frame, wrapper + 8, source);
    reject(frame + 8, wrapper, source);
    reject(frame, wrapper, source + 8);
    copy(changed);
    reject(frame, wrapper + 8, source);
    reject(frame, wrapper, source);
    copy(original);
    if (add(frame, wrapper, source)) throw std::runtime_error("matched context add failed");
    runtime::indirect::verify_list(*engine, packet, runtime::indirect::cx, table, 1);
    reject(frame, wrapper, source, 1);
}

inline void test_static_state_pairs() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x100000, top = base + 4 * 1024 * 1024, dcb = 0x600000;
    constexpr uint64_t packet = base + 4096, cursor = packet + 248, tail = top - 0x7400;
    constexpr uint64_t table = top - 0x5800 + 478 * 8, sp = 0x700008;
    auto engine = cpu::unicorn();
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    engine->map(dcb, 16384, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 4>{base, top, cursor, tail});
    put(packet, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000, 16});
    MainCall main{};
    main.context_pairs = {{1, 0x810000, 0x820000, false}, {2, 0x810010, 0x820010, true}};
    NestedContext profile{sp, 0x830000, 0x840000, 0x1f};
    RegisterList cx{packet, table, 16, 0, 34};
    SurfaceUpload upload{cursor, table, 0};
    upload.descriptor_tail = tail;
    StaticStatePairs state{};
    for (unsigned i : {0u, 1u}) {
        const auto& pair = main.context_pairs[i];
        PlatformCall call{Service::cx_copy, 0, 0, sp, 1, sp + 0x50, pair.wrapper};
        call.callers = PlatformCall::Callers{sp + 0x38, sp + 0x68, pair.wrapper, pair.caller};
        auto valid = [&] { return state.accepts(*engine, main, profile, call, cx, upload, dcb, base, cursor); };
        if (!i && (valid() || !upload.commit(*engine, table, 16)))
            throw std::runtime_error("unpublished static surface");
        for (bool add : {false, true}) {
            if (!valid()) throw std::runtime_error("static state pair rejected");
            for (auto member : {&PlatformCall::rsp, &PlatformCall::source, &PlatformCall::output,
                                &PlatformCall::length}) {
                ++(call.*member);
                if (valid()) throw std::runtime_error("substituted static wrapper");
                --(call.*member);
            }
            for (auto member : {&RegisterList::table, &RegisterList::capacity, &RegisterList::count,
                                &RegisterList::pending}) {
                ++(cx.*member);
                if (valid()) throw std::runtime_error("changed static list accepted");
                --(cx.*member);
            }
            profile.selector = 0x1d;
            if (valid()) throw std::runtime_error("post-clear selector reused after draw");
            profile.selector = 0x1f;
            call.callers->parent_resume = main.context_pairs[1 - i].caller;
            if (valid()) throw std::runtime_error("crossed static parent accepted");
            call.callers->parent_resume = pair.caller;
            for (auto address : {dcb + 16, dcb + 24, table, table + 127, table + 135}) {
                if (!i && address == table + 135) continue;
                std::array<uint8_t, 1> byte{};
                engine->read(address, byte);
                put(address, uint8_t(byte[0] ^ 1));
                if (valid()) throw std::runtime_error("changed static prefix accepted");
                engine->write(address, byte);
            }
            if (!valid()) throw std::runtime_error("failed check consumed static state");
            if (!add) {
                put(table + cx.count * 8, uint64_t{0xdeadbeef000001e0} + i);
                cx.pending = 1;
                call.service = Service::cx_add;
            } else {
                agc_cx_add(*engine, {.rdi = packet, .rsi = 1});
                ++cx.count;
                cx.pending = 0;
                if (!state.published(*engine, cx) || state.published(*engine, cx))
                    throw std::runtime_error("wrong static pair publication");
            }
        }
    }
    indirect::verify_list(*engine, packet, indirect::cx, table, 18);
}

inline void test_clear_pair_publication() {
    test_static_state_pairs();
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t table = 0x100000, packet = table + 4096, first = table + 164 * 8;
    auto engine = cpu::unicorn();
    engine->map(table, 16384, 6);
    engine->protect_data(table, 16384, 6);
    const indirect::Packet initial{indirect::cx, uint32_t(table), 0, 0x80000000, 164};
    const auto bytes = std::bit_cast<std::array<uint8_t, 8>>(0x12345678000001e0ull);
    for (int mutation : {0, 1, 2}) {
        ClearStatePair pairs{};
        engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
        engine->write(first, bytes);
        agc_cx_add(*engine, {.rdi = packet, .rsi = 1});
        if (!pairs.published(*engine, table) || pairs.intact(*engine, table + 8, 165))
            throw std::runtime_error("wrong clear pair ownership");
        auto attempt = [&] {
            if (mutation == 1) engine->write(first, std::array<uint8_t, 1>{0});
            if (!pairs.intact(*engine, table, 165)) return false;
            engine->write(first + 8, bytes);
            if (mutation == 2) engine->write(first + 7, std::array<uint8_t, 1>{0});
            if (!pairs.intact(*engine, table, 165)) return false;
            agc_cx_add(*engine, {.rdi = packet, .rsi = 1});
            return true;
        };
        if (attempt() != (mutation == 0)) throw std::runtime_error("wrong clear pair publication");
        indirect::verify_list(*engine, packet, indirect::cx, table, mutation ? 165 : 166);
    }
}

inline void test_clear_config() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t packet = 0x100000, dst = 0x110000, sp = 0x120008;
    auto engine = cpu::unicorn();
    engine->map(packet, 16384, 6);
    engine->protect_data(packet, 16384, 6);
    ClearConfig config{};
    PlatformCall copy{Service::uc_copy, 0, 0, sp, 1, sp + 0x170};
    auto add = copy;
    add.service = Service::uc_add;
    if (config.accepts(copy, sp, 0) || config.verify(*engine, dst, false) ||
        config.completed(packet, packet, packet + 72, 16) ||
        config.completed(packet, packet + 4, packet + 88, 20) ||
        config.completed(packet, packet, packet + 84, 20) ||
        config.completed(UINT64_MAX - 87, UINT64_MAX - 87, 0, 20))
        throw std::runtime_error("unmatched clear writer accepted");
    if (!config.completed(packet, packet, packet + 88, 20) ||
        config.completed(packet, packet, packet + 88, 20) ||
        !config.accepts(copy, sp, 0) || config.accepts(copy, sp, 1) ||
        config.accepts(add, sp, 1) || config.accepts(copy, sp + 8, 0) ||
        config.verify(*engine, dst, false))
        throw std::runtime_error("incorrect clear copy phase");
    engine->write(packet, std::bit_cast<std::array<uint8_t, 8>>(0x0000000cc0147600ull));
    if (!config.verify(*engine, dst, false) || config.verify(*engine, dst, false) ||
        config.accepts(copy, sp, 0) || !config.accepts(add, sp, 1) ||
        config.accepts(add, sp, 0) || config.verify(*engine, dst + 8, true) ||
        !config.verify(*engine, dst, true))
        throw std::runtime_error("incorrect clear add phase");
    for (auto member : {&PlatformCall::source, &PlatformCall::output, &PlatformCall::rsp}) {
        ++(add.*member);
        if (config.accepts(add, sp, 1)) throw std::runtime_error("substituted clear add accepted");
        --(add.*member);
    }
    engine->write(packet + 87, std::array<uint8_t, 1>{1});
    if (config.verify(*engine, dst, true)) throw std::runtime_error("changed writer data accepted");
}

inline void test_static_restart() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, bias = 0x800000, owner = 0x200000;
    constexpr uint64_t dcb = bias + 0x2d74368;
    MainCall main{};
    main.topology_bias = bias;
    main.post_clear_surface = {sp, bias + 0x261d85, bias + 0x262ac2, bias + 0x2d76134, owner};
    main.after_static = main.post_clear_surface;
    auto& next = main.after_static;
    next.parent_resume = bias + 0x262b4e;
    std::map<uint64_t, uint64_t> saved{
        {owner + 0x6d8, next.target},
        {sp + 0xd8, sp + 0xf8},
        {sp + 0xe8, dcb},
        {sp + 0xf0, next.target},
        {sp + 0xf8, sp + 0x128},
        {sp + 0x100, next.resume},
        {sp + 0x108, (0x1full << 32) | uint32_t(sp + 0x128)},
        {sp + 0x110, next.target},
        {sp + 0x118, owner},
        {sp + 0x128, sp + 0x198},
        {sp + 0x130, next.parent_resume},
        {sp + 0x178, owner},
        {sp + 0x180, owner},
        {sp + 0x198, sp + 0x218},
        {sp + 0x1a0, bias + 0x263b32}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto matches = [&] { return main.static_restart(sp, dcb, word); };
    if (!matches()) throw std::runtime_error("post-draw target rejected");
    for (auto& [address, value] : saved) {
        const auto mask = address == sp + 0x108 ? 1ull << 32 : 1ull;
        value ^= mask;
        if (matches()) throw std::runtime_error("changed post-draw frame accepted");
        const bool retired = address == sp + 0xd8 || address == sp + 0xe8 || address == sp + 0xf0;
        if (main.static_restart(sp, dcb, word, true) != retired)
            throw std::runtime_error("wrong owner during post-draw synchronization");
        value ^= mask;
    }
    for (auto field : {&NestedSurface::sp, &NestedSurface::storage, &NestedSurface::target,
                       &NestedSurface::resume, &NestedSurface::parent_resume}) {
        for (auto profile : {&main.post_clear_surface, &next}) {
            ++(profile->*field);
            if (matches()) throw std::runtime_error("changed restart owner accepted");
            --(profile->*field);
        }
    }
    saved[sp + 0x130] = next.parent_resume = main.post_clear_surface.parent_resume;
    if (matches()) throw std::runtime_error("previous target return accepted");
    saved[sp + 0x130] = next.parent_resume = bias + 0x262b4e;
    main.topology_bias = UINT64_MAX;
    if (matches()) throw std::runtime_error("overflowing post-draw image accepted");
    main.topology_bias = bias;
    saved[sp + 0x108] = 0x1dull << 32;
    if (matches()) throw std::runtime_error("previous selector accepted");
    saved[sp + 0x108] = 0x1full << 32;
    if (!matches() || main.static_restart(sp + 8, dcb, word) ||
        main.static_restart(sp, dcb + 8, word) || main.static_restart(UINT64_MAX - 8, dcb, word))
        throw std::runtime_error("wrong post-draw restart bounds");
}

inline void test_static_config_owner() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, owner = 0x200000, bias = 0x800000;
    constexpr uint64_t frame = sp - 0x140, caller = bias + 0x261637, dcb = bias + 0x2d74368;
    NestedSurface surface{sp - 16, bias + 0x261d85, bias + 0x262b4e, bias + 0x2d76134, owner};
    NestedContext profile{sp, bias + 0x261d95, bias + 0x2d77320, 0x1f};
    std::map<uint64_t, uint64_t> saved{
        {surface.storage + 0xd30, profile.state},
        {sp + 0xb8, sp + 0xe8}, {sp + 0x90, dcb},
        {sp + 0xa0, profile.state}, {sp + 0xd4, 0x1f},
        {sp + 0xd8, surface.storage}, {sp + 0xe8, sp + 0x118},
        {sp + 0xf0, profile.resume}, {sp + 0x100, surface.target},
        {sp + 0x108, surface.storage}, {sp + 0x118, sp + 0x188},
        {sp + 0x120, surface.parent_resume}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    saved[frame + 0x1a8] = frame + 0x1f8;
    saved[frame + 0x200] = caller;
    saved[frame + 0x170] = (4ull << 32) | 0x242;
    saved[owner + 0x6d8] = surface.target;
    auto valid = [&] { return profile.config_owner(frame, surface, caller, dcb, word); };
    if (!valid() || profile.clear_config_owner(frame, surface, caller, dcb, word))
        throw std::runtime_error("wrong static UC route");
    auto check_frame = [&] {
        for (auto& [at, value] : saved) {
            ++value;
            if (valid()) throw std::runtime_error("changed UC restart frame accepted");
            --value;
        }
    };
    check_frame();
    saved[sp + 0x120] = surface.parent_resume = bias + 0x262ac2;
    if (valid()) throw std::runtime_error("stale static UC parent accepted");
    saved[sp + 0x120] = surface.parent_resume = bias + 0x262b4e;
    saved[owner + 0xd30] = saved[sp + 0xa0] = profile.state = bias + 0x2d772f0;
    if (valid()) throw std::runtime_error("substituted static UC state accepted");
    saved[owner + 0xd30] = saved[sp + 0xa0] = profile.state = bias + 0x2d77320;
    if (!valid() || profile.config_owner(frame, surface, caller, UINT64_MAX, word))
        throw std::runtime_error("invalid static UC image bounds");

    // The input pass reuses the UC wrapper with a different target and state.
    constexpr auto input_target = owner + 0x6f0;
    saved.erase(owner + 0xd30);
    saved.erase(owner + 0x6d8);
    profile = {sp, bias + 0x261d95, bias + 0x2d77248, 0x16, 0xc10};
    saved[sp + 0xd4] = profile.selector;
    saved[sp + 0xa0] = saved[owner + 0xc10] = profile.state;
    saved[sp + 0x120] = surface.parent_resume = bias + 0x262c3a;
    saved[sp + 0x100] = saved[input_target] = surface.target = bias + 0x2d7635c;
    if (!valid() || profile.clear_config_owner(frame, surface, caller, dcb, word))
        throw std::runtime_error("wrong input UC route");
    check_frame();
    profile.selector_slot = 0xd30;
    if (valid()) throw std::runtime_error("stale input UC selector slot accepted");
    profile.selector_slot = 0xc10;
    saved[sp + 0x120] = surface.parent_resume = bias + 0x262b4e;
    if (valid()) throw std::runtime_error("static UC parent accepted for inputs");
    saved[sp + 0x120] = surface.parent_resume = bias + 0x262c3a;
    saved[sp + 0x100] = saved[input_target] = surface.target = bias + 0x2d76134;
    if (valid()) throw std::runtime_error("static UC target accepted for inputs");
    saved[sp + 0x100] = saved[input_target] = surface.target = bias + 0x2d7635c;
    saved[sp + 0xa0] = saved[owner + 0xc10] = profile.state = bias + 0x2d77320;
    if (valid()) throw std::runtime_error("static UC state accepted for inputs");
}

inline void test_post_clear_context() {
    test_static_config_owner();
    test_static_restart();
    test_clear_config();
    test_clear_pair_publication();
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, dcb = 0x200000;
    MainCall main{};
    main.post_clear_surface = {sp - 16, 0x400010, 0x400020, 0x500000, 0x600000};
    main.post_clear_context = {sp, 0x400030, 0x700000, 0x1d};
    main.context_pairs = {{1, 0x410000, 0x420000, false}, {2, 0x410010, 0x420010, true}};
    auto& surface = main.post_clear_surface;
    auto& profile = main.post_clear_context;
    std::map<uint64_t, uint64_t> saved{
        {surface.storage + 0xcf0, profile.state},
        {sp + 0xb8, sp + 0xe8}, {sp + 0x90, dcb},
        {sp + 0xa0, profile.state}, {sp + 0xd4, 0x1d},
        {sp + 0xd8, surface.storage}, {sp + 0xe8, sp + 0x118},
        {sp + 0xf0, profile.resume}, {sp + 0x100, surface.target},
        {sp + 0x108, surface.storage}, {sp + 0x118, sp + 0x188},
        {sp + 0x120, surface.parent_resume}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    auto matches = [&] { return profile.matches(sp, surface, dcb, word); };
    if (!matches()) throw std::runtime_error("post-clear context rejected");
    for (auto& [address, value] : saved) {
        ++value;
        if (matches()) throw std::runtime_error("changed post-clear frame accepted");
        --value;
    }
    auto previous = surface;
    previous.parent_resume += 8;
    if (profile.matches(sp, previous, dcb, word))
        throw std::runtime_error("stale nested parent accepted");
    saved[surface.storage + 0xc50] = profile.state;
    saved[sp + 0xd4] = 0x18;
    if (matches()) throw std::runtime_error("sampled selector reused after clear");
    saved[sp + 0xd4] = profile.selector;

    constexpr uint64_t frame = sp - 0x140, caller = 0x400040;
    saved[frame + 0x1a8] = frame + 0x1f8;
    saved[frame + 0x200] = caller;
    saved[frame + 0x170] = (4ull << 32) | 0x242;
    saved[surface.storage + 0x6d8] = surface.target;
    auto owns = [&] { return profile.clear_config_owner(frame, surface, caller, dcb, word); };
    if (!owns() || profile.config_owner(frame, surface, caller, dcb, word))
        throw std::runtime_error("wrong post-clear UC route");
    for (auto address : {frame + 0x1a8, frame + 0x200, frame + 0x170,
                         surface.storage + 0x6d8, surface.storage + 0xcf0, sp + 0xd4}) {
        ++saved[address];
        if (owns()) throw std::runtime_error("changed clear UC owner");
        --saved[address];
    }

    // Check all four returns independently. A repeated wrapper must
    // never publish the second pair by increasing the destination.
    for (uint64_t index : {0, 1}) {
        for (bool pending : {false, true}) {
            const auto count = 164 + index;
            PlatformCall call{pending ? Service::cx_add : Service::cx_copy,
                              0, 0, sp, 1, 0, main.context_pairs[index].wrapper};
            auto accepts = [&] { return main.post_clear_pair(call, count, pending); };
            if (!accepts() || main.post_clear_pair(call, count, !pending) ||
                main.post_clear_pair(call, 165 - index, pending) ||
                main.post_clear_pair(call, 163, pending) ||
                main.post_clear_pair(call, 166, pending) ||
                main.post_clear_pair(call, UINT64_MAX, pending))
                throw std::runtime_error("incorrect post-clear pair phase");
            for (auto member : {&PlatformCall::rsp, &PlatformCall::output, &PlatformCall::length}) {
                ++(call.*member);
                if (accepts()) throw std::runtime_error("crossed post-clear pair sites");
                --(call.*member);
            }
            call.service = pending ? Service::sh_add : Service::sh_copy;
            if (accepts()) throw std::runtime_error("shader accepted as context pair");
        }
    }
    PlatformCall first{Service::cx_copy, 0, 0, sp, 1, 0, main.context_pairs.front().wrapper};
    profile.selector = 0x18;
    if (main.post_clear_pair(first, 164, false))
        throw std::runtime_error("sampled profile accepted as post-clear");
    profile.selector = 0x1d;
    main.context_pairs.pop_back();
    if (main.post_clear_pair(first, 164, false))
        throw std::runtime_error("incomplete post-clear pair sequence");
}

inline void test_nested_context() {
    test_post_clear_context();
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, dcb = 0x200000;
    constexpr NestedSurface surface{sp - 16, 0x400010, 0x400020, 0x500000, 0x600000};
    constexpr NestedContext site{sp, 0x400030, 0x700000};
    std::map<uint64_t, uint64_t> saved{
        {surface.storage + 0xdf0, site.state},
        {sp + 0xb8, sp + 0xe8},
        {sp + 0x90, dcb}, {sp + 0xa0, site.state}, {sp + 0xd4, 0x25},
        {sp + 0xd8, surface.storage}, {sp + 0xe8, sp + 0x118}, {sp + 0xf0, site.resume},
        {sp + 0x100, surface.target}, {sp + 0x108, surface.storage},
        {sp + 0x118, sp + 0x188}, {sp + 0x120, surface.parent_resume}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto valid = [&] { return site.matches(sp, surface, dcb, word); };
    if (!valid()) throw std::runtime_error("nested context owner rejected");
    // A profiled selector must identify the same slot through both
    // the stack and the state table. A CX bind alone cannot restart UC.
    auto profiled = site;
    profiled.selector = 3;
    profiled.state += 48;
    saved[sp + 0xd4] = profiled.selector;
    saved[sp + 0xa0] = saved[surface.storage + 0x9b0] = profiled.state;
    auto bound = [&] { return profiled.matches(sp, surface, dcb, word); };
    if (bound()) throw std::runtime_error("unprofiled state accepted");
    profiled.selector_slot = 0x9b0;
    if (!bound() || profiled.config_owner(sp - 0x140, surface, 0x400040, dcb, word))
        throw std::runtime_error("profiled context binding rejected or granted UC");
    for (auto address : {surface.storage + 0x9b0, sp + 0xd4, sp + 0xa0, sp + 0x100, sp + 0x120}) {
        ++saved.at(address);
        if (bound()) throw std::runtime_error("changed profiled state accepted");
        --saved.at(address);
    }
    profiled.selector_slot += 32;
    if (bound()) throw std::runtime_error("crossed profile slot");
    profiled.selector += 1u << 27;
    profiled.selector_slot -= 32;
    saved[sp + 0xd4] = profiled.selector;
    if (bound()) throw std::runtime_error("wrapped profile slot");
    saved.erase(surface.storage + 0x9b0);
    saved[sp + 0xd4] = site.selector;
    saved[sp + 0xa0] = site.state;
    auto direct = surface;
    direct.target += 0x200;
    direct.parent_resume += 0x400;
    constexpr NestedContext next{sp, site.resume, site.state + 0x100, 0x17};
    saved[surface.storage + 0xc30] = next.state;
    auto direct_valid = [&] { return next.matches(sp, direct, dcb, word); };
    if (direct_valid()) throw std::runtime_error("crossed nested surface accepted");
    saved[sp + 0x100] = direct.target;
    if (direct_valid() || valid()) throw std::runtime_error("partial nested context switch");
    saved[sp + 0x120] = direct.parent_resume;
    if (direct_valid()) throw std::runtime_error("previous nested selector accepted");
    saved[sp + 0xd4] = next.selector;
    if (direct_valid()) throw std::runtime_error("wrong nested state accepted");
    saved[sp + 0xa0] = next.state;
    if (!direct_valid() || valid()) throw std::runtime_error("nested context lost target identity");
    constexpr uint64_t frame = sp - 0x140, caller = 0x400040;
    saved[frame + 0x1a8] = frame + 0x1f8;
    saved[frame + 0x200] = caller;
    saved[frame + 0x170] = 4ull << 32 | 0x242;
    auto config = [&] { return next.config_owner(frame, direct, caller, dcb, word); };
    if (!config() || next.config_owner(frame, surface, caller, dcb, word) ||
        next.config_owner(frame, direct, caller + 8, dcb, word) ||
        next.config_owner(frame + 8, direct, caller, dcb, word) ||
        next.config_owner(frame, direct, caller, dcb + 8, word) ||
        next.config_owner(UINT64_MAX - 0x200, direct, caller, dcb, word))
        throw std::runtime_error("nested UC owner mismatch");
    for (auto address : {frame + 0x1a8, frame + 0x200, frame + 0x170, sp + 0x100, sp + 0x120,
                         sp + 0xa0, sp + 0x90, sp + 0xd4, sp + 0xd8, surface.storage + 0xc30}) {
        auto& value = saved.at(address);
        ++value;
        if (config()) throw std::runtime_error("changed nested UC owner");
        --value;
    }
    auto unknown = next;
    unknown.selector = 0x19;
    if (unknown.config_owner(frame, direct, caller, dcb, word))
        throw std::runtime_error("unsupported UC selector accepted");
    saved[frame + 0x170] = 2ull << 32 | 0x242;
    if (config()) throw std::runtime_error("nested UC mode changed to lines");
    auto sampled = next;
    sampled.selector = 0x18;
    sampled.state += 24;
    saved[frame + 0x170] = 4ull << 32 | 0x242;
    saved[surface.storage + 0xc50] = sampled.state;
    saved[sp + 0xd4] = sampled.selector;
    saved[sp + 0xa0] = sampled.state;
    if (config() || !sampled.config_owner(frame, direct, caller, dcb, word))
        throw std::runtime_error("wrong sampled UC selector");
    saved[surface.storage + 0xc50] = next.state;
    if (sampled.matches(sp, direct, dcb, word)) throw std::runtime_error("stale sampled state");
    saved.erase(surface.storage + 0xc50);
    saved[sp + 0xd4] = next.selector;
    saved[sp + 0xa0] = next.state;
    saved.erase(frame + 0x170);
    saved.erase(frame + 0x1a8);
    saved.erase(frame + 0x200);
    ++saved[surface.storage + 0xc30];
    if (direct_valid()) throw std::runtime_error("changed direct selector table accepted");
    saved.erase(surface.storage + 0xc30);
    saved[sp + 0xd4] = site.selector;
    saved[sp + 0xa0] = site.state;
    saved[sp + 0x100] = surface.target;
    saved[sp + 0x120] = surface.parent_resume;
    // Rebind enters through the selector without the pair wrapper.
    // Leave its return and every other saved field intact.
    saved[sp + 0xb8] += 8;
    if (valid()) throw std::runtime_error("detached rebind selector frame");
    saved[sp + 0xb8] -= 8;
    for (auto& [address, value] : saved) {
        ++value;
        if (valid()) throw std::runtime_error("changed context owner accepted");
        --value;
    }
    if (site.matches(sp + 0x30, surface, dcb, word) ||
        site.matches(sp, surface, dcb + 8, word) || site.matches(sp, {}, dcb, word))
        throw std::runtime_error("crossed context caller");
    for (auto member : {&NestedContext::sp, &NestedContext::resume, &NestedContext::state}) {
        auto changed = site;
        ++(changed.*member);
        if (changed.matches(sp, surface, dcb, word))
            throw std::runtime_error("changed nested context profile");
    }
    // The matching stack copies alone do not establish ownership.
    // Repoint both copies while leaving the selector table unchanged.
    auto shifted = surface;
    shifted.storage += 32;
    saved[sp + 0xd8] = saved[sp + 0x108] = shifted.storage;
    saved[shifted.storage + 0xdf0] = site.state + 16;
    if (site.matches(sp, shifted, dcb, word))
        throw std::runtime_error("nested state does not belong to selector");
    shifted.storage = UINT64_MAX - 0xdef;
    saved[sp + 0xd8] = saved[sp + 0x108] = shifted.storage;
    if (site.matches(sp, shifted, dcb, word))
        throw std::runtime_error("wrapped context storage");
    auto wrapped = site;
    wrapped.sp = UINT64_MAX - 0x100;
    if (wrapped.matches(wrapped.sp, surface, dcb, word))
        throw std::runtime_error("wrapped context frame");
}

inline void test_agc_pair() {
    test_pending_context();
    test_nested_context();
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    constexpr uint64_t value = layout + 16380;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    std::array<uint8_t, 8> pair{1, 2, 3, 4, 5, 6, 7, 0x88};
    engine->write(layout, std::span(pair).first(4));
    engine->write(value, std::span(pair).last(4));
    engine->write(source, pair);
    auto valid = [&](bool byte_value, bool copied) {
        return runtime::valid_context_pair(*engine, layout, byte_value ? value + 3 : value,
                                           byte_value, source, table, copied);
    };
    if (valid(false, false)) throw std::runtime_error("CPU-only context table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false, false) || valid(false, true) ||
        runtime::valid_context_pair(*engine, value + 1, value, false, source, table, false) ||
        runtime::valid_context_pair(*engine, layout, value + 1, false, source, table, false) ||
        runtime::valid_context_pair(*engine, layout, value, false, source + 16380, table, false) ||
        runtime::valid_context_pair(*engine, layout, value, false, source, table + 16380, false))
        throw std::runtime_error("invalid context pair range checks");
    for (bool byte_value : {false, true}) {
        if (byte_value) {
            pair = {1, 2, 3, 4, 0x88, 0, 0, 0};
            engine->write(source, pair);
        }
        if (!valid(byte_value, false) || valid(byte_value, true))
            throw std::runtime_error("invalid context pair before copy");
        services::guest_memcpy(engine->memory(), table, source, pair.size());
        if (!valid(byte_value, true)) throw std::runtime_error("valid context pair rejected");
        for (size_t i = 0; i < pair.size(); ++i) {
            pair[i] ^= 1;
            engine->write(table, pair);
            if (valid(byte_value, true)) throw std::runtime_error("changed context copy accepted");
            engine->write(source, pair);
            if (valid(byte_value, false) || valid(byte_value, true))
                throw std::runtime_error("changed context source accepted");
            pair[i] ^= 1;
            engine->write(source, pair);
            engine->write(table, pair);
        }
    }
}
