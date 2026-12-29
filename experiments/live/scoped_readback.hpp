#pragma once

#include "scoped_video.hpp"
#include "cpu/zero_snapshot.hpp"
#include "../gpu/offline_display.hpp"
#include "../gpu/realtime_surface_write.hpp"
#include "../gpu/save.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <cstdlib>
#include <sstream>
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
    if (!display.contains(index) || guest.size() != display.allocation_size())
        throw std::runtime_error("invalid_scoped_readback");
    const auto width = display.width, height = display.height;
    std::vector<uint8_t> linear;
    if (!display.mode) {
        linear.resize(size_t(width) * height * 4);
        gpu::realtime_detail::unpack_attachment(gpu::rgba_tiles(display.address(index), width, height),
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

// A sidecar describes a retired readback only. The digest excludes the PPM
// header. Exact pixel equality, never the digest, decides whether to save.
struct ScopedFrame {
    uint64_t saved_sequence{};
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest{};
    bool solid{};

    std::string metadata(const gpu::OfflineDisplay& display, uint32_t slot, uint64_t sequence) const {
        std::ostringstream out;
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.imbue(std::locale::classic());
        out << R"({"retired_sequence":)" << sequence << R"(,"slot":)" << slot
            << R"(,"handle":)" << display.handle << R"(,"width":)" << display.width
            << R"(,"height":)" << display.height << R"(,"mode":)" << display.mode
            << R"(,"pitch":)" << display.pitch << R"(,"format":)" << display.format
            << R"(,"frame":"flip-)" << saved_sequence << R"(.ppm","duplicate":)"
            << std::boolalpha << (sequence != saved_sequence) << R"(,"solid_rgb":)" << solid
            << R"(,"rgb_sha256":")";
        constexpr char hex[] = "0123456789abcdef";
        for (auto b : digest) out << hex[b >> 4] << hex[b & 15];
        out << "\"}\n";
        return out.str();
    }
};

// Session-local diagnostic state only. Compare across alternating slots.
// Raw equality avoids untile/encode work. PPM equality also excludes alpha,
// pitch and tile padding changes. Advance the cache only after saving.
class ScopedReadback {
    gpu::OfflineDisplay previous{};
    std::vector<uint8_t> scratch, last_guest, last_ppm;
    std::string last_directory;
    bool last_zero{};
    uint64_t observed{};
    ScopedFrame saved{};
    unsigned records{};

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
    // Bound first-frame diagnostics independently of the existing PPM stream.
    static constexpr unsigned record_limit = 256;
    // After the initial history, only newly saved changes can consume this reserve.
    static constexpr unsigned late_change_limit = 16;

    void capture(const gpu::OfflineDisplay& display, uint32_t index, uint64_t sequence,
                 std::string_view directory, bool changes_only, cpu::GuestMemory& memory, auto&& publish) {
        display.validate();
        const auto bytes = display.allocation_size();
        if (!display.contains(index) || bytes > (64u << 20) || sequence <= observed)
            throw std::runtime_error("invalid_scoped_readback");
        const auto address = display.address(index);
        const bool same_stream = changes_only && directory == last_directory;
        const bool comparable = same_stream && display == previous && last_guest.size() == bytes;
        // Only a confirmed match skips the synchronized read.
        const auto equal = comparable ? matches(memory, address) : std::nullopt;
        std::vector<uint8_t> temporary, ppm;
        auto& guest = changes_only ? scratch : temporary;
        if (!equal.value_or(false)) {
            guest.resize(bytes);
            if (memory.read(address, guest) != cpu::CopyResult::ok)
                throw std::runtime_error("unreadable_scoped_surface");
            if (!comparable || equal.has_value() || guest != last_guest)
                ppm = scoped_readback_ppm(display, index, guest);
        }

        const bool refresh = changes_only && !ppm.empty();
        const bool write = !ppm.empty() && (!same_stream || ppm != last_ppm);
        // Stage allocating cache changes before publishing either file.
        std::string next_directory;
        gpu::OfflineDisplay next{};
        if (refresh && !comparable) {
            next_directory = directory;
            next = display;
        }
        auto frame = saved;
        const bool record = records < record_limit ||
                            (changes_only && write && records < record_limit + late_change_limit);
        if (record && write) {
            const auto rgb = std::span(ppm).last(size_t(display.width) * display.height * 3);
            frame.saved_sequence = sequence;
            CC_SHA256(rgb.data(), static_cast<CC_LONG>(rgb.size()), frame.digest.data());
            // Comparing adjacent triples also covers a single-pixel fill.
            frame.solid = !std::memcmp(rgb.data(), rgb.data() + 3, rgb.size() - 3);
        }
        if (write || record)
            publish(write ? std::span<const uint8_t>(ppm) : std::span<const uint8_t>{},
                    record ? frame.metadata(display, index, sequence) : std::string{});
        observed = sequence;
        if (record) {
            ++records;
            saved = frame;
        }
        if (!changes_only) last_directory.clear();
        if (refresh) {
            if (!comparable) {
                last_directory.swap(next_directory);
                previous = std::move(next);
            }
            last_zero = all_zero(guest);
            last_guest.swap(guest);
            if (write) last_ppm.swap(ppm);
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
    if (!sequence || !group || !group->contains(index))
        throw std::runtime_error("invalid_scoped_readback");
    const auto attr = std::bit_cast<std::array<uint32_t, 20>>(group->attribute);
    const gpu::OfflineDisplay display{handle, attr[3], attr[4], group->addresses, attr[1], attr[5], attr[8], group->start};
    display.validate();
    const auto address = group->address(index);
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
    readback.capture(display, index, sequence, directory, flag && std::string_view(flag) == "1",
        engine.memory(),
        [&](std::span<const uint8_t> ppm, const std::string& metadata) {
            struct stat info{};
            if ((mkdir(directory, 0700) && errno != EEXIST) || lstat(directory, &info) || !S_ISDIR(info.st_mode))
                throw std::runtime_error("capture_create_failed");
            const auto path = std::string(directory) + "/flip-" + std::to_string(sequence);
            const auto image = path + ".ppm";
            const auto sidecar = path + ".json";
            if (!ppm.empty()) gpu::save_capture(image.c_str(), ppm);
            try {
                if (!metadata.empty())
                    gpu::save_capture(sidecar.c_str(), {reinterpret_cast<const uint8_t*>(metadata.data()), metadata.size()});
            } catch (...) {
                if (!ppm.empty()) unlink(image.c_str());
                throw;
            }
        });
}

} // namespace ps5::runtime::live_profile
