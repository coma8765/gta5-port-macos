#pragma once

#include "scoped_video.hpp"
#include "cpu/zero_snapshot.hpp"
#include "../gpu/offline_display.hpp"
#include "../gpu/realtime_surface_write.hpp"
#include "../gpu/save.hpp"

#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace ps5::runtime::live_profile {

// DisplayFormat.cpp selects RGBA8 for 0x8000000022000000 and BGRA8
// for 0x8000000000000000. Preserve the guest's RGB bytes without gamma
// conversion, alpha blending, or exporting row and tile padding.
enum class DisplayOutput { ppm, rgba };

template<DisplayOutput output>
inline std::vector<uint8_t> scoped_display_pixels(const gpu::OfflineDisplay& display,
        uint32_t index, std::span<const uint8_t> guest) {
    display.validate();
    if (index >= display.addresses.size() || guest.size() != display.allocation_size())
        throw std::runtime_error("invalid_scoped_readback");
    const auto width = display.width, height = display.height;
    std::vector<uint8_t> linear;
    if (!display.mode) {
        linear.resize(size_t(width) * height * 4);
        gpu::realtime_detail::unpack_attachment(gpu::rgba_tiles(display.addresses[index], width, height),
                                                guest, linear);
        guest = linear;
    }
    constexpr bool ppm_output = output == DisplayOutput::ppm;
    std::string header;
    if constexpr (ppm_output) header = "P6\n" + std::to_string(width) + " " + std::to_string(height) + "\n255\n";
    constexpr unsigned channels = ppm_output ? 3 : 4;
    std::vector<uint8_t> pixels(header.size() + size_t(width) * height * channels);
    std::copy(header.begin(), header.end(), pixels.begin());
    auto* pixel = pixels.data() + header.size();
    const unsigned red = display.format ? 0 : 2;
    const size_t pitch = display.pitch ? display.pitch : width;
    for (uint32_t y = 0; y < height; ++y) {
        const auto* row = guest.data() + y * pitch * 4;
        for (uint32_t x = 0; x < width; ++x, pixel += channels, row += 4) {
            pixel[0] = row[red];
            pixel[1] = row[1];
            pixel[2] = row[2 - red];
            if constexpr (!ppm_output) pixel[3] = row[3];
        }
    }
    return pixels;
}

inline auto scoped_readback_ppm(const gpu::OfflineDisplay& display, uint32_t index,
                                std::span<const uint8_t> guest) {
    return scoped_display_pixels<DisplayOutput::ppm>(display, index, guest);
}

// Session-local diagnostic state only. Compare across alternating slots.
// Raw equality avoids untile/encode work. PPM equality also excludes alpha,
// pitch and tile padding changes. Advance the cache only after saving.
class ScopedReadback {
    gpu::OfflineDisplay previous{};
    std::vector<uint8_t> scratch, last_guest, last_ppm;
    std::string last_directory;
    bool last_zero{};

    // The immutable zero pattern lets checked backends scan a single stream.
    // Prove the entire saved allocation, including alpha and tile padding.
    static bool all_zero(std::span<const uint8_t> bytes) {
        const auto block = cpu::zero_snapshot();
        while (!bytes.empty()) {
            const auto n = std::min(block.size(), bytes.size());
            if (std::memcmp(bytes.data(), block.data(), n)) return false;
            bytes = bytes.subspan(n);
        }
        return true;
    }

    std::optional<bool> matches(cpu::GuestMemory& memory, uint64_t address) const {
        if (!last_zero) return memory.compare_snapshot(address, last_guest);
        const auto block = cpu::zero_snapshot();
        for (size_t i = 0; i < last_guest.size(); i += block.size()) {
            const auto part = block.first(std::min(block.size(), last_guest.size() - i));
            const auto equal = memory.compare_snapshot(address + i, part);
            if (!equal.value_or(false)) return equal;
        }
        return true;
    }
public:
    void capture(const gpu::OfflineDisplay& display, uint32_t index, std::string_view directory,
                 bool changes_only, cpu::GuestMemory& memory, auto&& save) {
        display.validate();
        const auto bytes = display.allocation_size();
        if (index >= display.addresses.size() || bytes > (64u << 20))
            throw std::runtime_error("invalid_scoped_readback");
        const auto address = display.addresses[index];
        const bool same_stream = changes_only && directory == last_directory;
        const bool comparable = same_stream && display == previous && last_guest.size() == bytes;
        // The paused guest cannot change slots between comparison and read.
        // Only a confirmed match skips the read. Unsupported layouts and
        // pending GPU writes require normal synchronization via memory.read.
        std::optional<bool> equal;
        if (comparable) {
            equal = matches(memory, address);
            if (equal.value_or(false)) return;
        }
        std::vector<uint8_t> temporary;
        auto& guest = changes_only ? scratch : temporary;
        guest.resize(bytes);
        if (memory.read(address, guest) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_surface");
        if (comparable && !equal.has_value() && guest == last_guest) return;
        auto ppm = scoped_readback_ppm(display, index, guest);
        if (!same_stream || ppm != last_ppm) save(ppm);
        if (changes_only) {
            last_directory = directory;
            previous = display;
            last_zero = all_zero(guest);
            last_guest.swap(guest);
            last_ppm = std::move(ppm);
        } else {
            last_directory.clear();
        }
    }
};

// Only a retired flip can reach either consumer. Snapshot while the guest is paused.
inline void output_scoped_flip(cpu::Engine& engine, const ScopedVideo& video, uint32_t handle,
                               uint32_t index, ScopedReadback& readback, bool visible, auto&& present) {
    if (!handle) return;
    const char* directory = std::getenv("PS5_SCOPED_READBACK_DIR");
    const bool dump = directory && *directory;
    if (!dump && !visible) return;
    const auto* group = video.registration(handle);
    const auto sequence = video.retired_surface_sequence(index);
    if (!sequence || !group || index >= group->addresses.size())
        throw std::runtime_error("invalid_scoped_readback");
    const auto attr = std::bit_cast<std::array<uint32_t, 20>>(group->attribute);
    const gpu::OfflineDisplay display{handle, attr[3], attr[4], group->addresses, attr[1], attr[5], attr[8]};
    display.validate();
    const auto address = group->addresses[index];
    const auto bytes = display.allocation_size();
    if (attr[9] != 0x80000000 || bytes > (64u << 20) || !engine.gpu_readable(address, bytes))
        throw std::runtime_error("invalid_scoped_readback");
    if (visible) {
        std::vector<uint8_t> guest(bytes);
        if (engine.memory().read(address, guest) != cpu::CopyResult::ok)
            throw std::runtime_error("unreadable_scoped_surface");
        present(display.width, display.height, scoped_display_pixels<DisplayOutput::rgba>(display, index, guest));
    }
    if (!dump) return;
    const char* flag = std::getenv("PS5_SCOPED_READBACK_CHANGES");
    readback.capture(display, index, directory, flag && std::string_view(flag) == "1",
        engine.memory(),
        [&](std::span<const uint8_t> ppm) {
            struct stat info{};
            if ((mkdir(directory, 0700) && errno != EEXIST) || lstat(directory, &info) || !S_ISDIR(info.st_mode))
                throw std::runtime_error("capture_create_failed");
            const auto path = std::string(directory) + "/flip-" + std::to_string(sequence) + ".ppm";
            gpu::save_capture(path.c_str(), ppm);
        });
}

} // namespace ps5::runtime::live_profile
