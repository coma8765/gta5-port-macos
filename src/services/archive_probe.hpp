#pragma once

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace ps5::services {
// Optional readback at the guest copy boundary. Excludes launcher reads,
// EOF padding and failed writes. Emit metadata only for the first match.
inline void archive_probe(cpu::GuestMemory& memory, std::string_view path, uint64_t offset,
                          uint64_t destination, std::span<const uint8_t> bytes) {
    static const bool enabled = [] {
        auto* flag = std::getenv("PS5_VERIFY_ARCHIVE_READ");
        return flag && std::string_view(flag) == "1";
    }();
    if (!enabled || bytes.empty()) return;
    static thread_local bool reported = false;
    if (reported) return;
    static const std::string suffix = [] {
        const auto* filter = std::getenv("PS5_VERIFY_ARCHIVE_SUFFIX");
        return std::string(filter ? filter : "");
    }();
    if (!path.ends_with(suffix)) return;
    std::array<uint8_t, 4096> scratch;
    for (size_t i = 0; i < bytes.size();) {
        auto part = std::span(scratch).first(std::min(scratch.size(), bytes.size() - i));
        if (memory.read(destination + i, part) != cpu::CopyResult::ok ||
            !std::ranges::equal(part, bytes.subspan(i, part.size()))) {
            std::fprintf(stderr, "ARCHIVE_READ_UNVERIFIED offset=%llu bytes=%zu\n",
                         static_cast<unsigned long long>(offset), bytes.size());
            return;
        }
        i += part.size();
    }
    reported = true;
    std::fprintf(stderr, "ARCHIVE_READ_VERIFIED offset=%llu bytes=%zu destination=%llu\n",
                 static_cast<unsigned long long>(offset), bytes.size(),
                 static_cast<unsigned long long>(destination));
}
}
