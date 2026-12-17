#pragma once
#include "runtime/agc_builder.hpp"
#include "runtime/agc_context_rejection.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "runtime/agc_direct.hpp"
#include "runtime/agc_pair.hpp"
#include "runtime/native_startup.hpp"
#include "runtime/agc_compute_guard.hpp"

#include <map>

inline void check_post_draw_list(uint32_t header) {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t dcb = 0x100000, base = 0x120000, page = 16384;
    constexpr uint64_t table = base + page - 4096;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    std::array<uint64_t, 7> state{base, base + page, base + 32, table, 0, 0, 0};
    put(dcb, state);
    indirect::Packet original{header, uint32_t(table), 0, 0x80000000, 241};
    put(base, original);
    constexpr uint64_t next = table + 241 * 8;
    const cpu::Registers args{.rdi = dcb, .rsi = next};
    RegisterList list{base, table, 241, 0};
    auto reject = [&](RegisterList candidate, cpu::Registers r) {
        try {
            candidate.restart(*engine, r, header, state[2]);
        } catch (const std::runtime_error&) {
            std::array<uint8_t, sizeof(state)> bytes{};
            engine->read(dcb, bytes);
            if (bytes != std::bit_cast<decltype(bytes)>(state))
                throw std::runtime_error("rejected register restart moved cursor");
            return;
        }
        throw std::runtime_error("invalid register restart accepted");
    };
    reject(list, args);
    list.drawn = true;
    constexpr std::array<uint32_t, 3> draw{0xc0012d00, 6, 2};
    put(base + 20, draw);
    for (auto cursor : {base, base + 20, base + 36}) {
        state[2] = cursor;
        put(dcb, state);
        const auto prior = list;
        try {
            list.restart(*engine, args, header, base + 32);
        } catch (const std::runtime_error&) {
            std::array<uint8_t, sizeof(state)> buffer{};
            std::array<uint8_t, sizeof(draw)> after{};
            engine->read(dcb, buffer);
            engine->read(base + 20, after);
            if (buffer != std::bit_cast<decltype(buffer)>(state) ||
                after != std::bit_cast<decltype(after)>(draw) ||
                list.packet != prior.packet || list.table != prior.table ||
                list.count != prior.count || list.pending != prior.pending ||
                list.drawn != prior.drawn || list.capacity != prior.capacity)
                throw std::runtime_error("rejected restart changed list, draw or cursor");
            indirect::verify_list(*engine, base, header, table, 241);
            continue;
        }
        throw std::runtime_error("moved register restart accepted");
    }
    state[2] = base + 32;
    put(dcb, state);
    auto wrong = args;
    wrong.rdx = 1;
    reject(list, wrong);
    for (auto address : {next - 8, next + 8, table, table + 4096}) {
        wrong = args;
        wrong.rsi = address;
        reject(list, wrong);
    }
    auto busy = list;
    busy.pending = 1;
    reject(busy, args);
    ++original[4];
    put(base, original);
    reject(list, args);
    --original[4];
    put(base, original);
    if (list.restart(*engine, args, header, base + 32) != base + 32 || list.count || list.pending ||
        list.packet != base + 32 || list.table != next || list.capacity != 271 || list.drawn)
        throw std::runtime_error("wrong restarted register range");
    indirect::verify_list(*engine, base, header, table, 241);
    indirect::verify_list(*engine, list.packet, header, next, 0);
    state[2] += 20;
    reject(list, args);
    list.count = list.capacity;
    list.drawn = true;
    put(list.packet + 16, uint32_t(list.count));
    wrong = args;
    wrong.rsi = table + 4096;
    reject(list, wrong);
}

inline void test_sampled_interpolants() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x400000, top = base + 4 * 1024 * 1024, dcb = 0x180000;
    constexpr uint64_t page = top - 5 * 4096 - 4 * 512, tail = page - 512;
    constexpr uint64_t table = page + 35 * 8, cursor = base + 256;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 7>{base, top, cursor, tail, 0, 0, 0});
    put(base, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000, 59});
    put(cursor - 20, indirect::Packet{indirect::sh, uint32_t(top - 8192), 0, 0x80000000, 6});
    RegisterList cx{base, table, 59, 0, 477};
    InterpolantPage snapshot{};
    if (snapshot.publish(*engine, cx, cursor, page) ||
        snapshot.publish(*engine, cx, cursor, tail, InterpolantPage::Layout::sampled))
        throw std::runtime_error("sampled bind accepted a fresh page");
    for (auto field : {&RegisterList::pending, &RegisterList::capacity, &RegisterList::count,
                       &RegisterList::table}) {
        auto changed = cx;
        ++(changed.*field);
        if (snapshot.publish(*engine, changed, cursor, page, InterpolantPage::Layout::sampled))
            throw std::runtime_error("wrong sampled bind prefix");
    }
    if (!snapshot.publish(*engine, cx, cursor, page, InterpolantPage::Layout::sampled) || snapshot.table != tail)
        throw std::runtime_error("sampled interpolant append rejected");
    auto valid = [&](bool reserved) {
        return snapshot.matches(*engine, cx, dcb, base, cursor + (reserved ? 72 : 0), reserved);
    };
    if (!valid(false) || valid(true)) throw std::runtime_error("sampled phase mismatch");
    for (auto address : {table, table + 27 * 8 - 1, table + 27 * 8, table + 59 * 8 - 1,
                         dcb + 16, dcb + 24}) {
        put(address, uint8_t{1});
        if (valid(false)) throw std::runtime_error("changed sampled register state");
        put(address, uint8_t{0});
    }
    put(table - 1, uint8_t{1});
    put(table + 59 * 8, uint8_t{1});
    if (!valid(false)) throw std::runtime_error("unrelated register data rejected");
    PixelCursor writer{cursor, tail};
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 16};
    if (writer.reserve(*engine, args, base, 16) != cursor || !valid(true) || valid(false))
        throw std::runtime_error("wrong sampled writer extent");
    put(base + 32, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000, 59});
    cx.packet = base + 32;
    if (valid(true)) throw std::runtime_error("substituted sampled CX packet");
    cx.packet = base;
    if (!valid(true)) throw std::runtime_error("restored sampled CX rejected");
    indirect::verify_list(*engine, cursor - 20, indirect::sh, top - 8192, 6);
}

inline void test_static_interpolants() {
    using namespace ps5;
    using namespace ps5::runtime;
    using Layout = InterpolantPage::Layout;
    constexpr uint64_t base = 0x400000, top = base + 4 * 1024 * 1024, dcb = 0x180000;
    constexpr auto page = top - 0x8400, shader = top - 8192 + 144 * 8;
    constexpr auto packet = base + 0x1000, cursor = packet + 40;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 7>{base, top, cursor, page, 0, 0, 0});
    put(packet, indirect::Packet{indirect::sh, uint32_t(shader), 0, 0x80000000, 6});
    put(packet + 20, indirect::Packet{indirect::cx, uint32_t(page), 0, 0x80000000, 32});
    RegisterList cx{packet + 20, page, 32, 0, 512};
    RegisterList sh{packet, shader, 6, 0, 368};
    InterpolantPage saved{};
    auto publish = [&](const auto& list) {
        return saved.publish(*engine, cx, cursor, page, Layout::after_static, &list);
    };
    if (saved.publish(*engine, cx, cursor, page, Layout::after_static))
        throw std::runtime_error("static mapping missing shader");
    for (auto field : {&RegisterList::packet, &RegisterList::table, &RegisterList::pending,
                       &RegisterList::capacity, &RegisterList::count}) {
        auto changed = sh;
        ++(changed.*field);
        if (publish(changed)) throw std::runtime_error("changed static shader extent");
    }
    auto shifted = sh;
    ++shifted.capacity;
    shifted.table -= 8;
    put(packet, indirect::Packet{indirect::sh, uint32_t(shifted.table), 0, 0x80000000, 6});
    if (publish(shifted)) throw std::runtime_error("substituted static SH range");
    put(packet, indirect::Packet{indirect::sh, uint32_t(shader), 0, 0x80000000, 6});
    if (!publish(sh)) throw std::runtime_error("static interpolants rejected");
    auto matches = [&](uint64_t at, bool reserved) {
        return saved.matches(*engine, cx, dcb, base, at, reserved, &sh);
    };
    if (!matches(cursor, false) || matches(cursor, true))
        throw std::runtime_error("static mapping cursor rejected");
    for (auto address : {page, page + 255, shader, shader + 47}) {
        put(address, uint8_t{1});
        if (matches(cursor, false)) throw std::runtime_error("changed static mapping accepted");
        put(address, uint8_t{0});
    }
    const auto end = cursor + (InterpolantPage::extent(Layout::after_static).payload_words + 2) * 4;
    put(shader - 1, uint8_t{1});
    put(shader + 48, uint8_t{1});
    put(page + 256, uint8_t{1});
    if (!matches(cursor, false)) throw std::runtime_error("static snapshot exceeded active extent");
    PixelCursor writer{cursor, page};
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 20};
    if (writer.reserve(*engine, args, base, 20) != cursor || writer.end != end)
        throw std::runtime_error("wrong static reservation size");
    for (auto address : {page + 255, shader + 47}) {
        put(address, uint8_t{1});
        if (matches(end, true)) throw std::runtime_error("changed static lookup accepted");
        put(address, uint8_t{0});
    }
    if (!matches(end, true) || matches(end, false) || matches(end - 4, true))
        throw std::runtime_error("static writer cursor mismatch");
    put(dcb + 24, page + 512);
    if (matches(end, true)) throw std::runtime_error("changed static allocation accepted");
}

inline void test_continued_interpolants() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x100400000, top = base + 4 * 1024 * 1024, dcb = 0x180000;
    constexpr auto page = top - 0x8400, tail = page - 512, cursor = base + 0x1000;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    RegisterList prior_cx{base + 20, page, 35, 0, 512, true};
    RegisterList prior_sh{base, top - 8192 + 144 * 8, 6, 0, 368, true};
    RegisterList cx{base + 0x100, page + 35 * 8, 59, 0, 477};
    RegisterList sh{cursor - 20, prior_sh.table + 6 * 8, 6, 0, 362};
    auto install = [&](const RegisterList& list, uint32_t type) {
        put(list.packet, indirect::Packet{type, uint32_t(list.table), uint32_t(list.table >> 32),
                                          0x80000000, uint32_t(list.count)});
    };
    install(cx, indirect::cx);
    install(sh, indirect::sh);
    put(dcb, std::array<uint64_t, 7>{base, top, cursor, tail});
    InterpolantPage saved;
    auto publish = [&] {
        return saved.publish_continuation(*engine, cx, sh, cursor, page, tail, prior_cx, prior_sh);
    };
    for (auto* list : {&prior_cx, &prior_sh, &cx, &sh}) {
        for (auto field : {&RegisterList::table, &RegisterList::pending, &RegisterList::capacity}) {
            ++(list->*field);
            if (publish()) throw std::runtime_error("shifted register continuation");
            --(list->*field);
        }
        list->drawn = !list->drawn;
        if (publish()) throw std::runtime_error("wrong register publication phase");
        list->drawn = !list->drawn;
    }
    if (!publish() || publish() || saved.accepts_payload(12) || saved.accepts_payload(0x100000014ull))
        throw std::runtime_error("wrong continuation publication");
    auto matches = [&](uint64_t at, bool reserved) {
        return saved.matches(*engine, cx, dcb, base, at, reserved, &sh);
    };
    for (auto words : {16u, 20u, 28u, 30u}) {
        put(dcb + 16, cursor);
        if (!matches(cursor, false) || matches(cursor, true) || !saved.accepts_payload(words))
            throw std::runtime_error("invalid continuation before reservation");
        PixelCursor writer{cursor, tail};
        writer.reserve(*engine, {.rdi=dcb, .rsi=12, .rcx=words}, base, words);
        if (!matches(writer.end, true)) throw std::runtime_error("rejected continued writer");
        for (auto at : {cursor, cursor + 4, cx.table, cx.table + cx.count * 8 - 1,
                        sh.table, sh.table + sh.count * 8 - 1, dcb + 16, dcb + 24}) {
            std::array<uint8_t, 1> old{};
            engine->read(at, old);
            put(at, uint8_t(old[0] ^ 1));
            if (matches(writer.end, true)) throw std::runtime_error("changed continued writer");
            put(at, old);
        }
        for (auto* list : {&cx, &sh}) {
            for (auto field : {&RegisterList::packet, &RegisterList::table, &RegisterList::count,
                               &RegisterList::capacity, &RegisterList::pending}) {
                ++(list->*field);
                if (matches(writer.end, true)) throw std::runtime_error("substituted continued list");
                --(list->*field);
            }
            put(list->table + list->count * 8, uint8_t{1});
        }
        if (!matches(writer.end, true)) throw std::runtime_error("continued range exceeds active pairs");
    }
}

inline void test_post_clear_interpolants() {
    test_continued_interpolants();
    test_static_interpolants();
    using namespace ps5;
    using namespace ps5::runtime;
    using Layout = InterpolantPage::Layout;
    constexpr uint64_t base = 0x400000, top = base + 4 * 1024 * 1024, dcb = 0x180000;
    constexpr uint64_t page = top - 0x5800, tail = top - 0x7200;
    constexpr uint64_t table = page + 268 * 8, cursor = base + 0x1000;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 7>{base, top, cursor, tail, 0, 0, 0});
    put(base, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000, 207});
    RegisterList cx{base, table, 207, 0, 244};
    constexpr uint64_t shader = top - 8192 + 64;
    put(base + 20, indirect::Packet{indirect::sh, uint32_t(shader), 0, 0x80000000, 18});
    RegisterList sh{base + 20, shader, 18, 0, 504};
    InterpolantPage snapshot{};
    if (snapshot.publish(*engine, cx, cursor, page, Layout::post_clear) ||
        snapshot.publish(*engine, cx, base + 36, page, Layout::post_clear, &sh) ||
        snapshot.publish(*engine, cx, tail + 4, page, Layout::post_clear, &sh))
        throw std::runtime_error("missing or truncated post-clear shader accepted");
    for (auto field : {&RegisterList::packet, &RegisterList::table, &RegisterList::pending,
                       &RegisterList::capacity, &RegisterList::count}) {
        auto changed = sh;
        ++(changed.*field);
        if (snapshot.publish(*engine, cx, cursor, page, Layout::post_clear, &changed))
            throw std::runtime_error("wrong post-clear shader extent");
    }
    if (snapshot.publish(*engine, cx, cursor, page, Layout::fresh) ||
        snapshot.publish(*engine, cx, cursor, page, Layout::sampled) ||
        snapshot.publish(*engine, cx, cursor, tail, Layout::post_clear, &sh) ||
        snapshot.publish(*engine, cx, cursor, 512, Layout::post_clear, &sh))
        throw std::runtime_error("wrong post-clear layout accepted");
    for (auto field : {&RegisterList::pending, &RegisterList::capacity, &RegisterList::count,
                       &RegisterList::table}) {
        auto changed = cx;
        ++(changed.*field);
        if (snapshot.publish(*engine, changed, cursor, page, Layout::post_clear, &sh))
            throw std::runtime_error("wrong post-clear register extent");
    }
    if (!snapshot.publish(*engine, cx, cursor, page, Layout::post_clear, &sh) || snapshot.table != tail)
        throw std::runtime_error("post-clear interpolants rejected");
    auto valid = [&](bool reserved) {
        return snapshot.matches(*engine, cx, dcb, base, cursor + (reserved ? 88 : 0), reserved, &sh);
    };
    if (!valid(false) || valid(true)) throw std::runtime_error("wrong post-clear reservation phase");
    for (auto index : {0, 163, 164, 165, 166, 174, 175, 206}) {
        auto address = table + 8 * index + 7;
        put(address, uint8_t{1});
        if (valid(false)) throw std::runtime_error("mutated post-clear interpolant list");
        put(address, uint8_t{0});
    }
    for (auto at : {shader, shader + 18 * 8 - 1}) {
        put(at, uint8_t{1});
        if (valid(false)) throw std::runtime_error("changed post-clear shader accepted");
        put(at, uint8_t{0});
    }
    put(shader - 1, uint8_t{1});
    put(shader + 18 * 8, uint8_t{1});
    put(dcb + 24, tail + 512);
    if (valid(false)) throw std::runtime_error("old descriptor slot after clear");
    put(dcb + 24, tail);
    put(table - 1, uint8_t{1});
    put(table + 207 * 8, uint8_t{1});
    if (!valid(false)) throw std::runtime_error("post-clear list escaped its own extent");
    PixelCursor writer{cursor, tail};
    const cpu::Registers args{.rdi = dcb, .rsi = 12, .rcx = 20};
    if (writer.reserve(*engine, args, base, 20) != cursor || !valid(true) || valid(false))
        throw std::runtime_error("post-clear writer lost the register list");
    put(shader + 8, uint8_t{1});
    if (valid(true)) throw std::runtime_error("substituted shader during pixel lookup");
    put(shader + 8, uint8_t{0});
    put(table + 206 * 8, uint8_t{1});
    if (valid(true)) throw std::runtime_error("substituted final interpolant during pixel lookup");
    put(table + 206 * 8, uint8_t{0});
    if (!valid(true)) throw std::runtime_error("restored pixel lookup rejected");
}

inline void test_interpolant_relocation() {
    test_post_clear_interpolants();
    test_sampled_interpolants();
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x200000, dcb = 0x100000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t table = top - 3 * 4096 - 3 * 512 - 54 * 8, end = base + 64;
    constexpr uint64_t slot = top - 4 * 4096 - 4 * 512, page = slot - 4096;
    auto engine = cpu::unicorn();
    engine->map(dcb, 16384, 6);
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 7>{base, top, end, slot, 0, 0, 0});
    put(base, indirect::Packet{indirect::cx, uint32_t(table), 0, 0x80000000, 27});
    RegisterList list{base, table, 27, 0, 54};
    const cpu::Registers args{.rdi = dcb, .rsi = table + 27 * 8};
    const auto kind = ListSplit::interpolants;
    for (auto wrong : {ListSplit::none, ListSplit::surface}) {
        try {
            list.restart(*engine, args, indirect::cx, end, wrong);
            throw std::logic_error("wrong list split caller");
        } catch (const std::runtime_error&) {}
    }
    for (auto field : {&RegisterList::capacity, &RegisterList::count, &RegisterList::pending}) {
        auto bad = list;
        ++(bad.*field);
        try {
            bad.restart(*engine, args, indirect::cx, end, kind);
            throw std::logic_error("changed interpolant list accepted");
        } catch (const std::runtime_error&) {}
    }
    if (list.restart(*engine, args, indirect::cx, end, kind) != end ||
        list.count || list.capacity != 27 || list.table != args.rsi)
        throw std::runtime_error("wrong remaining interpolant range");
    const cpu::Registers patch{.rdi = end, .rsi = page};
    put(dcb + 24, page);
    for (auto tail : {page - 8, page + 8, slot}) {
        try {
            list.relocate_surface(*engine, patch, top, tail, end + 20, kind);
            throw std::logic_error("wrong interpolant page accepted");
        } catch (const std::runtime_error&) {}
        indirect::verify_list(*engine, end, indirect::cx, args.rsi, 0);
    }
    list.relocate_surface(*engine, patch, top, page, end + 20, kind);
    if (list.capacity != 512 || list.table != page) throw std::runtime_error("wrong new CX page");
    indirect::verify_list(*engine, base, indirect::cx, table, 27);
    indirect::verify_list(*engine, end, indirect::cx, page, 0);

    // Before the add, a copied table is still private to the producer.
    std::array<uint8_t, 256> pairs{};
    for (size_t i = 0; i < pairs.size(); ++i) pairs[i] = uint8_t(i);
    engine->write(page, pairs);
    InterpolantPage saved{};
    constexpr uint64_t cursor = end + sizeof(indirect::Packet);
    if (saved.publish(*engine, list, cursor, page))
        throw std::runtime_error("empty interpolant packet published");
    if (agc_cx_add(*engine, {.rdi = end, .rsi = 32}))
        throw std::runtime_error("interpolant add failed");
    list.count = 32;
    for (auto field : {&RegisterList::packet, &RegisterList::capacity, &RegisterList::pending,
                       &RegisterList::table, &RegisterList::count}) {
        auto wrong = list;
        ++(wrong.*field);
        if (saved.publish(*engine, wrong, cursor, page))
            throw std::runtime_error("unowned interpolant page published");
    }
    if (!saved.publish(*engine, list, cursor, page) || saved.publish(*engine, list, cursor, page))
        throw std::runtime_error("wrong interpolant publication count");
    auto matches = [&](bool reserved) {
        return saved.matches(*engine, list, dcb, base, cursor + (reserved ? 72 : 0), reserved);
    };
    if (!matches(false) || matches(true))
        throw std::runtime_error("unreserved pixel packet accepted");
    if (saved.matches(*engine, list, dcb, base, cursor, true) ||
        saved.matches(*engine, list, dcb, base, cursor + 72, false))
        throw std::runtime_error("cursor substituted between writer phases");
    PixelCursor writer{cursor, page};
    const cpu::Registers reserve{.rdi = dcb, .rsi = 12, .rcx = 16};
    if (writer.reserve(*engine, reserve, base, 16) != cursor || writer.end != cursor + 72 ||
        matches(false) || !matches(true))
        throw std::runtime_error("wrong nested pixel packet extent");
    for (auto at : {page, page + 127, page + 255, dcb + 16, dcb + 24}) {
        std::array<uint8_t, 1> byte{};
        engine->read(at, byte);
        put(at, uint8_t(byte[0] ^ 4));
        if (matches(true)) throw std::runtime_error("changed interpolant owner accepted");
        engine->write(at, byte);
    }
    put(end + 16, uint32_t{31});
    try {
        matches(true);
        throw std::logic_error("changed interpolant packet accepted");
    } catch (const std::runtime_error&) {}
    put(end + 16, uint32_t{32});
    if (!matches(true)) throw std::runtime_error("restored interpolant page rejected");
    indirect::verify_list(*engine, base, indirect::cx, table, 27);
}

inline void test_surface_relocation() {
    test_interpolant_relocation();
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t base = 0x120000, top = base + 4 * 1024 * 1024;
    constexpr uint64_t packet = base + 64, old = top - 48;
    constexpr uint64_t down = top - 3 * 4096 - 3 * 512 - 4096;
    auto engine = cpu::unicorn();
    engine->map(base, top - base, 6);
    engine->protect_data(base, top - base, 6);
    auto put = [&](uint64_t at, const auto& value) {
        engine->write(at, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    const indirect::Packet empty{indirect::cx, uint32_t(old), 0, 0x80000000, 0};
    put(packet, empty);
    put(packet + 20, empty);
    RegisterList list{packet, old, 0, 0, 6};
    const cpu::Registers args{.rdi = packet, .rsi = down};
    auto patch = [&](RegisterList& candidate, const cpu::Registers& r, uint64_t tail) {
        return candidate.relocate_surface(*engine, r, top, tail, packet + 20);
    };
    auto reject = [&](RegisterList candidate, cpu::Registers r, uint64_t tail = down) {
        const auto before = candidate;
        std::array<uint8_t, 40> bytes{}, after{};
        engine->read(packet, bytes);
        try {
            patch(candidate, r, tail);
        } catch (const std::runtime_error&) {
            engine->read(packet, after);
            if (bytes != after || candidate.table != before.table || candidate.capacity != before.capacity)
                throw std::runtime_error("failed relocation mutated list");
            return;
        }
        throw std::runtime_error("unchecked surface relocation");
    };
    auto moved = args;
    moved.rdi += 20;
    reject(list, moved);
    moved = args;
    moved.rsi += 8;
    reject(list, moved);
    reject(list, moved, down + 8);
    reject(list, args, down - 8);
    auto bad = list;
    bad.pending = 1;
    reject(bad, args);
    bad = list;
    bad.drawn = true;
    reject(bad, args);
    bad = list;
    bad.capacity = 7;
    reject(bad, args);
    for (uint64_t cursor : {packet, packet + 24}) {
        try {
            list.relocate_surface(*engine, args, top, down, cursor);
            throw std::logic_error("moved cursor accepted");
        } catch (const std::runtime_error&) {
            indirect::verify_list(*engine, packet, indirect::cx, old, 0);
        }
    }
    put(packet + 16, 1u);
    reject(list, args);
    put(packet, empty);
    put(packet + 4, uint32_t(old - 8));
    reject(list, args);
    put(packet, empty);
    constexpr uint64_t dcb = 0x100000, up = packet + sizeof(indirect::Packet);
    engine->map(dcb, 16384, 6);
    put(dcb, std::array<uint64_t, 7>{base, top, up, down});
    SurfaceSyncCursor sync;
    auto can_sync = [&] {
        return list.surface_committed(*engine, dcb, base, up, sync);
    };
    if (can_sync()) throw std::runtime_error("sync before relocation");
    if (patch(list, args, down) || list.capacity != 512 || list.table != down || list.packet != packet)
        throw std::runtime_error("surface table not relocated");
    indirect::verify_list(*engine, packet, indirect::cx, down, 0);
    reject(list, args);

    if (can_sync()) throw std::runtime_error("sync before surface copy");
    for (bool add : {false, true}) {
        list.pending = add ? 16 : 0;
        if (can_sync()) throw std::runtime_error("sync before surface count");
        auto upload = [&] {
            if (!valid_command_buffer(*engine, dcb, base, up, false, list.table)) return false;
            if (add) indirect::add(*engine, {.rdi = packet, .rsi = 16}, indirect::cx);
            else put(down, uint64_t{17});
            return true;
        };
        put(dcb + 24, down + 4096);
        if (upload()) throw std::runtime_error("abandoned surface allocation accepted");
        indirect::verify_list(*engine, packet, indirect::cx, down, 0);
        put(dcb + 24, down);
        put(dcb + 16, up + 4);
        if (upload()) throw std::runtime_error("moved surface cursor accepted");
        indirect::verify_list(*engine, packet, indirect::cx, down, 0);
        put(dcb + 16, up);
        if (!upload()) throw std::runtime_error("stable surface allocation rejected");
    }
    list.count = 16;
    list.pending = 0;
    if (!can_sync()) throw std::runtime_error("committed surface rejected");
    auto write_event = [&](uint64_t type) {
        if (!can_sync()) return false;
        agc_event_write(*engine, {.rdi = dcb, .rsi = type});
        sync.event_written();
        return true;
    };
    auto reject_event = [&](uint64_t cursor, uint64_t type) {
        put(dcb + 16, cursor);
        std::array<uint8_t, 40> before{}, after{};
        std::array<uint8_t, 8> actual{};
        engine->read(packet, before);
        if (write_event(type)) throw std::runtime_error("moved surface sync cursor accepted");
        engine->read(packet, after);
        engine->read(dcb + 16, actual);
        if (before != after || std::bit_cast<uint64_t>(actual) != cursor)
            throw std::runtime_error("rejected event modified surface packet or cursor");
    };
    reject_event(packet, 16);
    reject_event(up + 4, 16);
    put(dcb + 16, up);
    if (!write_event(16)) throw std::runtime_error("first surface event rejected");
    reject_event(up, 46);
    put(dcb + 16, up + 8);
    if (!write_event(46) || !can_sync()) throw std::runtime_error("second surface event rejected");
    sync.scratch_copied();
    if (can_sync()) throw std::runtime_error("missing scratch advance accepted");
    put(dcb + 16, up + 16 + sizeof(scratch_words));
    if (!can_sync()) throw std::runtime_error("scratch advance rejected");
    sync.acquired(true);
    if (can_sync()) throw std::runtime_error("rewind before global acquire accepted");
    put(dcb + 16, up + 16 + sizeof(scratch_words) + 32);
    if (!can_sync()) throw std::runtime_error("range acquire rejected");
    sync.acquired(false);
    if (!sync.matches(*engine, dcb, base, up + 16 + sizeof(scratch_words) + 32, down))
        throw std::runtime_error("sync cursor leaked into next pass");
    indirect::verify_list(*engine, packet, indirect::cx, down, 16);
}

inline void test_surface_split() {
    using namespace ps5;
    using namespace ps5::runtime;
    constexpr uint64_t dcb = 0x100000, base = 0x120000, page = 16384;
    constexpr uint64_t table = base + page - 800, end = base + 64;
    auto engine = cpu::unicorn();
    engine->map(dcb, page, 6);
    engine->map(base, page, 6);
    engine->protect_data(base, page, 6);
    auto put = [&](uint64_t address, const auto& value) {
        engine->write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value));
    };
    put(dcb, std::array<uint64_t, 7>{base, base + page, end, base + page - 4096, 0, 0, 0});
    const indirect::Packet packet{indirect::cx, uint32_t(table), 0, 0x80000000, 94};
    put(base, packet);
    RegisterList list{base, table, 94, 0, 100};
    const cpu::Registers args{.rdi = dcb, .rsi = table + 94 * 8};
    auto split = [&](RegisterList& target, const cpu::Registers& r) {
        return target.restart(*engine, r, indirect::cx, end, ListSplit::surface);
    };
    auto reject = [&](RegisterList candidate, cpu::Registers r) {
        std::array<uint8_t, 96> before{}, after{};
        std::array<uint8_t, 8> cursor{}, checked{};
        engine->read(base, before);
        engine->read(dcb + 16, cursor);
        const auto prior = candidate;
        try {
            split(candidate, r);
        } catch (const std::runtime_error&) {
            engine->read(base, after);
            engine->read(dcb + 16, checked);
            if (before != after || cursor != checked || prior.table != candidate.table ||
                prior.packet != candidate.packet || prior.capacity != candidate.capacity ||
                prior.count != candidate.count || prior.pending != candidate.pending)
                throw std::runtime_error("failed surface split changed commands");
            return;
        }
        throw std::runtime_error("invalid surface split accepted");
    };
    auto bad = list;
    bad.drawn = true;
    reject(bad, args);
    bad = list;
    bad.pending = 1;
    reject(bad, args);
    bad = list;
    bad.capacity = 110;
    reject(bad, args);
    auto moved = args;
    moved.rsi -= 8;
    reject(list, moved);
    put(dcb + 16, base);
    reject(list, args);
    put(dcb + 16, end);
    if (split(list, args) != end || list.count || list.pending || list.drawn ||
        list.packet != end || list.table != args.rsi || list.capacity != 6)
        throw std::runtime_error("bad surface split");
    indirect::verify_list(*engine, base, indirect::cx, table, 94);
    indirect::verify_list(*engine, end, indirect::cx, args.rsi, 0);
    reject(list, args);
}

inline void test_sampler_restore() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x150000, owner = 0x160000, slot = 0x6e0;
    constexpr uint64_t dcb = 0x170000, target = 0x180000;
    constexpr SamplerRestore site{sp, 0x200000, 0x210000};
    constexpr PostDrawContext lines{sp + 0x40, 0x220000, 0x230000, 0x28};
    std::map<uint64_t, uint64_t> saved{
        {owner + 0xe50, lines.state},
        {owner + slot, target}, {sp + 0xa0, dcb}, {sp + 0xa8, target},
        {sp + 0xb8, target}, {sp + 0xc8, sp + 0xf8}, {sp + 0xe0, lines.state},
        {sp + 0xe8, target}, {sp + 0xf8, sp + 0x128}, {sp + 0x100, site.wrapper},
        {sp + 0x110, target}, {sp + 0x128, sp + 0x198}, {sp + 0x130, site.resume}};
    auto word = [&](uint64_t address) { return saved.at(address); };
    auto valid = [&](const SamplerRestore& caller, const PostDrawContext& state) {
        return caller.matches(sp, dcb, owner, slot, target, state, word);
    };
    if (!valid(site, lines)) throw std::runtime_error("sampler restore rejected");
    for (auto& [_, value] : saved) {
        ++value;
        if (valid(site, lines)) throw std::runtime_error("changed sampler frame accepted");
        --value;
    }
    // The later acquire uses the same wrapper but a different outer
    // continuation, selector and sampled target.
    constexpr SamplerRestore pixel{sp, site.wrapper, site.resume + 32, 0x31};
    constexpr PostDrawContext selected{sp + 0x40, lines.resume + 32, lines.state + 128, 0x31};
    constexpr uint64_t source = target + 256;
    auto next = saved;
    next[owner + 0xf70] = next[sp + 0xe0] = selected.state;
    next[sp + 0x130] = pixel.resume;
    next[owner + 0x6d0] = next[sp + 0xa8] = next[sp + 0xb8] = source;
    next[sp + 0xe8] = next[sp + 0x110] = source;
    auto pixel_valid = [&](const SamplerRestore& caller, const PostDrawContext& context) {
        return caller.matches(sp, dcb, owner, 0x6d0, source, context,
                              [&](auto address) { return next.at(address); });
    };
    if (!pixel_valid(pixel, selected) || pixel_valid(site, selected) || pixel_valid(pixel, lines))
        throw std::runtime_error("wrong pixel sampler caller");
    for (auto address : {owner + 0x6d0, owner + 0xf70, sp + 0x130, sp + 0xe0, sp + 0x110}) {
        ++next[address];
        if (pixel_valid(pixel, selected)) throw std::runtime_error("stale pixel sampler");
        --next[address];
    }
    MainCall main{};
    main.nested_surface.storage = owner;
    main.pixel_follow.context = {sp + 0x40, site.resume + 80, lines.state + 256, 0x32};
    next[owner + 0xf90] = next[sp + 0xe0] = main.pixel_follow.context.state;
    MainCall::SurfacePass* sampled[]{&main.sampler_pass, &main.post_pass, &main.third_draw_passes.back()};
    for (size_t i = 0; i < 3; ++i) {
        main.direct_samplers[i] = {sp, site.wrapper, site.resume + 128 + 16 * i, 0x32};
        sampled[i]->slot = 0x680 + i * 8;
        sampled[i]->target = source + i * 256;
        next[owner + sampled[i]->slot] = sampled[i]->target;
    }
    for (size_t i = 0; i < 3; ++i) {
        next[sp + 0x130] = main.direct_samplers[i].resume;
        for (auto offset : {0xa8, 0xb8, 0xe8, 0x110}) next[sp + offset] = sampled[i]->target;
        auto accepts = [&](size_t index) {
            return main.direct_sampler(index, sp, dcb, [&](auto address) { return next.at(address); });
        };
        if (!accepts(i) || accepts((i + 1) % 3) || accepts(3))
            throw std::runtime_error("direct sampler order");
        for (auto key : {owner + sampled[i]->slot, owner + 0xf90, sp + 0x130, sp + 0xe0}) {
            ++next[key];
            if (accepts(i)) throw std::runtime_error("disconnected direct sampler");
            --next[key];
        }
    }
    auto state = lines;
    state.sp += 8;
    if (valid(site, state)) throw std::runtime_error("unrelated line frame accepted");
    state = lines;
    state.selector = 0x20;
    if (valid(site, state)) throw std::runtime_error("premature triangle restore");
    state = lines;
    state.state += 8;
    if (valid(site, state)) throw std::runtime_error("substituted sampler state accepted");
    for (auto caller : {SamplerRestore{}, SamplerRestore{sp + 8, site.wrapper, site.resume},
                        SamplerRestore{sp, site.wrapper, site.resume + 8},
                        SamplerRestore{sp, site.wrapper + 8, site.resume}}) {
        if (valid(caller, lines)) throw std::runtime_error("crossed sampler caller");
    }
    if (site.matches(sp, dcb, UINT64_MAX - 0xe50, slot, target, lines, word) ||
        site.matches(sp, dcb, UINT64_MAX - slot, slot, target, lines, word) ||
        site.matches(sp, dcb, owner, UINT64_MAX, target, lines, word) ||
        site.matches(sp, dcb, owner, slot, 0, lines, word))
        throw std::runtime_error("invalid sampler target accepted");
    // Even a consistent change to all stack copies must still match
    // the target pinned in the original surface profile.
    for (auto& [_, value] : saved)
        if (value == target) value += 8;
    if (valid(site, lines)) throw std::runtime_error("substituted sampler target accepted");
}

inline void test_sampled_owner() {
    using namespace ps5::runtime;
    MainCall main{};
    constexpr uint64_t owner = 0x180000, slot = owner + 0x6e8, original = 0x400000;
    main.next_state.slot = 0x6e8;
    main.next_state.target = original;
    main.direct_surface = {0x100008, 0x200010, 0x200020, 0x300000, owner};
    main.sampled_surface = {0x100008, 0x200010, 0x200030, original, owner};
    main.nested_surface.parent_resume = 0x200040;
    uint64_t live_target = original;
    auto word = [&](uint64_t a) { return a == slot ? live_target : uint64_t{}; };
    auto valid = [&] { return main.sampled_owner(&main.direct_surface, word); };
    if (!valid()) throw std::runtime_error("sampled owner missing at acquire");
    live_target += 8;
    if (valid()) throw std::runtime_error("changed target before CX copy");
    live_target = original;
    if (!valid()) throw std::runtime_error("sampled owner missing at copy");
    live_target += 8;
    if (valid()) throw std::runtime_error("changed target before CX add");
    live_target = original;
    auto copy = main.direct_surface;
    if (!valid() || main.sampled_owner(&copy, word) || main.sampled_owner(nullptr, word) ||
        main.sampled_owner(&main.sampled_surface, word) || main.sampled_owner(&main.nested_surface, word))
        throw std::runtime_error("wrong sampled target predecessor");
    auto& next = main.sampled_surface;
    for (auto field : {&next.sp, &next.resume, &next.storage, &next.target, &main.next_state.target,
                       &main.next_state.slot, &main.direct_surface.storage, &main.direct_surface.sp}) {
        ++*field;
        if (valid()) throw std::runtime_error("changed sampled target profile");
        --*field;
    }
    for (auto resume : {main.nested_surface.parent_resume, main.direct_surface.parent_resume, uint64_t{0}}) {
        next.parent_resume = resume;
        if (valid()) throw std::runtime_error("stale sampled target caller");
    }
    next.parent_resume = 0x200030;
    next.storage = main.direct_surface.storage = UINT64_MAX - 0x6e8;
    if (main.sampled_owner(&main.direct_surface, [](uint64_t) -> uint64_t {
            throw std::runtime_error("wrapped sampled target slot");
        })) throw std::runtime_error("unbounded sampled target owner");
}

inline void test_direct_sample() {
    test_sampled_owner();
    using namespace ps5::runtime;
    MainCall main{};
    constexpr uint64_t sp = 0x100000, dcb = 0x300000, owner = 0x400000, target = 0x500000;
    main.pixel_sampler = {sp, 0x123400, 0x161000, 0x31};
    main.nested_surface.storage = owner;
    main.next_state.target = target;
    main.next_state.slot = 0x6e8;
    main.direct_sample_return = 0x162000;
    std::map<uint64_t, uint64_t> words{
        {owner + main.next_state.slot, target}, {sp + 0xa0, dcb}, {sp + 0xa8, target},
        {sp + 0xb8, target}, {sp + 0xc8, sp + 0xf8}, {sp + 0xe8, target},
        {sp + 0xf8, sp + 0x128}, {sp + 0x100, main.pixel_sampler.wrapper},
        {sp + 0x110, target}, {sp + 0x128, sp + 0x198},
        {sp + 0x130, main.direct_sample_return}, {sp + 0x178, owner}};
    auto word = [&](uint64_t address) {
        return words.contains(address) ? words.at(address) : uint64_t{};
    };
    auto valid = [&] { return main.after_direct_sample(sp, dcb, word); };
    if (!valid() || main.after_direct_sample(sp + 8, dcb, word) ||
        main.after_direct_sample(sp, dcb + 8, word))
        throw std::runtime_error("wrong direct sampler frame");
    for (auto& [address, value] : words) {
        value ^= 8;
        if (valid()) throw std::runtime_error("changed direct sampler link");
        value ^= 8;
    }
    main.direct_sample_return = words[sp + 0x130] = main.pixel_sampler.resume;
    if (valid()) throw std::runtime_error("prior sampler resume accepted");
}

inline void test_final_sync() {
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, bias = 0x400000, dcb = 0x200000, owner = 0x300000;
    constexpr uint32_t last = 10;
    std::map<uint64_t, uint64_t> saved{
        {sp + 0x78, sp + 0xf8}, {sp + 0x80, bias + 0x1cffe},
        {sp + 0xc0, dcb}, {sp + 0xd8, dcb}, {sp + 0xe0, 144ull << 32},
        {sp + 0xe8, 2544}, {sp + 0xf8, sp + 0x168}, {sp + 0x100, bias + 0x262965},
        {sp + 0x118, 0x42b400000000000bull}, {sp + 0x120, 144ull << 32},
        {sp + 0x128, (11ull << 32) | 2544}, {sp + 0x148, owner},
        {sp + 0x150, owner}, {sp + 0x168, sp + 0x1e8},
        {sp + 0x170, bias + 0x263b32}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    auto active = [&](uint32_t i) { return outer_sync_frame(sp, bias, dcb, owner, word, true, i); };
    if (!active(last) || active(last - 1) || active(last + 1) || active(UINT32_MAX) ||
        outer_sync_frame(sp, bias, dcb, owner, word))
        throw std::runtime_error("invalid final viewport selection");
    for (auto& entry : saved) {
        ++entry.second;
        if (active(last)) throw std::runtime_error("changed final viewport frame");
        --entry.second;
    }
    saved[sp + 0x100] = bias + 0x2628fb;
    if (active(last)) throw std::runtime_error("loop return used at exit");
    saved[sp + 0x100] = bias + 0x262965;
    saved[sp + 0xe8] = 2400;
    if (active(last - 1)) throw std::runtime_error("early viewport exit");
    saved[sp + 0xe8] = 2544;

    PlatformCall site{Service::event_write, 1, 2, sp, dcb, 16};
    site.callers = PlatformCall::Callers{sp + 0x78, sp + 0xf8, bias + 0x1cffe, bias + 0x2628fb};
    ps5::cpu::Registers r{};
    r.rbp = sp + 0x78;
    for (auto type : {Service::event_write, Service::acquire}) {
        auto selected = site;
        selected.service = type;
        if (type == Service::acquire) selected.source = 0;
        if (!finish_sync_site(selected, bias) || !selected.callers->matches(r, word) ||
            finish_sync_site(selected, bias) || site.callers->matches(r, word))
            throw std::runtime_error("wrong terminal sync caller");
        auto missing = site;
        missing.callers.reset();
        if (finish_sync_site(missing, bias)) throw std::runtime_error("no terminal caller");
    }
    for (auto type : {Service::scratch, Service::scratch_copy, Service::scratch_patch, Service::acquire}) {
        auto inner = site;
        inner.service = type;
        inner.source = 1;
        inner.callers->parent_resume = bias + 0x1cffe;
        if (!finish_sync_site(inner, bias) || inner.callers->parent_resume != bias + 0x1cffe)
            throw std::runtime_error("patched an inner sync return");
    }
    auto wrong = site;
    wrong.service = Service::copy;
    if (finish_sync_site(wrong, bias)) throw std::runtime_error("unexpected sync service");
    wrong = site;
    wrong.source = 17;
    if (finish_sync_site(wrong, bias)) throw std::runtime_error("unexpected sync event");
    wrong.service = Service::acquire;
    if (finish_sync_site(wrong, bias)) throw std::runtime_error("unexpected acquire kind");
    wrong = site;
    ++wrong.callers->resume;
    if (finish_sync_site(wrong, bias)) throw std::runtime_error("unrelated sync caller");
    wrong = site;
    ++wrong.callers->parent_resume;
    if (finish_sync_site(wrong, bias) || finish_sync_site(site, UINT64_MAX) ||
        finish_sync_site(site, 0))
        throw std::runtime_error("invalid final sync profile");
}

inline void test_stream_sync_frame() {
    using namespace ps5::runtime;
    constexpr uint64_t frame = 0x100008, owner = 0x200000, dcb = 0x300000, bias = 0x400000;
    for (auto step : {StreamStep::first, StreamStep::second, StreamStep::flush, StreamStep::target,
                      StreamStep::viewport, StreamStep::sample, StreamStep::surface}) {
        std::map<uint64_t, uint64_t> saved{
            {frame + 0x178, owner}, {frame + 0x180, owner}, {frame + 0x198, frame + 0x218},
            {frame + 0x1a0, bias + 0x263b32}, {frame + 0x128, frame + 0x198}};
        if (step == StreamStep::first || step == StreamStep::second) {
            const bool first = step == StreamStep::first;
            const auto target = bias + (first ? 0x2d75d9c : 0x2d76134);
            saved[owner + (first ? 0x6a0 : 0x6d8)] = target;
            saved[frame + 0xa0] = dcb;
            saved[frame + 0xa8] = saved[frame + 0xb8] = saved[frame + 0x110] = target;
            saved[frame + 0x118] = first ? 1ull << 32 : 2ull << 32;
            saved[frame + 0x130] = bias + (first ? 0x262cad : 0x262cc8);
        } else {
            saved[owner + 0x6e0] = bias + 0x2d766f4;
            saved[frame + 0x90] = bias + 0x2d7679c;
            if (step == StreamStep::flush) {
                saved[frame + 0x88] = dcb;
                saved[frame + 0x120] = bias + 0x2d766f4;
                saved[frame + 0x130] = bias + 0x262cdd;
            } else {
                saved[frame + 0xa0] = dcb;
                if (step == StreamStep::surface) {
                    saved.erase(frame + 0x90);
                    saved.erase(frame + 0xa0);
                    saved[frame + 0xb8] = frame + 0xd8;
                    saved[frame + 0xc8] = dcb;
                    saved[frame + 0xd0] = bias + 0x2d76b44;
                    saved[frame + 0xd8] = frame + 0x128;
                    saved[frame + 0xe0] = bias + 0x26170e;
                } else if (step == StreamStep::sample) {
                    saved.erase(frame + 0x90);
                    saved[owner + 0x6e8] = saved[frame + 0x58] = saved[frame + 0x68] =
                        saved[frame + 0x98] = saved[frame + 0xc0] = bias + 0x2d7663c;
                    saved[frame + 0x50] = dcb;
                    saved[frame + 0x70] = (6ull << 32) | 180;
                    saved[frame + 0xa0] = dcb | (6ull << 32);
                    saved[frame + 0xa8] = frame + 0xd8;
                    saved[frame + 0xb0] = bias + 0x35ca;
                    saved[frame + 0xd8] = frame + 0x128;
                    saved[frame + 0xe0] = bias + 0x2616ed;
                } else if (step == StreamStep::viewport) {
                    saved[frame + 0x68] = saved[frame + 0x88] = 320;
                    saved[frame + 0x70] = 180;
                    saved[frame + 0x90] = 0x3f80000000000000;
                    saved[frame + 0xd8] = frame + 0x128;
                    saved[frame + 0xe0] = bias + 0x2616d2;
                } else {
                    saved[frame + 0x70] = dcb;
                    saved[frame + 0x78] = saved[frame + 0x98] = bias + 0x2d7671c;
                }
                saved[frame + 0x118] = bias + 0x2d766f4;
                saved[frame + 0x120] = owner;
                saved[frame + 0x130] = bias + 0x262d09;
            }
        }
        auto word = [&](uint64_t at) { return saved.contains(at) ? saved.at(at) : 0; };
        auto valid = [&](StreamStep candidate) { return stream_sync_frame(candidate, frame, bias, dcb, owner, word); };
        if (valid(StreamStep::acquire) != (step == StreamStep::surface))
            throw std::runtime_error("wrong surface acquire frame");
        for (auto candidate : {StreamStep::first, StreamStep::second, StreamStep::flush, StreamStep::target,
                               StreamStep::compute, StreamStep::inactive, StreamStep::viewport, StreamStep::sample, StreamStep::surface})
            if (valid(candidate) != (step == candidate)) throw std::runtime_error("wrong stream sync phase");
        for (auto& [address, value] : saved) {
            const uint64_t delta = step == StreamStep::sample && address == frame + 0x70 ? 1ull << 32 : 1;
            value ^= delta;
            if (valid(step)) throw std::runtime_error("changed stream sync owner accepted");
            value ^= delta;
        }
    }
}

inline void test_outer_sync_frame() {
    test_stream_sync_frame();
    test_final_sync();
    using namespace ps5::runtime;
    constexpr uint64_t sp = 0x100008, bias = 0x400000, dcb = 0x200000, owner = 0x300000;
    std::map<uint64_t, uint64_t> saved{
        {sp + 0x78, sp + 0xf8}, {sp + 0x80, bias + 0x1cffe},
        {sp + 0xc0, dcb}, {sp + 0xe8, dcb},
        {sp + 0xf8, sp + 0x168}, {sp + 0x100, bias + 0x2628fb},
        {sp + 0x148, owner}, {sp + 0x150, owner}, {sp + 0x168, sp + 0x1e8},
        {sp + 0x170, bias + 0x263b32}};
    auto word = [&](uint64_t a) { return saved.at(a); };
    auto active = [&] { return outer_sync_frame(sp, bias, dcb, owner, word); };
    if (!active()) throw std::runtime_error("outer sync frame rejected");
    for (auto& entry : saved) {
        ++entry.second;
        if (active()) throw std::runtime_error("changed outer sync frame accepted");
        --entry.second;
    }
    saved[sp + 0xd8] = dcb;
    saved[sp + 0xe0] = 144ull << 32;
    saved[sp + 0xe8] = 1104;
    auto drawn = [&] { return outer_sync_frame(sp, bias, dcb, owner, word, true); };
    if (!drawn() || active()) throw std::runtime_error("post-draw sync confused with compute");
    for (auto& entry : saved) {
        ++entry.second;
        if (drawn()) throw std::runtime_error("changed post-draw sync frame accepted");
        --entry.second;
    }
    saved[sp + 0xe8] = dcb;
    if (drawn() || !active()) throw std::runtime_error("compute frame accepted after draw");
    saved[sp + 0x100] = bias + 0x261efd;
    if (active()) throw std::runtime_error("early flush accepted at outer return");
    saved[sp + 0x100] = bias + 0x2628fb;
    saved[sp + 0xc0] = saved[sp + 0xe8] = dcb + 8;
    if (active()) throw std::runtime_error("substituted outer sync buffer accepted");
    saved[sp + 0xc0] = saved[sp + 0xe8] = dcb;
    saved[sp + 0x148] = saved[sp + 0x150] = owner + 16;
    if (active()) throw std::runtime_error("substituted outer sync storage accepted");
    auto unreadable = [](uint64_t) -> uint64_t {
        throw std::runtime_error("read through invalid outer sync frame");
    };
    if (outer_sync_frame(0, bias, dcb, owner, unreadable) ||
        outer_sync_frame(sp, 0, dcb, owner, unreadable) ||
        outer_sync_frame(sp, bias, 0, owner, unreadable) ||
        outer_sync_frame(sp, bias, dcb, 0, unreadable) ||
        outer_sync_frame(UINT64_MAX - 0x1ee, bias, dcb, owner, unreadable) ||
        outer_sync_frame(sp, UINT64_MAX - 0x2628fa, dcb, owner, unreadable))
        throw std::runtime_error("invalid outer sync bounds");
}

inline void test_pixel_successors() {
    test_outer_sync_frame();
    test_direct_sample();
    using namespace ps5::runtime;
    MainCall main{};
    PixelSyncOrder order;
    for (bool sampler : {false, true}) {
        PlatformCall event{Service::event_write, 0, 0, 0, 0};
        event.surface_sync = sampler;
        auto scratch = event;
        scratch.service = Service::scratch;
        for (auto type : {16, 46, 44}) {
            event.source = type;
            if (sampler && type == 44) break;
            if (order.accepts(scratch, sampler) || !order.accepts(event, sampler) ||
                order.accepts(event, !sampler)) throw std::runtime_error("wrong flush event order");
            order.returned(event);
            if (order.accepts(event, sampler)) throw std::runtime_error("duplicate flush event");
        }
        if (!order.accepts(scratch, sampler) || order.accepts(event, sampler))
            throw std::runtime_error("wrong event count before scratch");
        scratch.service = Service::acquire;
        order.returned(scratch);
    }
    constexpr uint64_t sp = 0x400000, state = 0x500000;
    auto pass = [](uint64_t resume, uint64_t address, uint32_t selector) {
        return MainCall::SurfacePass{resume, 0, 0, 0, {sp, resume, address, selector}};
    };
    main.repeated_triangles = pass(0x200000, state, 0x20);
    main.next_state = pass(0x200020, state + 24, 0x31);
    main.pixel_restore = pass(0x200040, state, 0x20);
    main.pixel_follow = pass(0x200060, state + 48, 0x32);
    auto& restore = main.pixel_restore;
    auto& follow = main.pixel_follow;
    auto copy = main.next_state;
    if (main.after_pixel(&main.next_state) != &restore || main.after_pixel(&restore) != &follow ||
        main.after_pixel(&copy) || main.after_pixel(nullptr) || main.after_pixel(&follow))
        throw std::runtime_error("incorrect post-pixel route");
    for (auto field : {&restore.context.sp, &restore.context.state, &restore.state_return,
                       &main.repeated_triangles.context.state, &main.next_state.context.sp}) {
        ++*field;
        if (main.after_pixel(&main.next_state) || main.after_pixel(&restore))
            throw std::runtime_error("disconnected triangle restore");
        --*field;
    }
    for (auto field : {&follow.context.sp, &follow.state_return, &follow.context.resume}) {
        ++*field;
        if (main.after_pixel(&restore)) throw std::runtime_error("stale pixel successor");
        --*field;
    }
    follow.context.state = main.next_state.context.state;
    if (main.after_pixel(&restore)) throw std::runtime_error("reused pixel state");
}

inline void test_triangle_successors() {
    test_pixel_successors();
    using namespace ps5::runtime;
    MainCall main{};
    auto setup = [](MainCall::SurfacePass& pass, uint64_t resume, bool lines) {
        pass.state_return = resume;
        pass.context = {0x100000, resume, lines ? 0x120000u : 0x130000u, lines ? 0x28u : 0x20u};
    };
    using Pass = MainCall::SurfacePass;
    struct Route {
        Pass *prior, *lines, *restore;
    };
    const std::array routes{
        Route{&main.post_pass, &main.stream_pass, &main.restored_pass},
        Route{&main.third_draw_passes.back(), &main.later_lines, &main.later_restore},
        Route{&main.sampler_pass, &main.compute_lines, &main.compute_restore}};
    uint64_t resume = 0x140000;
    for (auto [prior, lines, restore] : routes) {
        setup(*prior, resume += 32, false);
        setup(*lines, resume += 32, true);
        setup(*restore, resume += 32, false);
    }
    setup(main.repeated_lines, resume + 32, true);
    if (main.triangle_restore(nullptr) || main.triangle_restore(&main.repeated_lines))
        throw std::runtime_error("missing sampler synchronization");
    for (auto [prior, lines, restore] : routes) {
        auto copy = *lines;
        if (main.triangle_restore(lines) != restore || main.triangle_restore(prior) ||
            main.triangle_restore(restore) || main.triangle_restore(&copy))
            throw std::runtime_error("wrong triangle successor");
        for (auto* field : {&prior->context.state, &lines->context.sp,
                           &restore->context.resume, &restore->state_return}) {
            ++*field;
            if (main.triangle_restore(lines)) throw std::runtime_error("mismatched triangle route");
            --*field;
        }
        auto saved = restore->context;
        restore->context = prior->context;
        restore->state_return = prior->state_return;
        if (main.triangle_restore(lines)) throw std::runtime_error("prior triangle return reused");
        restore->context = saved;
        restore->state_return = saved.resume;
    }
}

inline void test_post_draw_list() {
    test_triangle_successors();
    test_sampler_restore();
    test_surface_relocation();
    test_surface_split();
    constexpr uint64_t sp = 0x100008, owner = 0x200000, caller = 0x300000, dcb = 0x400000;
    constexpr ps5::runtime::PostDrawContext post{sp, caller + 16, owner + 32};
    std::map<uint64_t, uint64_t> slots{
        {sp + 0x68, sp + 0xb8}, {sp + 0x90, dcb}, {sp + 0xa0, post.state},
        {sp + 0xb8, sp + 0xe8}, {sp + 0xc0, caller}, {sp + 0xd4, 0x20},
        {sp + 0xd8, owner}, {sp + 0xe8, sp + 0x158}, {sp + 0xf0, post.resume},
        {sp + 0x138, owner}, {sp + 0x158, sp + 0x1d8}, {owner + 0xd50, post.state}};
    auto matches = [&] {
        return post.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!matches()) throw std::runtime_error("post-draw owner rejected");
    for (auto& [_, value] : slots) {
        ++value;
        if (matches()) throw std::runtime_error("changed post-draw owner accepted");
        --value;
    }
    {
        auto saved = slots;
        constexpr ps5::runtime::PostDrawContext input{sp, caller + 240, owner + 480, 0x16};
        slots[sp + 0xd4] = input.selector;
        slots[sp + 0xf0] = input.resume;
        slots[sp + 0xa0] = slots[owner + 0xc10] = input.state;
        auto selected = [&] {
            return input.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
        };
        if (!selected() || matches()) throw std::runtime_error("post-stream owner rejected");
        for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, owner + 0xc10, sp + 0xd8, sp + 0x90}) {
            ++slots[key];
            if (selected()) throw std::runtime_error("stale post-stream owner accepted");
            --slots[key];
        }
        slots = saved;
    }
    {
        auto wrapped = post;
        wrapped.resume = caller + 256;
        wrapped.wrapper = {owner + 512, 0x6e0, caller + 264, caller + 272};
        auto frame = slots;
        frame[sp + 0xe8] = sp + 0x138;
        frame[sp + 0xf0] = wrapped.resume;
        frame[owner + 0x6e0] = frame[sp + 0x128] = wrapped.wrapper.target;
        frame[sp + 0x130] = frame[sp + 0x188] = frame[sp + 0x190] = owner;
        frame[sp + 0x138] = sp + 0x1a8;
        frame[sp + 0x140] = wrapped.wrapper.resume;
        frame[sp + 0x1a8] = sp + 0x228;
        frame[sp + 0x1b0] = wrapped.wrapper.outer;
        frame.erase(sp + 0x158);
        auto valid = [&] {
            return wrapped.matches(sp, caller, owner, dcb, [&](auto a) { return frame.at(a); });
        };
        if (!valid()) throw std::runtime_error("wrapped surface context rejected");
        for (auto& [_, value] : frame) {
            ++value;
            if (valid()) throw std::runtime_error("changed wrapped surface owner accepted");
            --value;
        }
        // Reuse the complete restore fixture. Pass identity and the two
        // retained-state checks are independent at a rejected copy.
        using namespace ps5::runtime;
        MainCall main{};
        main.context_return = caller;
        main.nested_surface.storage = owner;
        main.stream_restore.context = wrapped;
        const auto* restore = &main.stream_restore;
        const auto* other = &main.next_state;
        const auto intact = frame;
        main.stream_restore.state_return = wrapped.resume;
        DtInit image{};
        image.text_begin = caller;
        image.text_end = wrapped.wrapper.outer + 1;
        auto parent_rejected = [&](std::string_view suffix) {
            const auto before = frame;
            try {
                require_stream_context(main, image, sp, dcb, frame.at(sp + 0xa0),
                                       [&](uint64_t at) { return frame.at(at); },
                                       [](uint64_t, auto&) { throw std::runtime_error("unexpected code read"); });
                throw std::runtime_error("foreign stream parent accepted");
            } catch (const std::runtime_error& error) {
                if (error.what() != std::string("invalid_stream_context_parent_") + std::string(suffix)) throw;
            }
            if (frame != before) throw std::runtime_error("parent comparison changed context");
        };
        ++frame.at(sp + 0xb8);
        parent_rejected("helper_link_registered_none");
        ++frame.at(sp + 0x190);
        parent_rejected("foreign_wrapper_helper_link_registered_none");
        frame.erase(sp + 0x190);
        parent_rejected("unavailable");
        frame = intact;
        ++frame.at(sp + 0xe8);
        parent_rejected("wrapper_link_registered_none");
        frame = intact;
        frame.at(sp + 0xf0) = post.resume;
        image.text_end = post.resume; // outside the loader-owned code range
        parent_rejected("state_return_registered_none");
        // A known return with the wrong depth or owner is insufficient.
        main.post_pass = main.stream_restore;
        main.post_pass.context.resume = main.post_pass.state_return = post.resume;
        main.post_pass.context.sp += 8;
        parent_rejected("state_return_registered_none");
        main.post_pass.context.sp = sp;
        ++main.post_pass.context.wrapper.target;
        parent_rejected("state_return_registered_none");
        --main.post_pass.context.wrapper.target;
        image.text_end = wrapped.wrapper.outer + 1; // competing full owner inside the same image
        parent_rejected("state_return_registered_post_draw");
        main.third_draw_passes.front() = main.post_pass;
        parent_rejected("state_return_registered_ambiguous");
        main.post_pass = main.third_draw_passes.front() = {};
        main.nested_context = {sp, post.resume, wrapped.state};
        main.nested_surface = {sp - 16, caller, wrapped.wrapper.outer, wrapped.wrapper.target, owner};
        frame.at(sp + 0xd4) = main.nested_context.selector;
        frame[owner + 0x950 + main.nested_context.selector * 32] = wrapped.state;
        frame.at(sp + 0xe8) = sp + 0x118;
        frame[sp + 0x100] = main.nested_surface.target;
        frame[sp + 0x108] = owner;
        frame[sp + 0x118] = sp + 0x188;
        frame[sp + 0x120] = main.nested_surface.parent_resume;
        parent_rejected("wrapper_link_state_return_registered_nested");
        ++frame.at(sp + 0x108);
        parent_rejected("wrapper_link_state_return_registered_none");
        main.nested_context = {};
        main.nested_surface = {.storage = owner};
        frame = intact;
        auto rejected = [&](std::string_view suffix) {
            const auto before = frame;
            if (valid()) throw std::runtime_error("expected changed restore");
            const auto reason = stream_context_rejection(main, sp, dcb, frame.at(sp + 0xa0),
                [&](uint64_t at) { return frame.at(at); });
            if (frame != before || reason != std::string("invalid_post_draw_state_") + std::string(suffix))
                throw std::runtime_error("wrong context rejection");
        };
        ++frame.at(sp + 0x90);
        rejected("temporary_changed_registered_identity_only");
        --frame.at(sp + 0x90);
        ++frame.at(sp + 0x190);
        rejected("wrapper_changed_registered_identity_only");
        ++frame.at(sp + 0xa0);
        rejected("selection_and_wrapper_changed_registered_none");
        --frame.at(sp + 0x190);
        rejected("selection_changed_registered_none_same_selector_state_changed");
        frame = intact;
        ++frame.at(owner + 0xd50);
        rejected("selection_changed_registered_none_same_selector_slot_unverified");
        frame = intact;
        frame.at(sp + 0xd4) = UINT32_MAX;
        rejected("selection_changed_registered_none_unsupported_selector");
        // The only reads for an unsupported selection are the original
        // selector and wrapper checks, even when another family matches.
        auto classify = [&](uint32_t selector, std::string_view suffix) {
            frame.at(sp + 0xd4) = selector;
            const auto before = frame;
            std::vector<uint64_t> reads, expected{sp + 0xd4};
            if (!wrapped.wrapper_matches(owner, [&](uint64_t at) {
                    expected.push_back(at);
                    return frame.at(at);
                })) throw std::runtime_error("invalid rejection fixture");
            const auto reason = stream_context_rejection(main, sp, dcb, frame.at(sp + 0xa0),
                [&](uint64_t at) { reads.push_back(at); return frame.at(at); });
            if (reads != expected || frame != before || valid() ||
                reason != std::string("invalid_post_draw_state_selection_changed_registered_none_unsupported_selector") +
                          std::string(suffix))
                throw std::runtime_error("wrong unsupported selector classification");
        };
        classify(UINT32_MAX, "");
        classify(0x33, "");
        classify(0x30, "_index_48");
        classify(0x25, "_index_37");
        main.nested_context = {sp, caller, wrapped.state};
        classify(0x25, "_index_37_nested_identity");
        ++main.nested_context.state;
        classify(0x25, "_index_37_nested_selector_only");
        main.direct_surface.storage = owner;
        main.direct_context = {sp, caller, wrapped.state, 0x17};
        classify(0x17, "_index_23_direct_identity");
        ++main.direct_surface.storage;
        classify(0x17, "_index_23_direct_selector_only");
        main.direct_context = {};
        main.direct_surface = {};
        main.nested_context = {};
        classify(0x26, "_index_38");
        main.surface_passes.push_back({caller, wrapped.resume});
        classify(0x26, "_index_38_initial_surface_selector_only");
        main.surface_passes.clear();
        frame.at(sp + 0xd4) = 0x28;
        rejected("selection_changed_registered_none_known_selector_changed");
        frame.at(sp + 0xa0) = frame[owner + 0xe50] = owner + 64;
        rejected("selection_changed_registered_none_known_selector_changed");
        auto& candidate = main.next_state;
        candidate.context = wrapped;
        candidate.context.selector = 0x28;
        candidate.context.state = owner + 64;
        candidate.state_return = candidate.context.resume;
        frame.at(sp + 0xd4) = candidate.context.selector;
        frame.at(sp + 0xa0) = frame[owner + 0xe50] = candidate.context.state;
        candidate.context.sp = sp + 8;
        rejected("selection_changed_registered_identity_only");
        candidate.context.sp = sp;
        rejected("selection_changed_registered_full");
        main.third_draw_passes.back() = candidate;
        rejected("selection_changed_registered_ambiguous");
        main.third_draw_passes.back() = {};
        candidate = {};
        frame = intact;
        auto absent_owner = frame.extract(sp + 0x190);
        if (stream_context_rejection(main, sp, dcb, wrapped.state,
                [&](uint64_t at) { return frame.at(at); }) != "invalid_post_draw_state_unavailable")
            throw std::runtime_error("unreadable wrapper classified");
        frame.insert(std::move(absent_owner));
        auto engine = ps5::cpu::unicorn();
        constexpr uint64_t base = 0x800000, top = base + 4 * 1024 * 1024;
        constexpr PixelCursor cursor{base + 256, top - 5 * 4096};
        engine->map(base, top - base, 6);
        engine->protect_data(base, top - base, 6);
        auto check = [&](const MainCall::SurfacePass* active, const MainCall::SurfacePass* next = nullptr,
                         const MainCall::SurfacePass* pending = nullptr, uint64_t end = 0) {
            return compare_restore(*engine, main, active, next, pending, dcb, base, end ? end : cursor.end,
                                   cursor, [&](uint64_t address) { return frame.at(address); });
        };
        // Reuse the inner helper with a different generated caller. Its
        // own context is valid while the original full match must fail.
        const auto original = frame;
        frame.at(sp + 0xc0) = post.resume;
        auto reused = check(restore);
        if (!wrapped.matches(sp, post.resume, owner, dcb, [&](auto a) { return frame.at(a); }) ||
            reused.context != false || reused.wrapper != true)
            throw std::runtime_error("helper reuse confused with wrapper loss");
        for (auto key : {owner + wrapped.wrapper.slot, sp + 0x128, sp + 0x130, sp + 0x138,
                         sp + 0x140, sp + 0x188, sp + 0x190, sp + 0x1a8, sp + 0x1b0}) {
            ++frame.at(key);
            if (check(restore).wrapper != false) throw std::runtime_error("changed wrapper retained");
            --frame.at(key);
        }
        auto outer = frame.extract(sp + 0x190);
        if (check(restore).wrapper) throw std::runtime_error("unreadable wrapper classified");
        frame.insert(std::move(outer));
        frame.at(sp + 0xc0) = caller;
        if (frame != original || !valid() || check(restore).wrapper != true || check(other).wrapper)
            throw std::runtime_error("wrapper observation changed restore fixture");
        // A reused temporary frame and a changed target must remain
        // distinguishable even when the selected state still agrees.
        const PlatformCall copy{Service::uc_copy};
        auto target_check = [&](std::optional<bool> expected_context) {
            const auto before = frame;
            auto result = check(restore);
            auto read = [&](uint64_t address) { return frame.at(address); };
            compare_uc_operation(result, *engine, main, copy, {}, dcb, read);
            if (frame != before || !wrapped.selected(owner, read) || result.context != expected_context ||
                result.source || result.topology)
                throw std::runtime_error("target check affected independent evidence");
            return result.target;
        };
        auto& temporary = frame.at(sp + 0x90);
        ++temporary;
        if (target_check(false) != true) throw std::runtime_error("temporary change lost retained target");
        auto target = frame.extract(owner + wrapped.wrapper.slot);
        if (target_check(std::nullopt)) throw std::runtime_error("missing target classified");
        ++target.mapped();
        frame.insert(std::move(target));
        if (target_check(false) != false) throw std::runtime_error("selected state implied target retention");
        --frame.at(owner + wrapped.wrapper.slot);
        --temporary;
        if (!valid()) throw std::runtime_error("restore fixture not recovered");
        auto missing = check(restore);
        if (missing.command_buffer || missing.context != true)
            throw std::runtime_error("unreadable command buffer classified");
        engine->map(dcb, 16384, 6);
        auto install = [&](uint64_t end) {
            std::array<uint64_t, 4> header{base, top, end, cursor.table};
            engine->write(dcb, std::bit_cast<std::array<uint8_t, sizeof(header)>>(header));
        };
        install(cursor.end);
        auto exclusive = check(restore);
        if (!exclusive.stream_restore || exclusive.next || exclusive.pending ||
            exclusive.context != true || exclusive.command_buffer != true)
            throw std::runtime_error("exclusive restore lost");
        for (auto* active : {other, restore}) {
            auto competing = check(active, other, restore);
            if (competing.stream_restore != (active == restore) || !competing.next || !competing.pending ||
                competing.context.has_value() != (active == restore))
                throw std::runtime_error("wrong active or competing restore");
        }
        if (check(nullptr).stream_restore || check(other).context || check(restore, other).pending ||
            check(restore, nullptr, other).next)
            throw std::runtime_error("crossed surface passes");
        auto it = frame.begin();
        ++it->second;
        if (check(restore).context != false) throw std::runtime_error("changed context retained");
        --it->second;
        auto absent = frame.extract(it);
        if (check(restore).context) throw std::runtime_error("unavailable context classified");
        frame.insert(std::move(absent));
        if (check(restore, nullptr, nullptr, cursor.table).command_buffer != false)
            throw std::runtime_error("stale restart accepted");
        install(base);
        auto stale = check(restore);
        if (stale.command_buffer != false || stale.context != true)
            throw std::runtime_error("stale command buffer retained");
        wrapped.wrapper = {};
        if (valid()) throw std::runtime_error("wrapped context accepted without parent");
    }
    // The second draw returns to the same frame depth with a different
    // selector and state. A stale first-pass slot must not authorize it.
    constexpr ps5::runtime::PostDrawContext second{sp, caller + 32, owner + 64, 0x28};
    slots[sp + 0xd4] = 0x28;
    slots[sp + 0xf0] = second.resume;
    slots[sp + 0xa0] = slots[owner + 0xe50] = second.state;
    auto streamed = [&] {
        return second.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!streamed() || matches()) throw std::runtime_error("second selector rejected");
    for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, owner + 0xe50}) {
        ++slots[key];
        if (streamed()) throw std::runtime_error("changed second selector accepted");
        --slots[key];
    }
    auto later = second;
    later.resume = caller + 112;
    auto repeats = [&](const auto& profile) {
        return profile.repeats_lines(second, post) &&
               profile.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (repeats(later)) throw std::runtime_error("line-list caller reused too early");
    slots[sp + 0xf0] = later.resume;
    if (!repeats(later) || streamed() || repeats(second)) throw std::runtime_error("later lines rejected");
    for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, sp + 0xd8, sp + 0x138, owner + 0xe50}) {
        ++slots[key];
        if (repeats(later)) throw std::runtime_error("changed later line-list slot accepted");
        --slots[key];
    }
    // The relation is checked before looking at the next stack frame.
    // A valid line frame alone cannot establish its predecessor.
    auto first_lines = second;
    auto prior_surface = post;
    auto expect_rejected = [&] {
        if (later.repeats_lines(first_lines, prior_surface))
            throw std::runtime_error("unrelated line-list predecessor accepted");
    };
    first_lines.sp += 8;
    expect_rejected();
    first_lines = second;
    first_lines.state += 8;
    expect_rejected();
    first_lines = second;
    first_lines.selector = 0x24;
    expect_rejected();
    first_lines = second;
    prior_surface.sp += 8;
    expect_rejected();
    prior_surface = post;
    prior_surface.selector = 0x28;
    expect_rejected();
    prior_surface = post;
    prior_surface.state = second.state;
    expect_rejected();
    prior_surface = post;
    prior_surface.resume = second.resume;
    expect_rejected();
    auto changed = later;
    changed.state = post.state;
    slots[sp + 0xa0] = slots[owner + 0xe50] = changed.state;
    if (repeats(changed)) throw std::runtime_error("triangle state used for lines");
    slots[sp + 0xa0] = slots[owner + 0xe50] = second.state;
    for (auto resume : {uint64_t{0}, post.resume, second.resume}) {
        changed = later;
        slots[sp + 0xf0] = changed.resume = resume;
        if (repeats(changed)) throw std::runtime_error("crossed line-list return");
    }
    slots[sp + 0xf0] = second.resume;
    auto restored = post;
    restored.resume = caller + 48;
    if (!restored.restores(second, post) || restored.restores(post, second) ||
        post.restores(second, post) || second.restores(second, post))
        throw std::runtime_error("crossed selector restore");
    auto repeated = later;
    repeated.resume = caller + 144;
    if (!repeated.after_restore(later, restored, post) ||
        repeated.after_restore(restored, later, post) ||
        repeated.after_restore(later, post, post) ||
        later.after_restore(later, restored, post))
        throw std::runtime_error("invalid repeated line-list sequence");
    auto stale = repeated;
    for (auto resume : {post.resume, later.resume, restored.resume, uint64_t{0}}) {
        stale.resume = resume;
        if (stale.after_restore(later, restored, post))
            throw std::runtime_error("repeated lines reused earlier caller");
    }
    stale = repeated;
    stale.state += 8;
    if (stale.after_restore(later, restored, post))
        throw std::runtime_error("substituted repeated line state");
    stale = repeated;
    stale.selector = 0x20;
    if (stale.after_restore(later, restored, post))
        throw std::runtime_error("repeated triangle state in place of lines");
    auto changed_restore = restored;
    changed_restore.state += 8;
    if (repeated.after_restore(later, changed_restore, post))
        throw std::runtime_error("restore changed original state");
    changed_restore = restored;
    changed_restore.sp += 8;
    if (repeated.after_restore(later, changed_restore, post))
        throw std::runtime_error("restore changed stack frame");
    changed_restore = restored;
    changed_restore.selector = 0x22;
    if (repeated.after_restore(later, changed_restore, post))
        throw std::runtime_error("restore changed selector");
    auto wrong = restored;
    wrong.state = second.state;
    if (wrong.restores(second, post)) throw std::runtime_error("line state reused for restore");
    wrong = restored;
    wrong.sp += 16;
    if (wrong.restores(second, post)) throw std::runtime_error("wrong restore frame accepted");
    wrong = restored;
    wrong.resume = second.resume;
    if (wrong.restores(second, post)) throw std::runtime_error("line return reused for restore");
    // A subsequent caller selects a different entry in the same owner.
    constexpr ps5::runtime::PostDrawContext next_state{sp, caller + 176, owner + 384, 0x31};
    constexpr uint64_t next_slot = owner + 0xf70;
    slots[sp + 0xd4] = next_state.selector;
    slots[sp + 0xf0] = next_state.resume;
    slots[sp + 0xa0] = slots[next_slot] = next_state.state;
    auto next_selected = [&] {
        return next_state.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!next_selected() || streamed() || matches()) throw std::runtime_error("later selector rejected");
    for (auto key : {sp + 0xd4, sp + 0xa0, sp + 0xd8, sp + 0xf0, sp + 0x138, next_slot}) {
        ++slots[key];
        if (next_selected()) throw std::runtime_error("changed later selector accepted");
        --slots[key];
    }
    constexpr ps5::runtime::PostDrawContext after{sp, caller + 208, owner + 408, 0x32};
    slots[sp + 0xd4] = after.selector;
    slots[sp + 0xf0] = after.resume;
    slots[sp + 0xa0] = slots[owner + 0xf90] = after.state;
    auto after_selected = [&] {
        return after.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!after_selected() || next_selected()) throw std::runtime_error("later pixel selector rejected");
    for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, owner + 0xf90}) {
        ++slots[key];
        if (after_selected()) throw std::runtime_error("changed pixel successor accepted");
        --slots[key];
    }
    constexpr ps5::runtime::PostDrawContext follow{sp, caller + 64, owner + 96, 0x24};
    slots[sp + 0xd4] = follow.selector;
    slots[sp + 0xf0] = follow.resume;
    slots[sp + 0xa0] = slots[owner + 0xdd0] = follow.state;
    auto following = [&] {
        return follow.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!following() || streamed() || matches()) throw std::runtime_error("following state rejected");
    for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, owner + 0xdd0}) {
        ++slots[key];
        if (following()) throw std::runtime_error("changed following state accepted");
        --slots[key];
    }
    constexpr ps5::runtime::PostDrawContext third{sp, caller + 80, owner + 128, 0x22};
    slots[sp + 0xd4] = third.selector;
    slots[sp + 0xf0] = third.resume;
    slots[sp + 0xa0] = slots[owner + 0xd90] = third.state;
    auto final_bind = [&] {
        return third.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!final_bind() || following() || streamed() || matches())
        throw std::runtime_error("third draw selector rejected");
    for (auto key : {sp + 0xd4, sp + 0xf0, sp + 0xa0, owner + 0xd90}) {
        ++slots[key];
        if (final_bind()) throw std::runtime_error("changed third draw selector accepted");
        --slots[key];
    }
    constexpr ps5::runtime::PostDrawContext adjacent{sp, caller + 112, owner + 152, 0x23};
    slots[sp + 0xd4] = adjacent.selector;
    slots[sp + 0xf0] = adjacent.resume;
    slots[sp + 0xa0] = slots[owner + 0xdb0] = adjacent.state;
    auto selected = [&] {
        return adjacent.matches(sp, caller, owner, dcb, [&](auto address) { return slots.at(address); });
    };
    if (!selected() || final_bind()) throw std::runtime_error("adjacent selector rejected");
    slots[owner + 0xdb0] = third.state;
    if (selected()) throw std::runtime_error("previous state selected after third draw");
    using namespace ps5::runtime::indirect;
    for (auto header : {cx, sh, uc}) check_post_draw_list(header);
}
