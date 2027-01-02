#pragma once

#include "profile.hpp"
#include "queue_completion.hpp"
#include "scoped_append.hpp"
#include "services/scoped_map.hpp"
#include "services/counter.hpp"
#include "services/scoped_system_extra.hpp"

#include <array>
#include <bit>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {
// ps5rs data/stubs/by_library/libSceVideoOut.txt.
inline constexpr std::array<std::string_view, 5> scoped_video_nids{
    "utPrVdxio-8", "uquVH4-Du78", "SbU3dwp80lQ", "N5KDtkIjjJ4", "j6RaAUlaLv0"
};
inline constexpr uint64_t scoped_video_extra_offset = 0x610;
inline constexpr std::array<std::string_view, 7> scoped_video_extra_nids{
    "w0hLuNarQxY", "U2JJtSqNKZI", "zgXifHT9ErY", "Nv8c-Kb+DUM",
    "MTxxrOCeSig", "5tRaBjtdTzY", "T4ucGB8CsnM"
};
static_assert(scoped_video_extra_offset + 2 * scoped_video_extra_nids.size() <= 0x620);

class ScopedVideo {
    // A request belongs to the open virtual port. Margins and VRR policy
    // do not change the physical size or refresh rate of the host display.
    struct OutputRequests {
        int32_t top{}, bottom{};
        bool pegged{};
        bool operator==(const OutputRequests&) const = default;
    } requests;
    services::VideoOut port;
    services::VideoBuffers buffers;
    uint64_t flip_count{}, last_counter{}, last_argument{};
    uint32_t current_index{UINT32_MAX};
    bool graphics_started{};

    static constexpr uint32_t invalid_value = 0x80290001, invalid_address = 0x80290002,
        busy = 0x80290009, invalid_handle = 0x8029000b, invalid_event = 0x8029000d,
        unsupported_mode = 0x80290016, unknown_mode = 0x8029001e;

    // AnyPS5 7251c7a8 libSceVideoOut/src/Event.cpp. Decode the entire
    // 32-byte guest kevent, independently of queue and port lifetime.
    static uint32_t event_id(cpu::GuestMemory& memory, uint64_t at) {
        std::array<uint64_t, 4> event;
        if (!services::scoped_io::get(memory, at, event)) return invalid_address;
        if (uint16_t(event[1]) != uint16_t(-13)) return invalid_event;
        switch (event[0]) {
        case 0: case 1: case 2: case 8: case 16: return uint32_t(event[0]);
        default: return invalid_event;
        }
    }

    // Output.cpp:89-119,426-451. Our fixed 59.94 Hz profile only accepts
    // default mode. A 119.88 Hz capability probe returns false, while an
    // attempt to configure it reports the unsupported mode.
    static uint32_t output_mode(cpu::GuestMemory& memory, const cpu::Registers& r, bool configure) {
        if (r.rcx || r.r8) return invalid_value;
        switch (r.rsi) {
        case 1: break;
        case 15: return configure ? unsupported_mode : 0;
        case 4: case 7: case 8: case 12: case 13: case 14: case 16: case 17: case 19:
            return unsupported_mode;
        default: return unknown_mode;
        }
        if (r.rdx) {
            std::array<uint32_t, 16> options;
            if (!services::scoped_io::get(memory, r.rdx, options)) return invalid_address;
            options[3] = 0; // The caller owns the fourth word.
            if (options != std::array<uint32_t, 16>{0x00ff0000}) return invalid_value;
        }
        return configure ? 0 : 1;
    }

    static std::array<uint64_t, 2> stack_args(cpu::GuestMemory& memory, uint64_t rsp) {
        std::array<uint8_t, 16> bytes{};
        if (!rsp || rsp > UINT64_MAX - 23 || memory.read(rsp + 8, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("init_stack_unreadable");
        return std::bit_cast<std::array<uint64_t, 2>>(bytes);
    }

public:
    // A registered surface must not silently acquire a new physical owner.
    std::vector<services::ScopedMap::Pin> pins() const {
        std::vector<services::ScopedMap::Pin> result;
        if (const auto* group = registration(1)) {
            const auto size = group->surface_size();
            result.reserve(group->addresses.size() + group->metadata.size());
            for (auto base : group->addresses) result.push_back({base, size});
            for (auto base : group->metadata) result.push_back({base, group->metadata_size()});
        }
        return result;
    }

    void validate_checkpoint(const cpu::Engine& engine, const services::ScopedMap& mappings) const {
        const auto* group = registration(1);
        const auto* primary = port.lookup(1);
        if ((!primary && (group || flip_count || requests != OutputRequests{})) ||
            (primary && (primary->user != 255 || primary->bus || primary->index)) ||
            (current_index != UINT32_MAX &&
             (!graphics_started || !flip_count || !group || !group->contains(current_index))))
            throw std::runtime_error("invalid_video_checkpoint");
        for (const auto& pin : pins())
            if (!mappings.gpu_readable(engine, pin.address, pin.size))
                throw std::runtime_error("unowned_scoped_surface");
    }

    uint64_t retired_flips() const { return flip_count; }
    uint64_t last_flip_ticks() const { return last_counter; }
    const auto& output_requests() const { return requests; }
    uint64_t retired_surface_sequence(uint32_t index) const {
        return graphics_started && index != UINT32_MAX && index == current_index ? flip_count : 0;
    }
    // Output.cpp:403-412. The scheduler owns the wait after validation.
    uint32_t validate_wait_vblank(uint64_t handle) const {
        return port.lookup(uint32_t(handle)) ? 0u : invalid_handle;
    }

    // VideoOutDriver.cpp:824-841. A blank flip has no image or buffer
    // ticket. The synchronous scoped queue uses its retirement timestamp.
    uint32_t blank_handle() const {
        return port.lookup(1) && flip_count != UINT64_MAX ? 1 : 0;
    }
    void retire_blank(uint64_t ticks) {
        if (!blank_handle()) throw std::runtime_error("invalid_blank_flip");
        current_index = UINT32_MAX;
        last_argument = 0;
        ++flip_count;
        last_counter = ticks;
    }

    // The first graphics submission starts from known empty shader state.
    // Do not assume a reset for later submissions.
    bool fresh_graphics() const { return !graphics_started; }
    // Inspection only. Do not return a color address to a readback consumer.
    void validate_first_compressed_slot(const cpu::Engine& engine, const services::ScopedMap& mappings,
                                        uint32_t handle, uint32_t index) const {
        const auto* group = registration(handle);
        if (!fresh_graphics() || current_index != UINT32_MAX || !handle || blank_handle() != handle ||
            !group || !group->compressed() || !group->contains(index))
            throw std::runtime_error("invalid_scoped_surface_flip");
        const auto size = group->validate(services::VideoBuffers::Policy::scoped);
        const auto slot = index - group->start;
        auto owned = [&](uint64_t address, uint64_t bytes) {
            return !mappings.gpu_alias_overlaps(address,bytes) && mappings.gpu_readable(engine,address,bytes) &&
                   mappings.gpu_writable(engine,address,bytes);
        };
        if (!owned(group->addresses[slot],size) || !owned(group->metadata[slot],group->metadata_size()))
            throw std::runtime_error("unowned_scoped_surface");
    }

    void validate_first_flip(cpu::Engine& engine, const services::ScopedMap& mappings,
                             uint32_t handle, uint32_t index) const {
        if (graphics_started) throw std::runtime_error("invalid_scoped_surface_flip");
        validate_surface(engine, mappings, handle, index);
    }
    void validate_surface(cpu::Engine& engine, const services::ScopedMap& mappings,
                          uint32_t handle, uint32_t index) const {
        const auto* group = registration(handle);
        if (!handle || blank_handle() != handle || !group || !group->contains(index))
            throw std::runtime_error("invalid_scoped_surface_flip");
        const auto size = group->surface_size();
        const auto address = group->address(index);
        if (!size || !mappings.gpu_readable(engine, address, size))
            throw std::runtime_error("unowned_scoped_surface");
    }
    // The synchronous queue has no outstanding presentation ticket.
    // A registered slot is reusable only after it has left scanout.
    uint64_t validate_render_wait(cpu::Engine& engine, const services::ScopedMap& mappings,
                                  uint32_t handle, uint32_t index) const {
        validate_surface(engine, mappings, handle, index);
        if (index == current_index) throw std::runtime_error("scoped_render_would_block");
        return registration(handle)->address(index);
    }

    // A completed segment can publish guest writes without presenting a surface.
    // Scoped render waits precede the flip and check the previous scanout.
    void complete_graphics(QueueCompletion& queue, const auto& frame, uint64_t ticks, auto&& write) {
        auto ticket = frame.handle ? queue.reserve(frame.index) : queue.reserve();
        queue.publish(ticket, write, [&](uint32_t index) noexcept {
            retire_validated_flip(index, frame.argument, ticks);
        });
    }

    void retire_validated_flip(uint32_t index, uint64_t argument, uint64_t ticks) noexcept {
        graphics_started = true;
        current_index = index;
        last_argument = argument;
        last_counter = ticks;
        ++flip_count;
    }

    // AnyPS5 DcbState/src/Display.cpp and Acb/src/Control.cpp share this packet.
    uint64_t record_flip(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack) const {
        if (r.rdi && !port.lookup(uint32_t(r.rsi))) return 0;
        return scoped_append(engine, r, std::array<uint32_t, 6>{0xc004105c, uint32_t(r.rsi),
            uint32_t(r.rdx), uint32_t(r.rcx), uint32_t(r.r8), uint32_t(r.r8 >> 32)}, stack);
    }
    uint64_t record_wait(cpu::Engine& engine, const cpu::Registers& r, ScopedStackBounds stack = {}) const {
        const auto handle = uint32_t(r.rsi);
        if (r.rdi && !port.lookup(handle)) return 0;
        return scoped_append(engine, r, std::array<uint32_t, 4>{0xc0021018u, handle, uint32_t(r.rdx), 0}, stack);
    }

    bool handles(uint64_t pc, std::string_view nid) const {
        if (nid == services::video_out_open_nid) return pc == video_trap;
        for (size_t i = 0; i < scoped_video_nids.size(); ++i)
            if (nid == scoped_video_nids[i]) return pc == traps + 2 * page + 0x600 + 2 * i;
        for (size_t i = 0; i < scoped_video_extra_nids.size(); ++i)
            if (nid == scoped_video_extra_nids[i]) return pc == traps + 2 * page + scoped_video_extra_offset + 2 * i;
        if (nid != services::video_attribute_nid && nid != services::video_buffers_nid) return false;
        for (const auto& entry : adapters)
            if (entry.trap == pc && entry.nid == nid && entry.module == "libSceVideoOut") return true;
        return false;
    }

    const services::VideoBuffers::Registration* registration(uint32_t handle) const {
        return buffers.lookup(handle);
    }

    uint64_t dispatch(cpu::Engine& engine, const services::ScopedMap& mappings,
                      std::string_view nid, const cpu::Registers& r, bool flip_pending = false) {
        auto& memory = engine.memory();
        if (nid == services::video_out_open_nid) return port.open(r.rdi, r.rsi, r.rdx, r.rcx, &memory);
        // AnyPS5 7251c7a8 libSceVideoOut/src/{Output,VideoOutDriver}.cpp
        // and core/libs/SceTypes.hpp. Only the virtual primary port exists.
        const auto& [output_status, close, flip_status, unregister_buffers, wait_vblank] = scoped_video_nids;
        const auto& [configure, event, pending, supported, margins, peg, unpeg] = scoped_video_extra_nids;
        if (nid == event) return event_id(memory, r.rdi);
        if (nid == configure || nid == supported || nid == pending || nid == margins || nid == peg || nid == unpeg) {
            if (!port.lookup(uint32_t(r.rdi))) return invalid_handle;
            if (nid == configure || nid == supported) return output_mode(memory, r, nid == configure);
            if (nid == pending) return flip_pending;
            if (nid == margins) {
                requests.top = int32_t(r.rsi);
                requests.bottom = int32_t(r.rdx);
            } else {
                if (nid == peg && (r.rsi || r.rdx)) throw std::runtime_error("unsupported_video_vrr_arguments");
                requests.pegged = nid == peg;
            }
            return 0;
        }
        if (nid == wait_vblank) return validate_wait_vblank(r.rdi);
        if (nid == unregister_buffers) {
            // Buffer.cpp:371-403. Only group zero can be registered. Our
            // synchronous blank flips never show or queue a color surface.
            const auto handle = uint32_t(r.rdi);
            const auto index = std::bit_cast<int32_t>(uint32_t(r.rsi));
            if (!port.lookup(handle)) return invalid_handle;
            if (index >= 4) throw std::runtime_error("invalid_video_buffer_index");
            if (index != 0 || !buffers.lookup(handle)) return invalid_value;
            if (current_index != UINT32_MAX || flip_pending) return busy;
            buffers = {};
            return 0;
        }
        if (nid == output_status || nid == flip_status || nid == close) {
            const auto handle = uint32_t(r.rdi);
            if (nid != close && !r.rsi) return invalid_address;
            if (!port.lookup(handle)) return invalid_handle;
            if (nid == close) {
                // A port cannot close while a group is registered.
                if (buffers.lookup(handle) || flip_pending) return busy;
                flip_count = last_counter = last_argument = 0;
                requests = {};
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
            status[0] = flip_count;
            constexpr auto hz = services::Counter::frequency();
            status[1] = (last_counter / hz) * 1000000 + (last_counter % hz) * 1000000 / hz;
            status[3] = flip_count ? last_argument : UINT64_MAX;
            status[5] = last_counter;
            status[6] = uint64_t(flip_pending) << 32;
            status[7] = current_index;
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
                // Scanout pins track virtual ranges. A peer view could overwrite
                // a pinned color or metadata plane without waiting for its slot.
                if (mappings.gpu_alias_overlaps(address, size))
                    throw std::runtime_error("aliased_video_buffer");
                return mappings.gpu_readable(engine, address, size);
            }, services::VideoBuffers::Policy::scoped);
        }
        throw std::runtime_error("invalid_scoped_video_call");
    }

    template<class A> void checkpoint(A& ar) {
        ar(port, buffers, flip_count, last_counter, last_argument, current_index, graphics_started, requests);
    }
};
}
