#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string_view>

namespace ps5::runtime::live_profile {

// A draw parser sees only one subspan. Retain its validation site and local
// word offset until the caller can identify the complete command segment.
struct ScopedDrawFailure final : std::runtime_error {
    size_t offset;
    unsigned line;
    ScopedDrawFailure(const char* reason, size_t offset, unsigned line)
        : std::runtime_error(reason), offset(offset), line(line) {}
};

// Failure only. Never follow pointers or export arbitrary inline payloads.
inline void trace_gpu_failure(uint32_t sequence, bool resumed, bool parent, size_t index,
                              std::span<const uint32_t> words, size_t offset,
                              const char* site, unsigned line) noexcept {
    const auto* option = std::getenv("PS5_TRACE_GPU_FAILURE");
    if (!option || std::string_view(option) != "1" || offset > words.size()) return;
    std::array<char, 16384> text;
    size_t used = 0;
    auto append = [&](const char* format, auto... args) {
        const auto size = text.size() - used;
        if (size <= 1) return;
        const int n = std::snprintf(text.data() + used, size, format, args...);
        if (n > 0) used += std::min<size_t>(n, size - 1);
    };
    append("GPU_FAILURE sequence=%u phase=%s segment=%s index=%zu site=%s:%u offset=%zu total=%zu",
           sequence, resumed ? "resumed" : "initial", parent ? "parent" : "terminal", index,
           site, line, offset, words.size());
    auto length = [](uint32_t h) -> size_t {
        return h == 0xffff1000 || h >> 30 == 2 ? 1 : h >> 30 == 3 ? 2 + ((h >> 16) & 0x3fff) : 0;
    };
    auto preview = [&](size_t at) {
        const auto h = words[at];
        append(" %zu:%08x", at, h);
        bool control = (h >> 30 == 3 && ((h & 0xffff) == 0x7600 || (h & 0xffff) == 0x7900));
        switch (h) {
        case 0xc0004600: case 0xc0004200: case 0xc0065800: case 0xc0064900:
        case 0xc0027904: case 0xc0017904: case 0xc0053c00: case 0xc0021018:
        case 0xc0023f00: case 0xc0005900: case 0xc004105c: case 0xc0002f00:
        case 0xc0012d00: case 0xc0036300: case 0xc0036400: case 0xc0039f00:
        case 0xc0031500:
            control = true;
        }
        if (control) {
            const auto n = std::min<size_t>({length(h), words.size() - at, 24});
            for (size_t j = 1; j < n; ++j) append(",%08x", words[at + j]);
        }
    };
    // Include the register setup immediately before a rejected dispatch.
    std::array<size_t, 24> prior;
    size_t count = 0;
    for (size_t at = 0; at < offset;) {
        const auto n = length(words[at]);
        if (!n || n > offset - at) break;
        prior[count++ % prior.size()] = at;
        at += n;
    }
    append("%s", " words=");
    for (size_t i = count - std::min(count, prior.size()); i < count; ++i)
        preview(prior[i % prior.size()]);
    for (size_t at = offset, i = 0; at < words.size() && i < 8; ++i) {
        preview(at);
        const auto n = length(words[at]);
        if (!n || n > words.size() - at) break;
        at += n;
    }
    append("%s", " packets=");
    size_t at = offset;
    for (unsigned i = 0; at < words.size() && i < 256; ++i) {
        const auto n = length(words[at]);
        append(" %zu:%08x/%zu", at, words[at], n);
        if (!n || n > words.size() - at) break;
        at += n;
    }
    append(" remaining=%zu", words.size() - at);
    text[used++] = '\n';
    std::fwrite(text.data(), 1, used, stderr);
}

}
