#pragma once
#include "runtime/agc_rebind.hpp"
#include "rebind.hpp"

#include <stdexcept>
#include <map>

inline void test_shader_restart() {
    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, main_sp = 0x100000, dcb = bias + 0x2d74368;
    std::vector<PlatformCall> sites;
    live_profile::append_pixel_rebind(sites, bias, main_sp);
    for (size_t start : {0u, 7u}) {
        PixelRebind state;
        auto restart = sites.at(start + 2);
        restart.service = Service::sh_indirect;
        restart.output = dcb;
        const auto sp = restart.rsp;
        const auto pixel = sites[start].source;
        const auto rbp = sp + 0x38;
        ps5::cpu::Registers args{.rsp = sp, .rdi = dcb, .rbp = rbp};
        std::map<uint64_t, uint64_t> words{
            {rbp, sp + 0x178}, {rbp + 8, bias + 0x268721},
            {sp + 0x178, sp + 0x1c8}, {sp + 0x180, bias + 0x1d3ea},
            {sp + 0x1a8, 0x314000}, {pixel, 0x314000}};
        auto word = [&](uint64_t address) {
            return words.contains(address) ? words.at(address) : uint64_t{};
        };
        auto valid = [&] { return state.shader_restart(restart, sites, args, dcb, word); };
        if (valid() || state.pixel_source(sites))
            throw std::runtime_error("unowned shader restart");
        state.advance(start);
        if (valid() || state.pixel_source(sites) != pixel)
            throw std::runtime_error("restart before CX commit");
        state.advance(start + 1);
        if (!valid() || !state.accepts(start + 2, Service::sh_copy, 0))
            throw std::runtime_error("restart consumed shader copy");

        for (auto& [address, value] : words) {
            ++value;
            if (valid()) throw std::runtime_error("changed shader restart frame");
            --value;
        }
        for (auto field : {&ps5::cpu::Registers::rdi, &ps5::cpu::Registers::rbp,
                           &ps5::cpu::Registers::rsp}) {
            ++(args.*field);
            if (valid()) throw std::runtime_error("changed shader restart register");
            --(args.*field);
        }
        restart.service = Service::cx_indirect;
        if (valid()) throw std::runtime_error("context packet used for shader restart");
        restart.service = Service::sh_indirect;
        ++restart.output;
        if (valid()) throw std::runtime_error("wrong restart DCB");
        --restart.output;
        restart.callers = sites.at(7 - start + 2).callers;
        if (valid()) throw std::runtime_error("restart crossed binding groups");
        restart.callers = sites.at(start + 2).callers;
        ++sites.at(start + 2).source;
        if (valid()) throw std::runtime_error("mismatched restart shader slot");
        --sites.at(start + 2).source;
        auto truncated = sites;
        truncated.resize(start + 2);
        if (state.shader_restart(restart, truncated, args, dcb, word))
            throw std::runtime_error("incomplete restart group");
        if (!valid()) throw std::runtime_error("restart failed after restoring owner");
        state.advance(start + 2);
        if (valid()) throw std::runtime_error("late shader restart");
    }
}

inline void test_agc_rebind() {
    test_shader_restart();
    using ps5::runtime::PixelRebind;
    using ps5::runtime::Service;
    constexpr uint64_t dcb = 0x20000;
    struct Call { Service op; uint64_t output; };
    constexpr std::array<Call, 7> calls{{
        {Service::cx_copy, 0}, {Service::cx_add, dcb}, {Service::sh_copy, 0},
        {Service::sh_add, dcb}, {Service::interpolant, dcb},
        {Service::cx_copy, 32}, {Service::cx_add, dcb}}};
    PixelRebind bind;
    for (size_t i = 0; i < calls.size(); ++i) {
        for (size_t j = 0; j < calls.size(); ++j) {
            const auto& call = calls[j];
            const bool matches = i == j;
            if (bind.accepts(j, call.op, call.output) != matches)
                throw std::runtime_error("incorrect pixel rebind sequence");
        }
        if (bind.accepts(i, Service::prim, dcb) || bind.accepts(i, Service::cx_copy, 1) ||
            bind.accepts(i, Service::sh_copy, 32) || bind.pending() != (i != 0))
            throw std::runtime_error("invalid pixel rebind step");
        bind.advance(i);
    }
    if (bind.pending() || !bind.accepts(0, Service::cx_copy, 0) || bind.accepts(0, Service::cx_copy, 32))
        throw std::runtime_error("pixel rebind did not reset");

    // A second sequence uses the same helpers at another stack depth.
    // Only the first call can select its group. Check every possible
    // switch in both directions, including the interpolant frame.
    for (size_t first : {calls.size(), size_t{0}}) {
        const auto other = calls.size() - first;
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto& call = calls[i];
            if (!bind.accepts(first + i, call.op, call.output))
                throw std::runtime_error("nested pixel rebind step rejected");
            if (i && bind.accepts(other + i, call.op, call.output))
                throw std::runtime_error("pixel rebind switched stack depth");
            if (bind.accepts(first + i, Service::prim, call.output))
                throw std::runtime_error("wrong nested pixel service");
            bind.advance(first + i);
        }
        if (bind.pending()) throw std::runtime_error("nested pixel sequence not retired");
    }

    if (bind.accepts(2 * calls.size(), Service::cx_copy, 0) ||
        bind.accepts(SIZE_MAX, Service::cx_copy, 0))
        throw std::runtime_error("unregistered pixel group accepted");

    using namespace ps5::runtime;
    constexpr uint64_t bias = 0x800000, main_sp = 0x100000;
    std::vector<PlatformCall> profile;
    live_profile::append_pixel_rebind(profile, bias, main_sp);
    if (profile.size() != 2 * calls.size())
        throw std::runtime_error("missing nested pixel rebind profile");
    for (size_t i = 0; i < calls.size(); ++i) {
        const auto& original = profile[i];
        const auto& nested = profile[calls.size() + i];
        if (PixelRebind::group_start(i) || PixelRebind::group_start(i + calls.size()) != calls.size())
            throw std::runtime_error("wrong pixel group owner");
        if (original.service != calls[i].op || nested.service != original.service ||
            nested.trap_pc != original.trap_pc || nested.return_pc != original.return_pc ||
            nested.rsp + 0x30 != original.rsp || !nested.callers || !original.callers ||
            nested.callers->rbp + 0x30 != original.callers->rbp ||
            nested.callers->parent + 0x30 != original.callers->parent ||
            nested.callers->resume != original.callers->resume ||
            nested.callers->parent_resume != original.callers->parent_resume ||
            nested.output != original.output || nested.source + (i == 5 ? 0x30 : 0) != original.source)
            throw std::runtime_error("wrong nested pixel rebind layout");

        // The interpolant runs in the binding frame itself. All other
        // sites reach it through the register wrapper.
        const auto sp = main_sp - 0x6c8;
        const bool interpolant = i == 4;
        const auto rbp = sp + (interpolant ? 0x178 : 0x38);
        const auto parent = sp + (interpolant ? 0x1c8 : 0x178);
        const auto resume = bias + (interpolant ? 0x1d3ea : i < 2 ? 0x268710 : i < 4 ? 0x268721 : 0x268802);
        const auto outer = bias + (interpolant ? 0x261637 : 0x1d3ea);
        ps5::cpu::Registers args{.rsp = sp + (interpolant ? 0x40 : 0), .rbp = rbp};
        std::map<uint64_t, uint64_t> saved{{rbp, parent}, {rbp + 8, resume}, {parent + 8, outer}};
        auto matches = [&](const PlatformCall& site) {
            return site.callers->matches(args, [&](uint64_t address) { return saved.at(address); });
        };
        if (args.rsp != nested.rsp || !matches(nested) || matches(original))
            throw std::runtime_error("incorrect nested pixel caller");
        for (auto& entry : saved) {
            ++entry.second;
            if (matches(nested)) throw std::runtime_error("changed pixel caller accepted");
            --entry.second;
        }
    }
}
