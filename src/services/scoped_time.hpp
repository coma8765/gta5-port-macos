#pragma once

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <ctime>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/prx/libc/{src/Time.cpp,include/GuestTime.hpp}.
// time, gmtime, localtime (scoped UTC policy), _Xtime_get_ticks.
inline constexpr std::array<std::string_view, 4> scoped_time_nids{
    "wLlFkwG9UcQ", "1mecP7RgI2A", "efhK-YSUYYQ", "Cj+Fw5q1tUo"
};

inline uint64_t scoped_time(std::string_view nid, cpu::GuestMemory& memory,
                            const cpu::Registers& r, uint64_t errno_address = 0) {
    static_assert(std::endian::native == std::endian::little && sizeof(std::time_t) == 8);
    const auto& [seconds, universal, local, ticks] = scoped_time_nids;
    if (nid == ticks) {
        timespec now{};
        if (::clock_gettime(CLOCK_REALTIME, &now)) return 0;
        return uint64_t(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
    }
    using Word = std::array<uint8_t, 8>;
    if (nid == seconds) {
        const int64_t value = std::time(nullptr);
        if (r.rdi && (r.rdi > UINT64_MAX - 7 ||
                      memory.write(r.rdi, std::bit_cast<Word>(value)) != cpu::CopyResult::ok)) {
            constexpr uint32_t fault = 14; // Guest EFAULT
            if (!errno_address || errno_address > UINT64_MAX - 3 ||
                memory.write(errno_address, std::bit_cast<std::array<uint8_t, 4>>(fault)) != cpu::CopyResult::ok)
                throw std::runtime_error("scoped_errno_write_denied");
            return UINT64_MAX;
        }
        return uint64_t(value);
    }
    if (nid != universal && nid != local) throw std::runtime_error("unsupported_scoped_time");
    if (!r.rdi) return 0;
    Word input{};
    if (r.rdi > UINT64_MAX - 7 || memory.read(r.rdi, input) != cpu::CopyResult::ok)
        throw std::runtime_error("scoped_time_read_denied");
    const auto value = std::bit_cast<std::time_t>(input);
    std::tm calendar{};
    const int saved = errno;
    const auto converted = ::gmtime_r(&value, &calendar);
    errno = saved;
    if (!converted) return 0;

    // scoped_entry and scoped_workers map a 4 KiB TCB page above negative
    // TLS. Reserve its final two 64-byte slots for distinct per-thread results.
    if (!r.fs || r.fs % 4096 || r.fs > UINT64_MAX - 4095)
        throw std::runtime_error("invalid_scoped_time_fs");
    const uint64_t address = r.fs + (nid == universal ? 0xf80 : 0xfc0);
    struct Slot {
        int32_t sec, min, hour, mday, mon, year, wday, yday, isdst, padding;
        int64_t offset;
        uint64_t zone;
        char name[8];
    };
    static_assert(sizeof(Slot) == 64 && offsetof(Slot, offset) == 40 &&
                  offsetof(Slot, zone) == 48 && offsetof(Slot, name) == 56);
    const Slot slot{calendar.tm_sec, calendar.tm_min, calendar.tm_hour, calendar.tm_mday,
                    calendar.tm_mon, calendar.tm_year, calendar.tm_wday, calendar.tm_yday,
                    0, 0, 0, address + 56, "UTC"};
    if (memory.write(address, std::bit_cast<std::array<uint8_t, 64>>(slot)) != cpu::CopyResult::ok)
        throw std::runtime_error("scoped_time_write_denied");
    return address;
}
}
