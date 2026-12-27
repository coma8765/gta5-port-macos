#pragma once
#include "runtime/native_startup.hpp"
#include "services/ngs2.hpp"

namespace ps5::runtime {
// Explicit workspaces only. Allocator-backed systems belong to ScopedMedia.
struct AudioCall {
    Service service;
    bool (*matches)(const loader::Binding&, uint64_t);

    static const AudioCall* resolve(const loader::Binding& binding, uint64_t pc) {
        static constexpr AudioCall calls[]{
            {Service::ngs2_create, services::ngs2_create_binding},
            {Service::rack_create, services::ngs2_rack_create_binding},
            {Service::ngs2_query, services::ngs2_query_binding},
            {Service::rack_query, services::ngs2_rack_query_binding},
            {Service::rack_info, services::ngs2_rack_info_binding},
            {Service::voice_handle, services::ngs2_voice_handle_binding},
            {Service::voice_control, services::ngs2_voice_control_binding},
            {Service::voice_run, services::ngs2_voice_run_binding},
            {Service::port_info, services::ngs2_voice_get_port_info_binding},
            {Service::voice_state_flags, services::ngs2_voice_get_state_flags_binding},
            {Service::voice_query, services::headless_ngs2_binding<services::ngs2_voice_query_nid>},
            {Service::pan_init, services::headless_ngs2_binding<services::ngs2_pan_init_nid>},
            {Service::pan_matrix, services::headless_ngs2_binding<services::ngs2_pan_matrix_nid>},
            {Service::audio_render, services::headless_ngs2_binding<services::ngs2_system_render_nid>},
        };
        for (const auto& call : calls)
            if (call.matches(binding, pc)) return &call;
        return nullptr;
    }

    // Staged creation needs the launcher's allocation and return checks.
    bool continuation() const {
        return service != Service::ngs2_create && service != Service::rack_create;
    }

    uint32_t invoke(services::Ngs2& ngs2, bool loaded, cpu::GuestMemory& memory,
                    const cpu::Registers& args, const auto& mappings, float angle = 0) const {
        if (!loaded) throw std::runtime_error("ngs2_module_not_loaded");
        switch (service) {
        case Service::ngs2_create: return ngs2.create(memory, args.rdi, args.rsi, args.rdx);
        case Service::rack_create: return ngs2.rack_create(memory, args.rdi, args.rsi, args.rdx, args.rcx, args.r8);
        case Service::ngs2_query: return services::Ngs2::query(memory, args.rdi, args.rsi);
        case Service::rack_query: return services::Ngs2::rack_query(memory, args.rdi, args.rsi, args.rdx);
        case Service::rack_info: return ngs2.rack_info(memory, args.rdi, args.rsi, args.rdx);
        case Service::voice_handle: return ngs2.voice_handle(memory, args.rdi, args.rsi, args.rdx);
        case Service::voice_control: return ngs2.headless_voice_control(memory, args.rdi, args.rsi, mappings);
        case Service::voice_run: return ngs2.headless_voice_run(memory, args.rdi, args.rsi, args.rdx);
        case Service::port_info: return ngs2.voice_get_port_info(memory, args.rdi, args.rsi, args.rdx, args.rcx);
        case Service::voice_state_flags: return ngs2.headless_voice_state_flags(memory, args.rdi, args.rsi);
        case Service::voice_query: return ngs2.headless_voice_query(memory, args.rdi, args.rsi, args.rdx, args.rcx);
        case Service::pan_init:
            return ngs2.headless_pan_init(memory, args.rdi, args.rsi, angle, args.rdx);
        case Service::pan_matrix: return ngs2.headless_pan_matrix(memory, args.rdi, args.rsi, args.rdx, args.rcx, args.r8);
        case Service::audio_render: return ngs2.headless_system_render(memory, args.rdi, args.rsi, args.rdx);
        default: throw std::logic_error("invalid_audio_operation");
        }
    }
};
}
