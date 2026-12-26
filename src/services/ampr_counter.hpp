#pragma once
#include <array>
#include <cstdint>
#include <stdexcept>

namespace ps5::services {
// AnyPS5 7251c7a8 libkernel/Apr/src/Apr.cpp. Both queues use the same
// counter bank. Evaluate in packet order on a private snapshot.
using AmprCounters = std::array<uint32_t, 256>;
inline bool ampr_counter(AmprCounters& next, const std::array<uint64_t, 5>& p, const char* blocked) {
    const auto code = uint32_t(p[0]);
    if (code == 5 ? (p[1] || p[0] >> 32 != 40) : (code != 3 || p[0] >> 32 != 24)) return false;
    const bool wait = code == 5;
    const auto fields = wait ? p[4] : p[1];
    const auto i = uint32_t(fields);
    const auto access = uint8_t(fields >> (wait ? 40 : 32)), op = uint8_t(fields >> (wait ? 32 : 40));
    if (i > 255 || fields >> 48 || access >= 8 || (wait ? op > 6 : (i >= 128 || op > 4))) return false;
    constexpr unsigned widths[]{64, 32, 16, 16, 8, 8, 8, 8}, shifts[]{0, 0, 0, 16, 0, 8, 16, 24};
    const auto shift = shifts[access], high = 64 - widths[access];
    const uint64_t mask = UINT64_MAX >> high;
    const auto pair = next[i] | (uint64_t(next[(i + 1) % 256]) << 32);
    const auto val = (pair >> shift) & mask;
    if (wait) {
        const auto a = (val & p[3]) << high, b = (p[2] & p[3]) << high;
        const bool ok[]{a == b, a > b, a < b, a != b, (a - b) < (1ull << 63), int64_t(a) > int64_t(b),
                        int64_t(a) < int64_t(b)};
        if (!ok[op]) throw std::runtime_error(blocked);
    } else {
        const uint64_t v = p[2], result[]{v, val | v, val & ~v, val ^ v, val + v};
        const auto updated = (pair & ~(mask << shift)) | ((result[op] & mask) << shift);
        next[i] = uint32_t(updated);
        if (!access) next[i + 1] = uint32_t(updated >> 32);
    }
    return true;
}
} // namespace ps5::services
