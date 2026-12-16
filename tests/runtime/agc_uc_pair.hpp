#pragma once
#include "runtime/agc_uc_pair.hpp"
#include "runtime/agc_uc_contract.hpp"
#include "runtime/agc_builder.hpp"
#include "runtime/agc_draw_auto.hpp"
#include "prim_update.hpp"
#include "services/memory.hpp"

#include <string_view>

inline void test_agc_uc_pair() {
    using namespace ps5;
    constexpr uint64_t layout = 0x100000, source = 0x110000, table = 0x120000;
    constexpr uint64_t value = layout + 16380;
    auto engine = cpu::unicorn();
    for (auto address : {layout, source, table}) engine->map(address, 16384, 6);
    auto store = [&](uint64_t address, uint32_t id, uint32_t data) {
        engine->write(address, std::bit_cast<std::array<uint8_t, 8>>(std::array<uint32_t, 2>{id, data}));
    };
    store(layout, 0x123, 0x1200003f);
    engine->write(value, std::bit_cast<std::array<uint8_t, 4>>(uint32_t{0x80000104}));
    store(source, 0x123, 0x92000124);
    auto valid = [&](bool copied) { return runtime::valid_uc_pair(*engine, layout, value, source, table, copied); };
    if (valid(false)) throw std::runtime_error("CPU-only UC table accepted");
    engine->protect_data(table, 16384, 6);
    if (!valid(false) || valid(true) ||
        runtime::valid_uc_pair(*engine, value, value, source, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value + 1, source, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value, source + 16380, table, false) ||
        runtime::valid_uc_pair(*engine, layout, value, source, table + 16380, false))
        throw std::runtime_error("invalid UC pair pre-copy checks");
    services::guest_memcpy(engine->memory(), table, source, 8);
    if (!valid(true)) throw std::runtime_error("valid UC pair rejected");
    store(table, 0x123, 0x92000125);
    if (valid(true)) throw std::runtime_error("changed UC copy accepted");
    store(source, 0x124, 0x92000124);
    if (valid(false)) throw std::runtime_error("changed UC register accepted");
    for (uint32_t wrong : {0x12000024u, 0x9200013fu, 0x80000104u}) {
        store(source, 0x123, wrong);
        store(table, 0x123, wrong);
        if (valid(false) || valid(true)) throw std::runtime_error("wrong UC state accepted");
    }

    // Both update sites can encode topology four. Even then the other
    // wrapper must not publish the copied entry or consume its pending state.
    constexpr uint64_t packet = table + 0x100, other = source + 32;
    store(source, 0x123, 4);
    store(other, 0x123, 4);
    auto word = [&](uint64_t address) {
        std::array<uint8_t, 8> data{};
        engine->read(address, data);
        return std::bit_cast<uint64_t>(data);
    };
    // The source and copied pair may agree while both disagree with the
    // active line-list selector. Neither phase may publish that value.
    const runtime::indirect::Packet empty{runtime::indirect::uc, uint32_t(table), 0, 0x80000000u, 0};
    engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(empty)>>(empty));
    store(layout, 0x123, 0);
    for (uint32_t mode : {4u, 0x22u, 2u}) {
        engine->write(value, std::bit_cast<std::array<uint8_t, 4>>(mode));
        store(source, 0x123, mode);
        store(table, 0x123, mode);
        for (bool copied : {false, true}) {
            if (runtime::valid_uc_pair(*engine, layout, value, source, table, copied, true) != (mode == 2))
                throw std::runtime_error("wrong line-list configuration accepted");
            runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, 0);
        }
    }
    store(source, 0x123, 4);
    for (auto first : {source, other}) {
        const auto second = first == source ? other : source;
        const runtime::indirect::Packet initial{runtime::indirect::uc, uint32_t(table), 0, 0x80000000u, 0};
        engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
        runtime::PendingUcPair pending;
        services::guest_memcpy(engine->memory(), table, first, 8);
        runtime::RegisterList active{packet, table, 0, 1, 4};
        const runtime::UcOwner owner{.operation = runtime::UcOperation::state, .command_buffer = layout};
        pending.copied(first - 0x170, first, word(first), owner, active);
        auto add = [&](uint64_t site, uint64_t address) {
            return pending.add(*engine, {.rsp = site - 0x170, .rdi = packet, .rsi = 1}, address, word(address), owner, active);
        };
        auto reject = [&](uint64_t site, uint64_t address, uint64_t count) {
            try {
                add(site, address);
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "invalid_uc_pair_add") throw;
                runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, count);
                return;
            }
            throw std::runtime_error("unmatched UC add accepted");
        };
        reject(second, second, 0);
        reject(second, first, 0);
        reject(first, second, 0);
        store(first, 0x123, 2);
        store(table, 0x123, 2);
        reject(first, first, 0);
        store(first, 0x123, 4);
        store(table, 0x123, 4);
        if (add(first, first)) throw std::runtime_error("matched UC add failed");
        runtime::indirect::verify_list(*engine, packet, runtime::indirect::uc, table, 1);
        reject(first, first, 1);
    }

    // Identical stack, source and bytes cannot transfer operation ownership.
    {
        using namespace runtime;
        PostDrawContext first{}, second{};
        NestedSurface target{}, replaced_target{};
        const UcOwner owner{UcOperation::state, &first, &target, layout};
        const UcOwner topology{UcOperation::topology, &first, &target, layout};
        RegisterList active{packet, table, 0, 1, 4};
        const indirect::Packet initial{indirect::uc, uint32_t(table), 0, 0x80000000u, 0};
        engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
        store(source, 0x123, 4);
        services::guest_memcpy(engine->memory(), table, source, 8);
        PendingUcPair pending;
        pending.copied(source - 0x170, source, word(source), owner, active);
        auto add = [&](UcOwner role, const RegisterList& list) {
            return pending.add(*engine, {.rsp = source - 0x170, .rdi = list.packet, .rsi = 1},
                               source, word(source), role, list);
        };
        auto reject = [&](UcOwner role, const RegisterList& list) {
            try {
                add(role, list);
                throw std::runtime_error("crossed UC operation accepted");
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "invalid_uc_pair_add") throw;
            }
            indirect::verify_list(*engine, packet, indirect::uc, table, 0);
        };
        reject(topology, active);
        reject({UcOperation::state, &second, &target, layout}, active);
        reject({UcOperation::state, &first, &replaced_target, layout}, active);
        reject({UcOperation::state, &first, &target, layout + 8}, active);
        for (auto field : {&RegisterList::packet, &RegisterList::table, &RegisterList::count,
                           &RegisterList::capacity, &RegisterList::pending}) {
            auto replaced = active;
            ++(replaced.*field);
            reject(owner, replaced);
        }
        auto drawn = active;
        drawn.drawn = true;
        reject(owner, drawn);
        if (add(owner, active)) throw std::runtime_error("matching UC owner rejected");
        indirect::verify_list(*engine, packet, indirect::uc, table, 1);
        engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(initial)>>(initial));
        pending.copied(source - 0x170, source, word(source), owner, active);
        pending = {}; // Queue/list reset cannot retain permission to publish.
        reject(owner, active);
        pending.copied(source - 0x170, source, word(source), topology, active);
        if (add(topology, active)) throw std::runtime_error("fresh UC operation after reset rejected");
        indirect::verify_list(*engine, packet, indirect::uc, table, 1);
    }

    // The wrapped state helper appends to the two published UC entries.
    using namespace runtime;
    constexpr uint64_t bias = 0x800000, restore = source - 0x30, sp = restore - 0x140;
    std::vector<PlatformCall> calls;
    live_profile::append_uc_update(calls, bias, sp, bias + 0x1d4b3);
    const indirect::Packet header{indirect::uc, uint32_t(table), 0, 0x80000000u, 2};
    engine->write(packet, std::bit_cast<std::array<uint8_t, sizeof(header)>>(header));
    store(table, 0x242, 4);
    store(table + 8, 0x24a, 36);
    store(table + 24, 0x244, 9);
    store(source, 0x242, 4);
    RegisterList active{packet, table, 2, 0, 3};
    PublishedDraws published;
    auto& saved = published.config;
    auto accepts = [&](size_t i) { return stream_config_call(calls.at(i), restore, active, saved.list); };
    if (calls.size() != 2 || calls[0].return_pc != bias + 0x32612 || calls[1].return_pc != bias + 0x32622 ||
        calls[0].source != source || calls[1].source != source ||
        !saved.extend(*engine, active) || !accepts(0) || accepts(1) ||
        stream_config_call(calls[0], restore + 8, active, saved.list))
        throw std::runtime_error("wrong stream UC copy site");
    auto full = active;
    full.capacity = full.count;
    if (stream_config_call(calls[0], restore, full, full))
        throw std::runtime_error("full stream UC list accepted");
    for (auto field : {&active.packet, &active.table, &active.count, &active.capacity, &active.pending}) {
        ++*field;
        if (accepts(0) || accepts(1)) throw std::runtime_error("changed stream UC list accepted");
        --*field;
    }
    PendingUcPair pending;
    services::guest_memcpy(engine->memory(), table + 16, source, 8);
    active.pending = 1;
    const UcOwner owner_role{.operation = UcOperation::state, .command_buffer = layout};
    pending.copied(sp, source, word(source), owner_role, active);
    if (!saved.copied(*engine, active) || accepts(0) || !accepts(1) || published.ready(*engine, table))
        throw std::runtime_error("wrong pending stream UC pair");
    if (pending.add(*engine, {.rsp = sp, .rdi = packet, .rsi = 1}, source, word(source), owner_role, active))
        throw std::runtime_error("stream UC add failed");
    active.pending = 0;
    ++active.count;
    if (!saved.extend(*engine, active) || accepts(0) || accepts(1) || !published.ready(*engine, table) ||
        word(table + 8) != (36ull << 32 | 0x24a) || word(table + 24) != (9ull << 32 | 0x244))
        throw std::runtime_error("stream UC publication changed adjacent data");
    // Compare a paused service without copying the pair or advancing its list.
    constexpr auto rejection = "invalid_context_caller_frame_mismatch_uc_copy_one";
    constexpr auto complete = StreamEvent::restore_complete;
    constexpr uint64_t dcb = layout + 512, owner = layout + 4096;
    PostDrawContext selected{sp, 1, layout + 128};
    const auto slot = owner + 0x950 + 32 * selected.selector;
    store(slot, uint32_t(selected.state), 0);
    store(dcb + 0x41c, 4, 0);
    store(selected.state + 16, 4, 0);
    store(layout, 0x242, 0x1200001f);
    store(other, 0x242, 0x12000004);
    cpu::Registers args{.rdi = table + 24, .rsi = other, .rdx = 8};
    auto compare = [&](StreamEvent prior, Service service, std::string_view reason) {
        return rejected_uc_copy_contract(prior, service, reason, *engine, args, active, saved,
                                         layout, dcb, &selected, owner);
    };
    if (compare(StreamEvent::none, Service::uc_copy, rejection) ||
        compare(complete, Service::uc_add, rejection) ||
        compare(complete, Service::uc_copy, "invalid_context_caller_capacity"))
        throw std::runtime_error("unrelated UC evidence");
    auto check = [&](std::string_view expected) {
        std::array<uint8_t, 3 * 16384> before{}, after{};
        engine->read(layout, std::span(before).first(16384));
        engine->read(source, std::span(before).subspan(16384, 16384));
        engine->read(table, std::span(before).last(16384));
        const auto result = compare(complete, Service::uc_copy, rejection);
        engine->read(layout, std::span(after).first(16384));
        engine->read(source, std::span(after).subspan(16384, 16384));
        engine->read(table, std::span(after).last(16384));
        if (before != after || !result || expected != result)
            throw std::runtime_error("wrong or mutating UC comparison");
    };
    check("full");
    active.capacity = saved.list.capacity = 4;
    check("both");
    store(selected.state + 16, 2, 0);
    check("topology_only");
    store(other, 0x242, 0x12000002);
    check("state_only");
    store(other, 0x243, 0x12000004);
    check("neither");
    store(other, 0x242, 0x12000004);
    args.rdx = 16;
    check("wrong_size");
    args.rdx = 8;
    args.rdi += 8;
    check("wrong_destination");
    args.rdi -= 8;
    args.rsi = args.rdi;
    check("overlap");
    args.rsi = source + 16380;
    check("unavailable");
    args.rsi = other;
    active.pending = 1;
    check("pending");
    active.pending = 0;
    for (auto field : {&active.packet, &active.table, &active.count, &active.capacity}) {
        ++*field;
        check("stale");
        --*field;
    }
    store(slot, 0, 0);
    check("topology_match_state_unavailable");
    store(slot, uint32_t(selected.state), 0);
    store(table + 16, 0x242, 2);
    check("stale");
    if (published.ready(*engine, table)) throw std::runtime_error("changed stream UC pair retained");
}
