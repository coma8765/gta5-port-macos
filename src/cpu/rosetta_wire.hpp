#pragma once
#include <array>
#include <cstdint>
#include <cerrno>
#include <unistd.h>

namespace ps5::cpu::rosetta {
constexpr uint32_t capacity = 4096, version = 0x52535401;
struct Header {
    uint32_t magic, sequence, count, update;
    bool operator==(const Header&) const = default;
};
static_assert(sizeof(Header) == 16);
using Bytes = std::array<uint8_t, capacity>;

// Header followed by count input bytes and, for updates, count old bytes.
// Reply echoes the header and returns count complements plus change bits
// (one byte per element for updates). No code, addresses or register files.
template<bool sending>
bool transfer(int fd, void* data, size_t size) {
    auto* p = static_cast<uint8_t*>(data);
    while (size) {
        auto n = sending ? write(fd, p, size) : read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= n;
        p += n;
    }
    return true;
}
}
