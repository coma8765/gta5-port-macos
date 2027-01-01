#pragma once

#include "ps5/cpu.hpp"
#include "gpu/video_slots.hpp"
#include "services/video_out.hpp"

#include <algorithm>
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

// sceVideoOutRegisterBuffers2. The session owns one registered group on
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
    struct MetadataWrite { uint64_t address, bytes; };
    struct Registration {
        uint32_t handle{};
        std::vector<uint64_t> addresses;
        std::array<uint8_t, 80> attribute{};
        uint32_t start{};
        std::vector<uint64_t> metadata{};

        bool compressed() const { return !metadata.empty(); }

        bool operator==(const Registration&) const = default;

        bool contains(uint64_t slot) const {
            return slot >= start && slot - start < addresses.size();
        }
        uint64_t address(uint64_t slot) const {
            if (!contains(slot)) throw std::runtime_error("invalid_video_buffer_index");
            // Existing attachment and readback consumers require plain pixels.
            // Never hand them a DCC plane without interpreting its metadata.
            if (compressed()) throw std::runtime_error("unsupported_compressed_video_surface");
            return addresses[slot - start];
        }

        template<class A> void checkpoint(A& ar) {
            uint32_t count = addresses.size();
            ar(handle, start, count, attribute);
            if (handle != 1 || !gpu::valid_video_range(start, count))
                throw std::runtime_error("invalid_video_registration_checkpoint");
            if (ar.loading()) addresses.resize(count);
            for (auto& address : addresses) ar(address);
            uint32_t category = compressed();
            ar(category);
            if (category > 1) throw std::runtime_error("invalid_video_registration_checkpoint");
            if (ar.loading()) metadata.resize(category ? count : 0);
            for (auto& address : metadata) ar(address);
            validate(Policy::scoped);
        }

        uint64_t surface_size(Policy policy = Policy::scoped) const {
            using Attribute = std::array<uint32_t, 20>;
            const auto attr = std::bit_cast<Attribute>(attribute);
            uint64_t extent = buffer_size;
            if (policy == Policy::scoped) {
                // AnyPS5 7251c7a8 DisplayBuffer.cpp:281-309, Buffer.cpp:16-37.
                // RegisterBuffers2 keeps 64 KiB alignment even for linear PS5
                // surfaces. For tiled DCC only accept the block layout fields
                // from VideoOutDriver.hpp and a zero register clear color.
                const uint32_t control = compressed() ? attr[12] : 0;
                const auto mode = attr[1], width = attr[3], height = attr[4], pitch = attr[5];
                if ((compressed() && (mode || (control & ~0x10026cu))) ||
                    mode > 1 || !width || width > 16384 || !height || height > 16384 ||
                    (pitch && (!mode || pitch < width || pitch > 16384)) ||
                    (attr[8] != 0 && attr[8] != 0x22000000) ||
                    attr != Attribute{0, mode, 0, width, height, pitch, 0, 0, attr[8], 0x80000000, 0, 0, control})
                    throw std::runtime_error("unsupported_video_buffer_attribute");
                extent = mode ? uint64_t(pitch ? pitch : width) * height * 4
                              : uint64_t((width + 127) / 128) * ((height + 127) / 128) * 65536;
            } else if (attr != Attribute{0, 0, 0, 3840, 2160, 0, 0, 0, 0x22000000, 0x80000000}) {
                throw std::runtime_error("unsupported_video_buffer_attribute");
            }
            return extent;
        }

        // AnyPS5 7251c7a8 DccMetadata.cpp:475-482. Each 512x512
        // metadata block covers sixteen 128x128 four-byte color tiles.
        uint64_t metadata_size() const {
            if (!compressed()) return 0;
            const auto attr = std::bit_cast<std::array<uint32_t, 20>>(attribute);
            return ((uint64_t(attr[3]) + 511) / 512) * ((uint64_t(attr[4]) + 511) / 512) * 4096;
        }

        // Supply actual display metadata writes for one overwrite. Coverage
        // alone establishes neither the DCC contents nor readiness for scanout.
        void validate_metadata_overwrite(uint64_t slot, uint64_t color,
                                         std::span<const MetadataWrite> writes) const {
            if (!compressed() || !gpu::valid_video_range(start, addresses.size()) ||
                !contains(slot) || addresses[slot - start] != color)
                throw std::runtime_error("video_metadata_slot_mismatch");
            validate(Policy::scoped);
            const auto base = metadata[slot - start], end = base + metadata_size();
            std::vector<MetadataWrite> ordered(writes.begin(), writes.end());
            std::ranges::sort(ordered, {}, &MetadataWrite::address);
            auto covered = base;
            for (const auto& [address, bytes] : ordered) {
                if (!bytes || address < base || address >= end || bytes > end - address)
                    throw std::runtime_error("invalid_video_metadata_write");
                if (address > covered) throw std::runtime_error("incomplete_video_metadata");
                covered = std::max(covered, address + bytes);
            }
            if (covered != end) throw std::runtime_error("incomplete_video_metadata");
        }

        uint64_t validate(Policy policy) const {
            if (compressed() && (policy != Policy::scoped || metadata.size() != addresses.size()))
                throw std::runtime_error("unsupported_video_buffer_group");
            const auto extent = surface_size(policy);
            for (size_t i = 0; i < addresses.size(); ++i) {
                const auto base = addresses[i];
                if (!base || base % alignment || base > UINT64_MAX - extent)
                    throw std::runtime_error("unsupported_video_buffer");
                for (size_t j = 0; j < i; ++j)
                    if (base < addresses[j] + extent && addresses[j] < base + extent)
                        throw std::runtime_error("overlapping_video_buffers");
            }
            const auto bytes = metadata_size();
            for (size_t i = 0; i < metadata.size(); ++i) {
                const auto base = metadata[i];
                if (!base || base % 4096 || base > UINT64_MAX - bytes)
                    throw std::runtime_error("invalid_video_metadata");
                for (auto color : addresses)
                    if (base < color + extent && color < base + bytes)
                        throw std::runtime_error("overlapping_video_buffers");
                for (size_t j = 0; j < i; ++j)
                    if (base < metadata[j] + bytes && metadata[j] < base + bytes)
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
        if (set_index || category > 1 || option || !gpu::valid_video_range(start, count) ||
            (policy == Policy::strict && (category || start || count != 2)))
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
            const auto keys = fields[4 * i + 1];
            if (category && !keys) throw std::runtime_error("unsupported_video_buffer_group");
            if ((!category && keys) || fields[4 * i + 2] || fields[4 * i + 3])
                throw std::runtime_error("unsupported_video_buffer");
            candidate.addresses.push_back(fields[4 * i]);
            if (category) candidate.metadata.push_back(keys);
        }
        const auto extent = candidate.validate(policy);
        for (auto base : candidate.addresses)
            if (!is_mapped(base, extent)) throw std::runtime_error("video_buffer_unmapped");
        for (auto base : candidate.metadata)
            if (!is_mapped(base, candidate.metadata_size())) throw std::runtime_error("video_metadata_unmapped");
        group = std::move(candidate);
        return 0;
    }

private:
    std::optional<Registration> group;
};
}
