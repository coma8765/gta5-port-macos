#pragma once

#include "profile.hpp"
#include "scoped_append.hpp"
#include "services/scoped_map.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// ps5rs data/stubs/by_library/libSceVideoOut.txt.
inline constexpr std::array<std::string_view, 3> scoped_video_nids{
    "utPrVdxio-8", "uquVH4-Du78", "SbU3dwp80lQ"
};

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
    // AnyPS5 DcbState/src/Display.cpp and Acb/src/Control.cpp share this packet.
    uint64_t record_flip(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack) const {
        if (r.rdi && !port.lookup(uint32_t(r.rsi))) return 0;
        return scoped_append(engine, r, std::array<uint32_t, 6>{0xc004105c, uint32_t(r.rsi),
            uint32_t(r.rdx), uint32_t(r.rcx), uint32_t(r.r8), uint32_t(r.r8 >> 32)}, stack);
    }
    uint64_t record_wait(cpu::Engine& engine, const cpu::Registers& r) const {
        return agc_wait_safe(engine, r, port);
    }

    bool handles(uint64_t pc, std::string_view nid) const {
        if (nid == services::video_out_open_nid) return pc == video_trap;
        for (size_t i = 0; i < scoped_video_nids.size(); ++i)
            if (nid == scoped_video_nids[i]) return pc == traps + 2 * page + 0x600 + 2 * i;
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
        // AnyPS5 7251c7a8 libSceVideoOut/src/{Output,VideoOutDriver}.cpp
        // and core/libs/SceTypes.hpp. Only the virtual primary port exists.
        const auto& [output_status, close, flip_status] = scoped_video_nids;
        if (nid == output_status || nid == flip_status || nid == close) {
            constexpr uint32_t invalid_address = 0x80290002, busy = 0x80290009,
                               invalid_handle = 0x8029000b;
            const auto handle = uint32_t(r.rdi);
            if (nid != close && !r.rsi) return invalid_address;
            if (!port.lookup(handle)) return invalid_handle;
            if (nid == close) {
                // No retirement path owns registered buffers in this profile.
                if (buffers.lookup(handle)) return busy;
                port = {};
                return 0;
            }
            static_assert(std::endian::native == std::endian::little);
            const auto write = [&](const auto& words) -> uint32_t {
                const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(words)>>(words);
                if (r.rsi > UINT64_MAX - (bytes.size() - 1) ||
                    memory.write(r.rsi, bytes) != cpu::CopyResult::ok) return invalid_address;
                return 0;
            };
            if (nid == output_status) {
                // Fixed 2160p SDR output at 59.94 Hz for the 3840x2160 profile.
                return write(std::array<uint32_t, 12>{2, 1, 3});
            }
            // Scoped execution stops on the first submission. The initial PS5
            // flip state has no flip argument or current buffer, and no ticks.
            std::array<uint32_t, 32> initial{};
            initial[6] = initial[7] = UINT32_MAX; // int64_t flipArg = -1
            initial[14] = UINT32_MAX;             // int32_t currentBuffer = -1
            return write(initial);
        }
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

    template<class A> void checkpoint(A& ar) { ar(port, buffers); }
};
}
