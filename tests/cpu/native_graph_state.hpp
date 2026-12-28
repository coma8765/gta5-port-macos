#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace graph_test {
constexpr uint64_t code = 0x100000, data = 0x200000, sp = data+2048;
struct State {
    uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{};
    uint32_t mxcsr{0x1f80}, flags{0x8d7};
    uint16_t modified{};
    uint8_t cancel{};
    uint64_t pc{}, retired{}, blocks{};
    std::array<uint8_t,8192> page{};
    bool operator==(const State&) const = default;
};
enum class Refusal { none, protected_write, other };
struct Observation {
    uint64_t left{}, address{};
    unsigned width{};
    Refusal refusal{};
    bool operator==(const Observation&) const = default;
};
struct Run {
    uint64_t budget{256}, stop{}, service{};
    unsigned cancel_at{};
    bool mutate{}, protect{};
    uint64_t fence{};
    unsigned extra_permissions{};
    uint64_t extra_value{};
    Observation* observe{};
};
struct Stats {
    uint64_t regions, blocks, steps;
    uint64_t probes, misses, reuses, groups, refreshes;
    bool operator==(const Stats&) const = default;
};
Stats ordinary(State&, Run);
Stats transfer(State&, Run);
Stats selected(State&, Run);
Stats granted(State&, Run);
Stats offset(State&, Run);
Stats lazy(State&, Run);
Stats lazy_offset(State&, Run);
Stats accounted(State&, Run);
Stats accounted_granted(State&, Run);
Stats accounted_lazy_offset(State&, Run);
Stats flow(State&, Run);
Stats accounted_flow_offset(State&, Run);
Stats accounted_frame_lazy_offset(State&, Run);
Stats accounted_frame_flow_offset(State&, Run);

#ifdef RUN_GRAPH
#include "native_graph_image.hpp"
Stats RUN_GRAPH(State& s, Run cfg) {
    using namespace ps5::cpu;
    static arm_native::Dispatcher dispatch;
    static FexMemory memory;
    static auto* const text = memory.map(code,sizeof(image),5);
    static auto* const host = memory.map(data,s.page.size(),6);
    static const bool initialized = (std::memcpy(text,image,sizeof(image)),true);
    (void)initialized;
    std::memcpy(host,s.page.data(),s.page.size());
    if (cfg.extra_permissions) {
        auto* extra = memory.map(data+s.page.size(),4096,cfg.extra_permissions);
        std::memcpy(extra,&cfg.extra_value,8);
    }
    if (cfg.mutate) { text[11] ^= 1; memory.bump_text_epoch(); }
    if (cfg.protect) memory.protect(data+4096,4096,4);
    if (cfg.fence) {
        GpuWriteRange range{cfg.fence,1};
        memory.fence_gpu_pages({&range,1});
    }
    cancel_after = cfg.cancel_at;
    using M = arm_native::Machine;
    M::denied_address = M::denied_width = 0;
    M::exit_left = cfg.budget;
    M::exit_refused = false;
    const auto before = dispatch.blocks;
    dispatch.trace_links = true;
    dispatch.links = {};
    auto block = dispatch.lookup(s.pc);
    if (!block) throw std::runtime_error("missing synthetic start");
    s.retired = dispatch.execute(block,memory,s.r,s.lo,s.hi,s.mxcsr,s.modified,s.flags,
                                 s.pc,cfg.budget,cfg.stop,cfg.service,s.cancel);
    s.blocks = dispatch.blocks - before;
    if (cfg.observe) {
        const bool denied = M::denied_width && memory.read_only_data(M::denied_address,M::denied_width);
        *cfg.observe = {M::exit_left,M::denied_address,M::denied_width,
                        !M::exit_refused ? Refusal::none : denied ? Refusal::protected_write : Refusal::other};
    }
    std::memcpy(s.page.data(),host,s.page.size());
    if (cfg.fence) memory.release_gpu_pages();
    // This synthetic backing was never published to a second engine.
    if (cfg.extra_permissions) memory.discard_unpublished(data+s.page.size(),4096);
    if (cfg.protect) memory.protect(data+4096,4096,6);
    if (cfg.mutate) { text[11] ^= 1; memory.bump_text_epoch(); }
    if (std::memcmp(text,image,sizeof(image))) throw std::runtime_error("text modified");
    return {dispatch.links.regions,dispatch.links.region_blocks,dispatch.links.region_charges,
            dispatch.links.offset_probes,dispatch.links.offset_misses,dispatch.links.offset_reuses,
            dispatch.links.offset_groups,dispatch.links.offset_refreshes};
}
#endif
}
