#pragma once

#include "ps5/cpu.hpp"
#include "gpu/video_slots.hpp"
#include "services/video_out.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ps5::services {
// https://github.com/claimore22/ps5rs/blob/6122a08e05bebf74f997358fa6ed3138e11fedeb/data/stubs/by_library/libSceVideoOut.txt#L39
inline constexpr auto video_buffers_nid = "rKBUtgRrtbk";

inline bool video_buffers_binding(const loader::Binding& binding, uint64_t trap) {
    return trap && trap != UINT64_MAX &&
           runtime_function_binding(binding, trap, "libSceVideoOut.prx", video_buffers_nid);
}

// sceVideoOutRegisterBuffers2. The session owns one uncompressed group on
// its primary port. The allocator retains ownership of all guest pixels.
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/prx/libSceVideoOut/src/Buffer.cpp#L186-L224
// https://github.com/boykopovar/AnyPS5/blob/7251c7a862859da6026950850db2287ae027ba14/core/libs/SceTypes.hpp#L2305-L2324
// https://github.com/project-oops/obSCEne/blob/de5efc406319ade18df00654025494804405a7fb/src/probe/display.c#L671-L691
class VideoBuffers {
public:
    enum class Policy { strict, scoped };
    template<class A> void checkpoint(A& ar) { ar(group); }

    // Qualified 3840x2160 tiled footprint, including allocator padding.
    static constexpr uint64_t buffer_size = 33423360;
    static constexpr uint64_t alignment = 65536;
    struct Registration {
        uint32_t handle{};
        std::vector<uint64_t> addresses;
        std::array<uint8_t, 80> attribute{};
        uint32_t start{};

        bool operator==(const Registration&) const = default;

        bool contains(uint64_t slot) const {
            return slot >= start && slot - start < addresses.size();
        }
        uint64_t address(uint64_t slot) const {
            if (!contains(slot)) throw std::runtime_error("invalid_video_buffer_index");
            return addresses[slot - start];
        }

        template<class A> void checkpoint(A& ar) {
            uint32_t count = addresses.size();
            ar(handle, start, count, attribute);
            if (handle != 1 || !gpu::valid_video_range(start, count))
                throw std::runtime_error("invalid_video_registration_checkpoint");
            if (ar.loading()) addresses.resize(count);
            for (auto& address : addresses) ar(address);
            validate(Policy::scoped);
        }

        uint64_t surface_size(Policy policy = Policy::scoped) const {
            using Attribute = std::array<uint32_t, 20>;
            const auto attr = std::bit_cast<Attribute>(attribute);
            uint64_t extent = buffer_size;
            if (policy == Policy::scoped) {
                // AnyPS5 7251c7a8 DisplayBuffer.cpp:281-309, Buffer.cpp:16-37.
                // RegisterBuffers2 keeps 64 KiB alignment even for linear PS5
                // surfaces. Only the two uncompressed 8-bit layouts are scoped.
                const auto mode = attr[1], width = attr[3], height = attr[4], pitch = attr[5];
                if (mode > 1 || !width || width > 16384 || !height || height > 16384 ||
                    (pitch && (!mode || pitch < width || pitch > 16384)) ||
                    (attr[8] != 0 && attr[8] != 0x22000000) ||
                    attr != Attribute{0, mode, 0, width, height, pitch, 0, 0, attr[8], 0x80000000})
                    throw std::runtime_error("unsupported_video_buffer_attribute");
                extent = mode ? uint64_t(pitch ? pitch : width) * height * 4
                              : uint64_t((width + 127) / 128) * ((height + 127) / 128) * 65536;
            } else if (attr != Attribute{0, 0, 0, 3840, 2160, 0, 0, 0, 0x22000000, 0x80000000}) {
                throw std::runtime_error("unsupported_video_buffer_attribute");
            }
            return extent;
        }

        uint64_t validate(Policy policy) const {
            const auto extent = surface_size(policy);
            for (size_t i = 0; i < addresses.size(); ++i) {
                const auto base = addresses[i];
                if (!base || base % alignment || base > UINT64_MAX - extent)
                    throw std::runtime_error("unsupported_video_buffer");
                for (size_t j = 0; j < i; ++j)
                    if (base < addresses[j] + extent && addresses[j] < base + extent)
                        throw std::runtime_error("overlapping_video_buffers");
            }
            return extent;
        }
    };

    const Registration* lookup(uint32_t handle) const {
        return group && group->handle == handle ? &*group : nullptr;
    }

    template<class IsMapped>
    int32_t register_buffers(cpu::GuestMemory& memory, const VideoOut& video,
                             uint64_t handle, uint64_t set_index, uint64_t start,
                             uint64_t buffers, uint64_t count, uint64_t attribute,
                             uint64_t category, uint64_t option, IsMapped is_mapped,
                             Policy policy = Policy::strict) {
        if (handle != 1 || !video.lookup(1)) throw std::runtime_error("invalid_video_port");
        if (group) throw std::runtime_error("video_buffers_already_registered");
        // The legacy submission channel transports exactly two zero-based addresses.
        if (set_index || category || option || !gpu::valid_video_range(start, count) ||
            (policy == Policy::strict && (start || count != 2)))
            throw std::runtime_error("unsupported_video_buffer_group");

        static_assert(std::endian::native == std::endian::little);
        Registration candidate{1, {}, {}, uint32_t(start)};
        if (!attribute || attribute % 8 || attribute > UINT64_MAX - 79 ||
            memory.read(attribute, candidate.attribute) != cpu::CopyResult::ok)
            throw std::runtime_error("video_buffer_attribute_unreadable");
        constexpr size_t stride = 32;
        std::array<uint8_t, stride * gpu::video_slot_count> bytes{};
        const auto length = stride * count;
        if (!buffers || buffers % 8 || buffers > UINT64_MAX - (length - 1) ||
            memory.read(buffers, std::span(bytes).first(length)) != cpu::CopyResult::ok)
            throw std::runtime_error("video_buffers_unreadable");
        const auto fields = std::bit_cast<std::array<uint64_t, 4 * gpu::video_slot_count>>(bytes);
        candidate.addresses.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            if (fields[4 * i + 1] || fields[4 * i + 2] || fields[4 * i + 3])
                throw std::runtime_error("unsupported_video_buffer");
            candidate.addresses.push_back(fields[4 * i]);
        }
        const auto extent = candidate.validate(policy);
        for (auto base : candidate.addresses)
            if (!is_mapped(base, extent)) throw std::runtime_error("video_buffer_unmapped");
        group = std::move(candidate);
        return 0;
    }

private:
    std::optional<Registration> group;
};
}
