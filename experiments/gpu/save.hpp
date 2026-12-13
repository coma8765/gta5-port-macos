#pragma once

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <unistd.h>

namespace ps5::gpu {
// Captures can contain private guest memory. Never replace an existing path.
inline void save_capture(const char* path, std::span<const uint8_t> bytes) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("capture_create_failed");
    while (!bytes.empty()) {
        auto count = write(fd, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        bytes = bytes.subspan(count);
    }
    if (close(fd) || !bytes.empty()) {
        unlink(path);
        throw std::runtime_error("capture_write_failed");
    }
}
}
