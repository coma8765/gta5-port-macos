#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace graph_test {
#include "native_graph_image.hpp"
constexpr uint64_t code = 0x100000, data = 0x200000, sp = data+2048;
struct State {
    uint64_t r[16]{}, lo[16][2]{}, hi[16][2]{};
    uint32_t mxcsr{0x1f80}, flags{0x8d7};
    uint16_t modified{};
    uint8_t cancel{};
    uint64_t pc{}, retired{}, blocks{};
    std::array<uint8_t,8192> page{};
    uint64_t extra_word{};
    bool operator==(const State&) const = default;
};
struct Path {
    std::string_view exit;
    uint64_t local{}, tails{}, hits{}, misses{}, dynamic{};
    bool operator==(const Path&) const = default;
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
    Path* path{};
    bool data_offsets{};
    bool object_study{};
    bool trace_links{true};
    Observation* observe{};
};
struct Stats {
    uint64_t regions, blocks, steps;
    uint64_t probes, misses, reuses, groups, refreshes;
#ifdef PS5_ARM_MEMORY_STATS
    uint64_t accesses{}, validations{}, refills{}, denials{}, bytes{};
    uint64_t ordinary_accesses{}, ordinary_validations{};
    uint64_t bp_single{}, bp_grouped{}, bp_probes{};
    uint64_t proven_accesses{}, proven_validations{}, proven_denials{}, proven_bytes{};
#endif
    bool operator==(const Stats&) const = default;
};
Stats ordinary(State&, Run);
Stats checked(State&, Run);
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
Stats accounted_frame_flow_data_offset(State&, Run);
Stats transfer_data(State&, Run);

#ifdef RUN_GRAPH
Stats RUN_GRAPH(State& s, Run cfg) {
    using namespace ps5::cpu;
    static arm_native::Dispatcher dispatch;
    static FexMemory memory;
    static auto* const text = memory.map(code,sizeof(image),5);
    static auto* const host = memory.map(data,s.page.size(),6);
    static const bool initialized = (std::memcpy(text,image,sizeof(image)),true);
    (void)initialized;
    std::memcpy(host,s.page.data(),s.page.size());
    uint8_t* extra = nullptr;
    if (cfg.extra_permissions) {
        extra = memory.map(data+s.page.size(),4096,cfg.extra_permissions);
        std::memcpy(extra,&cfg.extra_value,8);
    }
    const auto start = s.pc-code;
    if (cfg.mutate) { text[start] ^= 1; memory.bump_text_epoch(); }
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
    dispatch.trace_links = cfg.trace_links;
    dispatch.links = {};
    dispatch.data_offsets = cfg.data_offsets;
    M::object_study = cfg.object_study;
#ifdef PS5_ARM_MEMORY_STATS
    dispatch.memory_stats = {};
#endif
    auto block = dispatch.lookup(s.pc);
    if (!block) throw std::runtime_error("missing synthetic start");
    s.retired = dispatch.execute(block,memory,s.r,s.lo,s.hi,s.mxcsr,s.modified,s.flags,
                                 s.pc,cfg.budget,cfg.stop,cfg.service,s.cancel);
    s.blocks = dispatch.blocks - before;
#ifdef PS5_ARM_DISPATCH_STATS
    if (cfg.path) {
        const auto& links = dispatch.links;
        const auto& t = links.transfers;
        *cfg.path = {dispatch.exit,links.local,links.tails,links.lookup_hits,links.lookup_misses,t.dynamic};
        // These paths have no frame fusion. The only stop/service is a
        // linked final jump, counted in ARM_DISPATCH but not ARM_TRANSFERS.
        const auto exit = cfg.path->exit;
        if (t.graph_local != links.local || t.fused_local || t.resume_steps ||
            t.graph_entries != links.regions || t.graph_charges != links.region_charges ||
            t.tails + (exit == "stop" || exit == "service") != links.tails ||
            t.budget != (exit == "budget") || t.refusals != (exit == "refused"))
            throw std::runtime_error("incorrect graph transfer accounting");
    }
#endif
    if (cfg.observe) {
        const bool denied = M::denied_width && memory.read_only_data(M::denied_address,M::denied_width);
        *cfg.observe = {M::exit_left,M::denied_address,M::denied_width,
                        !M::exit_refused ? Refusal::none : denied ? Refusal::protected_write : Refusal::other};
    }
    std::memcpy(s.page.data(),host,s.page.size());
    if (cfg.fence) memory.release_gpu_pages();
    // This synthetic backing was never published to a second engine.
    if (extra) {
        std::memcpy(&s.extra_word,extra,8);
        memory.discard_unpublished(data+s.page.size(),4096);
    }
    if (cfg.protect) memory.protect(data+4096,4096,6);
    if (cfg.mutate) {
        // Refusing the changed image clears the lookup table. Revalidate the
        // restored bytes before the next independent case looks up its PC.
        text[start] ^= 1;
        memory.bump_text_epoch();
        if (!dispatch.validate_generation(memory))
            throw std::runtime_error("restored synthetic image rejected");
    }
    if (std::memcmp(text,image,sizeof(image))) throw std::runtime_error("text modified");
    Stats result{dispatch.links.regions,dispatch.links.region_blocks,dispatch.links.region_charges,
            dispatch.links.offset_probes,dispatch.links.offset_misses,dispatch.links.offset_reuses,
            dispatch.links.offset_groups,dispatch.links.offset_refreshes};
#ifdef PS5_ARM_MEMORY_STATS
    const auto& affine = dispatch.memory_stats.affine;
    result.accesses = affine.accesses;
    result.validations = affine.validations;
    result.refills = affine.refills;
    result.denials = affine.denials;
    result.bytes = affine.bytes;
    result.ordinary_accesses = dispatch.memory_stats.arbitrary.accesses;
    result.ordinary_validations = dispatch.memory_stats.arbitrary.validations;
    const auto& bp = dispatch.memory_stats.bp;
    result.bp_single = bp.single;
    result.bp_grouped = bp.grouped;
    result.bp_probes = bp.probes;
    const auto& proven = dispatch.memory_stats.proven;
    result.proven_accesses = proven.accesses;
    result.proven_validations = proven.validations;
    result.proven_denials = proven.denials;
    result.proven_bytes = proven.bytes;
#endif
    return result;
}
#endif
}
