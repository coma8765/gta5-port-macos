#pragma once
#include "live_agc_state.hpp"
#include "scoped_fallback.hpp"
#include "scoped_record.hpp"
#include "scoped_acb.hpp"
#include "scoped_patch.hpp"
#include "services/scoped_audio.hpp"
#include "services/scoped_wide.hpp"
#include "services/memory.hpp"

namespace ps5::runtime::live_profile {
// Fixed-buffer encoders shared by both profiles. The scoped dispatcher
// intercepts calls that need a growth callback or session-specific flip.
inline uint64_t fixed_packet(std::string_view nid, cpu::Engine& engine, const cpu::Registers& regs,
                             ScopedStackBounds stack, bool port, std::array<uint32_t, 2> versions) {
    if (nid == scoped_dma_nids[0]) return scoped_dma_data(engine, regs, stack);
    if (nid == scoped_dma_nids[1]) return scoped_patch_dma_dst(engine, regs);
    if (nid == scoped_dma_nids[2]) return scoped_patch_dma_src(engine, regs);
    if (nid == acb_acquire_nid) return scoped_acb_acquire(engine, regs, stack);
    if (nid == acb_write_nid) return scoped_acb_write(engine, regs, stack);
    if (nid == acb_dma_nid) return scoped_acb_dma(engine, regs, stack);
    if (nid == acb_wait_nid) return scoped_acb_wait(engine, regs, stack);
    if (std::ranges::count(scoped_index_nids, nid)) return scoped_index(engine, nid, regs, stack);
    if (std::ranges::count(std::span(scoped_register_nids).subspan(1), nid)) return scoped_registers(engine, nid, regs, stack);
    if (std::ranges::count(scoped_copy_nids, nid)) return scoped_copy(engine, nid, regs, stack);
    if (std::ranges::count(scoped_flow_nids, nid)) return scoped_flow(engine, nid, regs, stack);
    if (std::ranges::count(scoped_agc_atomic_nids, nid)) return scoped_agc_atomic(engine, nid, regs, stack);
    if (std::ranges::count(scoped_info_nids, nid)) return scoped_info(engine, nid, regs, stack);
    const auto& [fill, defaults, update] = services::agc_state_nids;
    if (nid == update || std::ranges::count(scoped_interp_nids, nid)) return scoped_interp(engine, nid, regs, stack);
    if (nid == fill) return live_memset_exclusive(engine, regs, stack);
    if (nid == defaults) return live_default_cx(engine.memory(), regs, versions);
    if (std::ranges::count(scoped_target_nids, nid)) return scoped_targets(engine, nid, regs, stack);
    if (nid == scoped_prim_nids[1]) return scoped_prim(engine, nid, regs, stack);
    if (nid == context_state_nid) return scoped_context_state(engine, regs);
    if (nid == instances_nid) return scoped_append(engine, regs, scoped_record_detail::instances(regs), stack);
    if (nid == acb_flip_nid) {
        if (regs.rdi && !port) return 0;
        return scoped_append(engine, regs, std::array<uint32_t, 6>{0xc004105c, uint32_t(regs.rsi),
            uint32_t(regs.rdx), uint32_t(regs.rcx), uint32_t(regs.r8), uint32_t(regs.r8 >> 32)}, stack);
    }
    throw std::runtime_error("unsupported_live_packet");
}

class LiveReuse {
    services::ScopedAudio audio;
public:
    services::ScopedEqueue queues;
    LiveShaderHalves halves;
    uint64_t call(const services::ProgressionImport& entry, cpu::Engine& engine,
                  const cpu::Registers& r, ScopedStackBounds stack, bool port) {
        const auto nid = entry.nid;
        auto& mem = engine.memory();
        if (entry.module == "libSceAgc.prx") {
            if (nid == "fd5Bp5tGTgo") return halves.fuse(engine, r);
            return fixed_packet(nid, engine, r, stack, port, {13, 0});
        }
        if (entry.module == "libSceAgcDriver.prx" ||
            (entry.module == "libkernel.prx" && std::ranges::count(services::scoped_equeue_nids, nid)))
            return queues.dispatch(nid, mem, r);
        if (entry.module == "libSceAudioOut.prx") return audio.dispatch(nid, mem, r);
        if (entry.module == "libSceRtc.prx") return services::fallback_rtc(nid, mem, r);
        if (entry.module == "libSceSystemService.prx") return scoped_system(nid, mem, r);
        if (nid == services::wcslen_nid) return services::scoped_wide(nid, mem, r);
        if (nid == services::memmove_nid) return services::guest_memmove(mem, r.rdi, r.rsi, r.rdx);
        if (nid == "mXlxhmLNMPg") return services::scoped_integer(nid, mem, r, 0);
        throw std::runtime_error("unsupported_live_provider");
    }
};
}
