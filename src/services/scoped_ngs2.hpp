#pragma once

#include "services/ngs2.hpp"

namespace ps5::services {
// Explicit guest workspaces have a different ownership model from the
// allocator callbacks in ScopedMedia. Use only checked runtime imports.
inline uint32_t scoped_ngs2(Ngs2& audio, bool loaded, const loader::Binding& binding,
                            uint64_t pc, cpu::GuestMemory& memory, const cpu::Registers& r,
                            const auto& mappings, float angle = 0) {
    if (!loaded) throw std::runtime_error("ngs2_module_not_loaded");
    if (ngs2_query_binding(binding, pc)) return audio.query(memory, r.rdi, r.rsi);
    if (ngs2_create_binding(binding, pc)) return audio.create(memory, r.rdi, r.rsi, r.rdx);
    if (ngs2_rack_query_binding(binding, pc)) return audio.rack_query(memory, r.rdi, r.rsi, r.rdx);
    if (ngs2_rack_create_binding(binding, pc))
        return audio.rack_create(memory, r.rdi, r.rsi, r.rdx, r.rcx, r.r8);
    if (ngs2_rack_info_binding(binding, pc)) return audio.rack_info(memory, r.rdi, r.rsi, r.rdx);
    if (ngs2_voice_handle_binding(binding, pc)) return audio.voice_handle(memory, r.rdi, r.rsi, r.rdx);
    if (ngs2_voice_control_binding(binding, pc)) return audio.headless_voice_control(memory, r.rdi, r.rsi, mappings);
    if (ngs2_voice_run_binding(binding, pc)) return audio.headless_voice_run(memory, r.rdi, r.rsi, r.rdx);
    if (ngs2_voice_get_port_info_binding(binding, pc))
        return audio.voice_get_port_info(memory, r.rdi, r.rsi, r.rdx, r.rcx);
    if (ngs2_voice_get_state_flags_binding(binding, pc))
        return audio.headless_voice_state_flags(memory, r.rdi, r.rsi);
    if (headless_ngs2_binding<ngs2_voice_query_nid>(binding, pc))
        return audio.headless_voice_query(memory, r.rdi, r.rsi, r.rdx, r.rcx);
    if (headless_ngs2_binding<ngs2_pan_init_nid>(binding, pc))
        return audio.headless_pan_init(memory, r.rdi, r.rsi, angle, r.rdx);
    if (headless_ngs2_binding<ngs2_pan_matrix_nid>(binding, pc))
        return audio.headless_pan_matrix(memory, r.rdi, r.rsi, r.rdx, r.rcx, r.r8);
    if (headless_ngs2_binding<ngs2_system_render_nid>(binding, pc))
        return audio.headless_system_render(memory, r.rdi, r.rsi, r.rdx);
    throw std::runtime_error("unsupported_scoped_service");
}
}
