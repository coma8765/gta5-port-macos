#pragma once

#include "ps5/cpu.hpp"
#include "services/video_out.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <stdexcept>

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
        uint32_t handle;
        std::array<uint64_t, 2> addresses;
        std::array<uint8_t, 80> attribute;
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
        if (set_index || start || count != 2 || category || option)
            throw std::runtime_error("unsupported_video_buffer_group");

        static_assert(std::endian::native == std::endian::little);
        Registration candidate{1, {}, {}};
        if (!attribute || attribute % 8 ||
            memory.read(attribute, candidate.attribute) != cpu::CopyResult::ok)
            throw std::runtime_error("video_buffer_attribute_unreadable");
        using Attribute = std::array<uint32_t, 20>;
        const auto attr = std::bit_cast<Attribute>(candidate.attribute);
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

        std::array<uint8_t, 64> bytes{};
        if (!buffers || buffers % 8 || memory.read(buffers, bytes) != cpu::CopyResult::ok)
            throw std::runtime_error("video_buffers_unreadable");
        const auto fields = std::bit_cast<std::array<uint64_t, 8>>(bytes);
        for (size_t i = 0; i < candidate.addresses.size(); ++i) {
            const auto address = fields[4 * i];
            if (!address || address % alignment || address > UINT64_MAX - extent ||
                fields[4 * i + 1] || fields[4 * i + 2] || fields[4 * i + 3])
                throw std::runtime_error("unsupported_video_buffer");
            candidate.addresses[i] = address;
        }
        const auto [a, b] = candidate.addresses;
        if (a < b + extent && b < a + extent)
            throw std::runtime_error("overlapping_video_buffers");
        if (!is_mapped(a, extent) || !is_mapped(b, extent))
            throw std::runtime_error("video_buffer_unmapped");
        group = candidate;
        return 0;
    }

private:
    std::optional<Registration> group;
};
}
