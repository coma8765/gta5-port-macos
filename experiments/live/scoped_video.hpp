#pragma once

#include "profile.hpp"
#include "services/scoped_map.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
class ScopedVideo {
    services::VideoOut port;
    services::VideoBuffers buffers;

    static std::array<uint64_t, 2> stack_args(cpu::GuestMemory& memory, uint64_t rsp) {
        std::array<uint8_t, 16> bytes{};
        if (!rsp || rsp > UINT64_MAX - 23 || memory.read(rsp + 8, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("init_stack_unreadable");
        return std::bit_cast<std::array<uint64_t, 2>>(bytes);
    }

public:
    bool handles(uint64_t pc, std::string_view nid) const {
        if (nid == services::video_out_open_nid) return pc == video_trap;
        if (nid != services::video_attribute_nid && nid != services::video_buffers_nid) return false;
        for (const auto& entry : adapters)
            if (entry.trap == pc && entry.nid == nid && entry.module == "libSceVideoOut") return true;
        return false;
    }

    const services::VideoBuffers::Registration* registration(uint32_t handle) const {
        return buffers.lookup(handle);
    }

    uint64_t dispatch(cpu::Engine& engine, const services::ScopedMap& mappings,
                      std::string_view nid, const cpu::Registers& r) {
        auto& memory = engine.memory();
        if (nid == services::video_out_open_nid) return port.open(r.rdi, r.rsi, r.rdx, r.rcx);
        if (nid == services::video_attribute_nid) {
            if (!port.lookup(1)) throw std::runtime_error("invalid_video_attribute");
            const auto [dcc, clear] = stack_args(memory, r.rsp);
            services::video_attribute(memory, r.rdi, r.rsi, uint32_t(r.rdx), uint32_t(r.rcx),
                                      uint32_t(r.r8), r.r9, uint32_t(dcc), clear);
            return r.rax;
        }
        if (nid == services::video_buffers_nid) {
            const auto [category, option] = stack_args(memory, r.rsp);
            return buffers.register_buffers(memory, port, r.rdi, r.rsi, r.rdx, r.rcx, r.r8, r.r9,
                                            uint32_t(category), option, [&](uint64_t address, uint64_t size) {
                return mappings.owns_virtual(address, size) && engine.gpu_readable(address, size);
            });
        }
        throw std::runtime_error("invalid_scoped_video_call");
    }
};
}
