#pragma once

#include "../gpu/save.hpp"
#include <filesystem>
#include <iomanip>
#include <limits>
#include <sstream>
#include <vector>
#include <zlib.h>

namespace ps5::runtime::live_profile {
// Keep the diagnostic window bounded even during a long interactive session.
// Only the guest thread touches the buffered math rows. GPU/retirement threads
// use immutable paths and distinct files.
class MenuTrace {
    const std::filesystem::path directory;
    std::ostringstream rows;
    unsigned count{};

    void save(unsigned sequence, const char* suffix, std::span<const uint8_t> data) const {
        gpu::save_capture((directory / (std::to_string(sequence) + suffix)).c_str(), data);
    }
public:
    explicit MenuTrace(std::filesystem::path path) : directory(std::move(path)) {
        rows.imbue(std::locale::classic());
        rows << std::setprecision(std::numeric_limits<float>::max_digits10);
    }
    static bool detail(unsigned seq) {
        return seq == 969 || seq == 970 || (seq >= 1829 && seq <= 1833);
    }
    void math(unsigned seq, uint64_t caller, bool sine, float x, float y) {
        if (!detail(seq)) return;
        if (++count > 8192) throw std::runtime_error("menu_trace_math_limit");
        rows << caller << (sine ? ",sinf," : ",fmodf,") << x << ',';
        if (!sine) rows << y;
        rows << '\n';
    }
    void submitted(unsigned seq) {
        if (!detail(seq) || !count) return;
        const auto text = rows.str();
        save(seq, ".math.csv", {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
        rows.str({});
        count = 0;
    }
    void fragment(unsigned seq, size_t ordinal, size_t offset, std::span<const uint8_t> bytes) const {
        if (detail(seq) && ordinal == 69 && offset == 16565 && bytes.size() == 1456)
            save(seq, ".fragment1.bin", bytes);
    }
    void pixels(unsigned seq, std::span<const uint8_t> rgba) const {
        if (!((seq >= 962 && seq <= 975) || (seq >= 1830 && seq <= 1843) ||
              (seq >= 2010 && seq <= 2025)) || rgba.empty()) return;
        if (rgba.size() != 3840 * 2160 * 4) throw std::runtime_error("unexpected_menu_trace_dimensions");
        uLongf length = compressBound(rgba.size());
        std::vector<uint8_t> packed(length);
        if (compress2(packed.data(), &length, rgba.data(), rgba.size(), Z_BEST_SPEED) != Z_OK)
            throw std::runtime_error("menu_trace_compression_failed");
        save(seq, ".rgba.z", {packed.data(), length});
    }
};
}
