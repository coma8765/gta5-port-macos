#pragma once
#include "../../experiments/live/scoped_queue.hpp"

namespace ps5::runtime::live_profile {
inline void append_copy_barrier(std::vector<uint32_t>& w, uint32_t base, uint32_t high,
                                std::span<const uint32_t> restores = {}, size_t segment_start = 0) {
    w.insert(w.end(),{0xc0004600,0x407,0xc0004600,0x410,0xc0004600,0x2e,0xc0004600,0x2c});
    w.insert(w.end(),restores.begin(),restores.end());
    const auto scratch = base + uint32_t(w.size() - segment_start + 1) * 4;
    w.insert(w.end(), {
        0xc0081000, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0xc0055000, 0xc0000000, 0, 0, scratch, high, 4,
        0xc0064900, 0x6000514, 0x20000000, scratch, high, 1, 0, 0,
        0xc0027904, 0x342, 0xc8010000 | high, scratch,
        0xc0053c00, 0x6000013, scratch, high, 1, UINT32_MAX, 0x19,
        0xc0017904, 0x342, 0xc8000000,
        0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x103c0});
}

inline void test_scoped_copy_plan() {
    auto require = [](bool ok) {
        if (!ok) throw std::runtime_error("scoped_copy_plan_test_failed");
    };
    gpu::SubmissionCapture capture{};
    capture.origin = gpu::Origin::live;
    capture.queue_id = capture.sequence = 1;
    capture.submit_pc = 0x400000;
    constexpr uint32_t base = 0x120000, high = 3, label = 0x140000;
    capture.commands.address = base | (uint64_t(high) << 32);
    auto& w = capture.commands.words;
    auto registers = [&](uint32_t first, uint32_t count) {
        w.insert(w.end(), {0xc0007600u | (count << 16), first});
        w.resize(w.size() + count, 0xc0033500); // Header-like payload
    };
    registers(0x240, 12);
    registers(0xc, 16);
    registers(0x8c, 8);
    w.insert(w.end(), {0xc0064900, 0x6000528, 0x60000000, label, high, 0, 0, 0});
    for (auto groups : {4u, 7u, 8u, 64u}) {
        w.insert(w.end(), {0xc0036300, 0x160000, high, 0x80000000, 2});
        registers(0x240, 14);
        append_copy_barrier(w,base,high);
        w.insert(w.end(), {0xc0031500, groups, groups, 1, 0x41});
    }
    append_copy_barrier(w,base,high);
    w.insert(w.end(), {0xc0064900, 0x6000528, 0x60000000, label + 8, high, 0, 0, 0,
                       0xc0064900, 0x6000528, 0x40000000, label + 16, high, 9, 0, 0});
    require(w.size() == 445 && matches_scoped_copy(capture));
    for (bool fresh : {false, true}) require(scoped_queue_work(capture, fresh) == ScopedQueueWork::copy);
    auto plan = plan_scoped_copy(capture);
    require(plan.dispatches == std::vector<size_t>{126, 207, 288, 369});
    require(plan.draws.empty() && !plan.handle && !plan.sync.interrupt &&
            plan.sync.waits == 5 && plan.sync.acquires == 5 && plan.sync.releases == 8 &&
            plan.effects.front().offset == 42 && plan.effects.back().offset == 437);
    w[439] = 0x42000000;
    require(plan_scoped_copy(capture).sync.interrupt);
    auto reject = [&](const auto& bad) {
        require(!matches_scoped_copy(bad));
        try { (void)plan_scoped_copy(bad); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("invalid_copy_plan_accepted");
    };
    for (auto index : {1, 42, 53, 54, 56, 72, 93, 112, 127, 211, 288, 369, 374, 429, 439}) {
        auto bad = capture;
        bad.commands.words[index] = 0;
        reject(bad);
    }
    for (auto length : {50, 51, 125, 129, 374, 428, 436, 444}) {
        auto bad = capture;
        bad.commands.words.resize(length);
        reject(bad);
    }
    w.push_back(0x80000000);
    reject(capture);
}
}
