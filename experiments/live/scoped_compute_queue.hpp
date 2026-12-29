#pragma once

#include "runtime/agc_acquire.hpp"
#include "scoped_capture.hpp"
#include "scoped_graphics_sync.hpp"
#include "scoped_submit.hpp"

namespace ps5::runtime::live_profile {

// Structural evidence only. Shader code, input/output ownership (including
// backing aliases), grid budgets and wait satisfaction belong to the caller.
// Stage effects in offset order, inserting the dispatch at dispatch.offset.
struct ScopedComputeQueuePlan {
    ScopedDispatchState dispatch{};
    services::Shader::ProgramPair pair{};
    std::vector<SyncStep> effects;
};

inline ScopedComputeQueuePlan plan_scoped_compute_queue(const gpu::SubmissionCapture& capture) {
    const auto w = std::span(capture.commands.words);
    size_t at = 0;
    auto require = [&](bool valid) {
        if (valid) return;
        gpu::Error error{"unsupported_scoped_compute_queue", at};
        error.at_word("packet", w);
        throw error;
    };
    require(capture.origin == gpu::Origin::live && capture.queue_id > compute_begin &&
            capture.queue_id <= compute_end && !w.empty() && w.size() <= gpu::max_submission_words);
    gpu::validate_submission(capture);
    const auto base = capture.commands.address;
    require(base && !(base >> 48) && w.size_bytes() <= (1ull << 48) - base);
    auto label = [&](uint64_t address) {
        require(address && !(address >> 48) && !(address % 8) &&
                (address + 8 <= base || address >= base + w.size_bytes()));
    };
    auto packet = [&](uint32_t header, size_t length) {
        require(length <= w.size() - at && w[at] == header);
        return w.subspan(at, length);
    };
    ScopedComputeQueuePlan plan;
    auto graphics = [&](uint32_t header, size_t length) {
        const auto p = packet(header, length);
        try {
            auto step = decode_scoped_graphics_sync(p, base + at * 4).front();
            step.offset = at;
            return step;
        } catch (const std::runtime_error&) {
            require(false);
            throw;
        }
    };
    auto releases = [&](bool timestamps_only) {
        const auto start = at;
        while (at < w.size() && w[at] == 0xc0064900) {
            const auto step = graphics(0xc0064900, 8);
            require(!step.interrupt && (step.timestamp ? !step.value : !timestamps_only));
            label(step.address);
            plan.effects.push_back(step);
            at += step.length;
        }
        require(at != start && (timestamps_only || !plan.effects.back().timestamp));
    };

    releases(true);
    // scoped_detail::append_wait, compute tag, 64-bit memory EQ, no
    // operation or partial mask. Reject unaligned wrapper addresses.
    const auto wait = packet(0xc0027900, 16);
    require(wait[1] == 0x342 && wait[2] == (0xc8020000u | wait[7]) && wait[3] == wait[6] &&
            wait[4] == 0xc0079300 && (wait[5] & ~0x06000000u) == 0x13 &&
            wait[10] == UINT32_MAX && wait[11] == UINT32_MAX && wait[12] <= 0xffff &&
            wait[13] == 0xc0017900 && wait[14] == 0x342 && wait[15] == 0xc8000000);
    const auto address = wait[6] | (uint64_t(wait[7]) << 32);
    label(address);
    plan.effects.push_back({SyncStep::wait, at, wait.size(), address,
                            wait[8] | (uint64_t(wait[9]) << 32), UINT64_MAX});
    at += wait.size();
    releases(true);

    // Direct, self-contained SET_SH_REG writes. As in prepare_chain_compute,
    // checksum updates do not bind a program and shared VGPRs are unsupported.
    auto& state = plan.dispatch;
    bool program = false, resources = false, threads = false, rsrc3 = false;
    while (at < w.size() && (w[at] & 0xc000ffffu) == 0xc0007600) {
        const size_t n = 2 + ((w[at] >> 16) & 0x3fff);
        const auto p = packet(w[at], n);
        if (p[1] == 0x20c) {
            require(!program && n == 4 && (p[2] || p[3]) && p[3] <= 0xff);
            plan.pair = {0x20c, p[2], 0x20d, p[3]};
            program = true;
        } else if (p[1] == 0x212) {
            require(!resources && n == 4);
            state.resource1 = p[2];
            state.resource2 = p[3];
            resources = true;
        } else if (p[1] == 0x228) {
            require(!rsrc3 && n == 3 && !p[2]);
            rsrc3 = true;
        } else if (p[1] == 0x22a) {
            require(n == 3);
        } else if (p[1] == 0x207) {
            require(!threads && n == 5);
            size_t lanes = 1;
            for (size_t i = 0; i < 3; ++i) {
                require(p[i+2] && p[i+2] <= 1024 / lanes);
                lanes *= p[i+2];
                state.threads[i] = p[i+2];
            }
            threads = true;
        } else {
            require(p[1] >= 0x240 && p[1] < 0x250 && n > 2 && n - 2 <= 0x250 - p[1]);
            for (size_t i = 2; i < n; ++i) {
                const auto slot = p[1] - 0x240 + i - 2;
                require(!state.present[slot]);
                state.present[slot] = true;
                state.user[slot] = p[i];
            }
        }
        at += n;
    }
    const auto dispatch = packet(0xc0031500, 5);
    require(program && resources && threads && rsrc3 && dispatch[1] && dispatch[2] &&
            dispatch[3] && dispatch[4] == 0x41);
    const auto users = (state.resource2 >> 1) & 31u;
    require(users && users <= state.user.size());
    for (size_t i = 0; i < state.present.size(); ++i)
        require(state.present[i] == (i < users));
    state.offset = at;
    at += dispatch.size();

    const auto event = graphics(0xc0004600, 2);
    require(event.value == 0x407);
    plan.effects.push_back(event);
    at += event.length;
    // scoped_acb_acquire, zero range only. This is not a global range proof.
    const auto acquire = packet(0xc0065800, 8);
    require(std::ranges::equal(acquire, acquire_mem_packet(0, 0, 0x103e0, 0, 0, 0x190)));
    plan.effects.push_back({SyncStep::acquire, at, acquire.size(), 0, acquire[7]});
    at += acquire.size();
    releases(false);
    require(at == w.size());
    return plan;
}
}
