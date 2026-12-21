#pragma once

#include "profile.hpp"
#include "scoped_append.hpp"
#include "services/scoped_map.hpp"
#include "services/counter.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// ps5rs data/stubs/by_library/libSceVideoOut.txt.
inline constexpr std::array<std::string_view, 5> scoped_video_nids{
    "utPrVdxio-8", "uquVH4-Du78", "SbU3dwp80lQ", "N5KDtkIjjJ4", "j6RaAUlaLv0"
};

class ScopedVideo {
    services::VideoOut port;
    services::VideoBuffers buffers;
    uint64_t blank_count{}, last_counter{};

    static std::array<uint64_t, 2> stack_args(cpu::GuestMemory& memory, uint64_t rsp) {
        std::array<uint8_t, 16> bytes{};
        if (!rsp || rsp > UINT64_MAX - 23 || memory.read(rsp + 8, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("init_stack_unreadable");
        return std::bit_cast<std::array<uint64_t, 2>>(bytes);
    }

public:
    // Output.cpp:403-412. The scheduler owns the wait after validation.
    uint32_t validate_wait_vblank(uint64_t handle) const {
        return port.lookup(uint32_t(handle)) ? 0u : 0x8029000bu;
    }

    // VideoOutDriver.cpp:824-841. A blank flip has no image or buffer
    // ticket. The synchronous scoped queue uses its retirement timestamp.
    uint32_t blank_handle() const {
        return port.lookup(1) && blank_count != UINT64_MAX ? 1 : 0;
    }
    void retire_blank(uint64_t ticks) {
        if (!blank_handle()) throw std::runtime_error("invalid_blank_flip");
        ++blank_count;
        last_counter = ticks;
    }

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
        const auto& [output_status, close, flip_status, unregister_buffers, wait_vblank] = scoped_video_nids;
        if (nid == wait_vblank) return validate_wait_vblank(r.rdi);
        if (nid == unregister_buffers) {
            // Buffer.cpp:371-403. Only group zero can be registered. Our
            // synchronous blank flips never show or queue a color surface.
            const auto handle = uint32_t(r.rdi);
            const auto index = std::bit_cast<int32_t>(uint32_t(r.rsi));
            if (!port.lookup(handle)) return 0x8029000bu;
            if (index >= 4) throw std::runtime_error("invalid_video_buffer_index");
            if (index != 0 || !buffers.lookup(handle)) return 0x80290001u;
            buffers = {};
            return 0;
        }
        if (nid == output_status || nid == flip_status || nid == close) {
            constexpr uint32_t invalid_address = 0x80290002, busy = 0x80290009,
                               invalid_handle = 0x8029000b;
            const auto handle = uint32_t(r.rdi);
            if (nid != close && !r.rsi) return invalid_address;
            if (!port.lookup(handle)) return invalid_handle;
            if (nid == close) {
                // No retirement path owns registered buffers in this profile.
                if (buffers.lookup(handle)) return busy;
                blank_count = last_counter = 0;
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
            std::array<uint64_t, 16> status{};
            status[0] = blank_count;
            constexpr auto hz = services::Counter::frequency();
            status[1] = (last_counter / hz) * 1000000 + (last_counter % hz) * 1000000 / hz;
            status[3] = blank_count ? 0 : UINT64_MAX; // Only argument zero is supported.
            status[5] = last_counter;
            status[7] = UINT32_MAX; // currentBuffer = BLANK (-1)
            return write(status);
        }
        if (nid == services::video_attribute_nid) {
            if (!port.lookup(1)) throw std::runtime_error("invalid_video_attribute");
            const auto [dcc, clear] = stack_args(memory, r.rsp);
            // AnyPS5 7251c7a8 libSceVideoOut/src/Buffer.cpp:136-152 and
            // SceTypes.hpp:2305-2318. This void setter only serializes the
            // guest attribute. Registration validates supported surfaces.
            struct Attribute {
                uint32_t reserved, tiling, aspect, width, height, pitch;
                uint64_t option, format, clear_color;
                uint32_t dcc_control, pad;
                uint64_t tail[3];
            };
            static_assert(std::endian::native == std::endian::little && sizeof(Attribute) == 80);
            const Attribute value{0, uint32_t(r.rdx), 0, uint32_t(r.rcx), uint32_t(r.r8), 0,
                                  r.r9, r.rsi, clear, uint32_t(dcc), 0, {}};
            const auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
            if (!r.rdi || r.rdi % 8 || r.rdi > UINT64_MAX - (bytes.size() - 1) ||
                memory.write(r.rdi, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("video_attribute_unwritable");
            return r.rax;
        }
        if (nid == services::video_buffers_nid) {
            const auto [category, option] = stack_args(memory, r.rsp);
            return buffers.register_buffers(memory, port, uint32_t(r.rdi), uint32_t(r.rsi), uint32_t(r.rdx),
                                            r.rcx, uint32_t(r.r8), r.r9,
                                            uint32_t(category), option, [&](uint64_t address, uint64_t size) {
                return mappings.owns_virtual(address, size) && engine.gpu_readable(address, size);
            }, services::VideoBuffers::Policy::scoped);
        }
        throw std::runtime_error("invalid_scoped_video_call");
    }

    template<class A> void checkpoint(A& ar) { ar(port, buffers, blank_count, last_counter); }
};
}
