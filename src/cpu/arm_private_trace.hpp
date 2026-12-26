#pragma once

#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::cpu::arm_native {
// One paused-engine owner at a time, even when the guest thread changes.
// Never publish partial traces or perform file I/O from a generated block.
class PrivateTrace {
    static constexpr size_t capacity = 8'000'000;
    std::string path, staging;
    uint64_t target;
    std::unique_ptr<uint64_t[]> words;
    size_t used{};

    bool publish() {
        static_assert(std::endian::native == std::endian::little);
        // A sibling temporary file keeps data private until close. link
        // atomically refuses any existing destination, including a symlink.
        int fd = mkstemp(staging.data());
        if (fd == -1) return false;
        bool ok = fchmod(fd, 0600) == 0;
        const auto* p = reinterpret_cast<const uint8_t*>(words.get());
        size_t remaining = used * sizeof(uint64_t);
        while (ok && remaining) {
            const auto n = write(fd, p, remaining);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            p += n;
            remaining -= n;
        }
        if (close(fd) != 0) ok = false;
        if (ok) ok = link(staging.c_str(), path.c_str()) == 0;
        unlink(staging.c_str());
        return ok;
    }
public:
    PrivateTrace(const char* file, uint64_t frame)
        : path(file), staging(path + ".XXXXXX"), target(frame) {
        boundary(0); // Frame one starts before the first report.
    }

    static std::unique_ptr<PrivateTrace> create(uint64_t frame) noexcept {
        const auto* path = std::getenv("PS5_ARM_PRIVATE_TRACE");
        const auto* enabled = std::getenv("PS5_EXPERIMENT_ARM_NATIVE");
        const auto* timing = std::getenv("PS5_FEX_TIMING");
        if (!path || !*path || !enabled || std::string_view(enabled) != "1" ||
            (timing && std::string_view(timing) == "0")) return {};
        try {
            return std::make_unique<PrivateTrace>(path, frame);
        } catch (...) {
            std::fprintf(stderr, "ARM_PRIVATE_TRACE status=allocation_failed\n");
            return {};
        }
    }

    bool active() const { return bool(words); }
    void record(uint64_t pc) {
        if (used < capacity) words[used++] = pc;
        else used = capacity + 1; // Reject the entire frame, including a missing terminator.
    }

    void boundary(uint64_t frame) {
        if (frame == target - 1) {
            words.reset(new (std::nothrow) uint64_t[capacity]);
            if (!words) std::fprintf(stderr, "ARM_PRIVATE_TRACE status=allocation_failed\n");
        } else if (frame == target && words) {
            const char* status = used > capacity ? "overflow" : !used ? "empty" :
                publish() ? "complete" : "write_failed";
            std::fprintf(stderr, "ARM_PRIVATE_TRACE status=%s\n", status);
            words.reset();
        }
    }
};
}
