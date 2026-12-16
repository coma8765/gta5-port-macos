#pragma once
#include "prim_update.hpp"
#include "runtime/agc_draw_auto.hpp"
#include <map>

inline void test_primitive_groups() {
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, frame = 0x100000;
    MainCall main{};
    live_profile::append_prim_update(main.prim_update, bias, frame - 0x6c8, live_profile::PrimitiveCaller::state);
    live_profile::append_prim_update(main.topology_update, bias, frame - 0x6a8, live_profile::PrimitiveCaller::topology);
    live_profile::append_prim_update(main.nested_prim, bias, frame - 0x6f8, live_profile::PrimitiveCaller::state);

    live_profile::append_prim_update(main.nested_topology, bias, frame - 0x6d8, live_profile::PrimitiveCaller::topology);
    live_profile::append_prim_update(main.target_topology, bias, frame - 0x698, live_profile::PrimitiveCaller::target);
    live_profile::append_prim_update(main.direct_topology, bias, frame - 0x668, live_profile::PrimitiveCaller::direct);
    const auto restore = frame - 0x5d8;
    const auto wrapped = restore - 0x140;
    live_profile::append_prim_update(main.stream_prim, bias, wrapped, live_profile::PrimitiveCaller::state);
    if (select_primitive_group(main, wrapped) != &main.stream_prim)
        throw std::runtime_error("missing wrapped restore primitive update");
    PublishedDraws published;
    RegisterList cx{0x1000,0x2000,114}, sh{0x1020,0x3000,12}, uc{0x1040,0x4000,3};
    published.context.list = cx;
    published.shader.list = sh;
    published.config.list = uc;
    auto ready = [&](bool adding) { return published.stream_primitive_lists(cx, sh, uc, adding); };
    if (!ready(false) || ready(true)) throw std::runtime_error("premature wrapped CX add");
    for (auto* list : {&cx, &sh, &uc}) {
        for (auto* field : {&list->packet, &list->table, &list->count, &list->pending, &list->capacity}) {
            ++*field;
            if (ready(false) || ready(true)) throw std::runtime_error("replaced wrapped register list");
            --*field;
        }
    }
    cx.pending = published.context.list.pending = 1;
    if (ready(false) || !ready(true)) throw std::runtime_error("wrong wrapped CX copy order");
    cx.capacity = published.context.list.capacity = cx.count;
    if (ready(true)) throw std::runtime_error("wrapped CX append beyond capacity");
    if (main.direct_topology[1].callers->parent_resume != bias + 0x26273c ||
        main.direct_topology[1].callers->parent != frame - 0x4a0)
        throw std::runtime_error("wrong direct caller");
    for (const auto* group : {&main.prim_update, &main.topology_update, &main.nested_prim, &main.nested_topology, &main.target_topology, &main.direct_topology}) {
        const auto sp = group->front().rsp;
        if (select_primitive_group(main, sp) != group)
            throw std::runtime_error("unrecognized primitive group");
        if (select_primitive_group(main, sp + 8))
            throw std::runtime_error("misaligned primitive group accepted");
    }
    for (auto* group : {&main.nested_prim, &main.stream_prim}) {
        const auto sp = group->front().rsp;
        constexpr std::array sequence{Service::interpolant, Service::prim, Service::cx_copy, Service::cx_add};
        for (size_t i = 0; i < sequence.size(); ++i) {
            const auto& nested = group->at(i);
            const auto& regular = main.prim_update[i];
            if (nested.service != sequence[i] || nested.rsp != sp + (i == 1 ? 0x40 : 0) ||
                nested.return_pc != regular.return_pc || nested.trap_pc != regular.trap_pc ||
                nested.output != regular.output || !nested.callers || !regular.callers ||
                (i >= 2 && nested.source != sp + 0x168))
                throw std::runtime_error("wrong nested primitive site");

            const auto rbp = sp + (i == 1 ? 0x1a8 : 0x38);
            const auto parent = sp + (i == 1 ? 0x1f8 : 0x1a8);
            const auto resume = bias + (i == 0 ? 0x267700 : i == 1 ? 0x1d4b3 : 0x267711);
            const auto outer = bias + (i == 1 ? 0x261637 : 0x1d4b3);
            std::map<uint64_t, uint64_t> saved{{rbp, parent}, {rbp + 8, resume}, {parent + 8, outer}};
            auto matches = [&](const auto& call) {
                return call.callers->matches(ps5::cpu::Registers{.rbp = rbp},
                                             [&](uint64_t address) { return saved.at(address); });
            };
            if (!matches(nested) || matches(regular) || matches(main.topology_update[i]))
                throw std::runtime_error("crossed primitive frame");
            for (auto& entry : saved) {
                ++entry.second;
                if (matches(nested)) throw std::runtime_error("changed primitive caller");
                --entry.second;
            }
        }
        group->pop_back();
        if (select_primitive_group(main, sp))
            throw std::runtime_error("partial nested primitive group accepted");
    }
}
