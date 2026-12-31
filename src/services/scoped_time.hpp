#pragma once
#include "services/guest_clock.hpp"

#include "ps5/cpu.hpp"

#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <span>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// AnyPS5 7251c7a8 core/libs/prx/libc/{src/Time.cpp,include/GuestTime.hpp}.
// time, gmtime, localtime (scoped UTC policy), _Xtime_get_ticks, mktime.
inline constexpr std::array<std::string_view, 5> scoped_time_nids{
    "wLlFkwG9UcQ", "1mecP7RgI2A", "efhK-YSUYYQ", "Cj+Fw5q1tUo", "n7AepwR0s34"
};

namespace scoped_calendar {
struct GuestTm {
    int32_t sec, min, hour, mday, mon, year, wday, yday, isdst, padding;
    int64_t offset;
    uint64_t zone;
};
static_assert(sizeof(GuestTm) == 56 && offsetof(GuestTm, offset) == 40 && offsetof(GuestTm, zone) == 48);
using Bytes = std::array<uint8_t, sizeof(GuestTm)>;
inline constexpr std::array<uint8_t, 4> utc{'U','T','C',0};

// Reduce to a Gregorian 400-year window before constructing chrono::year.
// All input fields are signed 32-bit, so even their combined carries fit int64.
inline int64_t normalize(const GuestTm& t) {
    using namespace std::chrono;
    const int64_t month_index = int64_t(t.year) * 12 + t.mon;
    const auto month_in_cycle = unsigned((month_index % 4800 + 4800) % 4800);
    const auto cycles = (month_index - month_in_cycle) / 4800;
    const auto first = sys_days{year{1900 + int(month_in_cycle / 12)} / (month_in_cycle % 12 + 1) / 1};
    const auto days_since_epoch = cycles * 146097 + first.time_since_epoch().count() + t.mday - 1;
    return days_since_epoch * 86400 + int64_t(t.hour) * 3600 + int64_t(t.min) * 60 + t.sec;
}
}

inline uint64_t scoped_time(std::string_view nid, cpu::GuestMemory& memory,
                            const cpu::Registers& r, uint64_t errno_address = 0) {
    static_assert(std::endian::native == std::endian::little && sizeof(std::time_t) == 8);
    const auto& [seconds, universal, local, ticks, make] = scoped_time_nids;
    if (nid == ticks) {
        timespec now{};
        if (GuestClock::read(CLOCK_REALTIME, &now)) return 0;
        return uint64_t(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
    }
    auto fault = [&]() -> uint64_t {
        constexpr uint32_t bad_address = 14; // Guest EFAULT
        if (!errno_address || errno_address > UINT64_MAX - 3 ||
            memory.write(errno_address, std::bit_cast<std::array<uint8_t, 4>>(bad_address)) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_errno_write_denied");
        return UINT64_MAX;
    };
    using Word = std::array<uint8_t, 8>;
    if (nid == seconds) {
        const int64_t value = GuestClock::seconds_now();
        if (r.rdi && (r.rdi > UINT64_MAX - 7 ||
                      memory.write(r.rdi, std::bit_cast<Word>(value)) != cpu::CopyResult::ok))
            return fault();
        return uint64_t(value);
    }

    using namespace scoped_calendar;
    // Callers can supply just the nine standard tm fields. Only our own
    // per-thread return slots have guaranteed space for the zone extensions.
    constexpr auto fields = offsetof(GuestTm, padding);
    static_assert(fields == 9 * sizeof(int32_t));
    int64_t stamp{};
    if (nid == make) {
        Bytes input{};
        if (!r.rdi || r.rdi > UINT64_MAX - (fields - 1) ||
            memory.read(r.rdi, std::span(input).first<fields>()) != cpu::CopyResult::ok)
            return fault();
        // UTC has no DST. Ignore the caller's zone pointer and derived fields.
        stamp = normalize(std::bit_cast<GuestTm>(input));
    } else {
        if (nid != universal && nid != local) throw std::runtime_error("unsupported_scoped_time");
        if (!r.rdi) return 0;
        Word input{};
        if (r.rdi > UINT64_MAX - 7 || memory.read(r.rdi, input) != cpu::CopyResult::ok)
            throw std::runtime_error("scoped_time_read_denied");
        stamp = std::bit_cast<int64_t>(input);
    }

    // Keep gmtime_r in 1970..2369, including for negative input seconds.
    constexpr int64_t cycle = 146097LL * 86400;
    const std::time_t value = (stamp % cycle + cycle) % cycle;
    const int64_t cycles = stamp / cycle - (stamp % cycle < 0);
    std::tm calendar{};
    const int saved = errno;
    const auto converted = ::gmtime_r(&value, &calendar);
    errno = saved;
    const auto year = calendar.tm_year + cycles * 400;
    if (!converted || year < INT32_MIN || year > INT32_MAX) return nid == make ? UINT64_MAX : 0;

    // scoped_entry and scoped_workers map a 4 KiB TCB page above negative
    // TLS. Reserve its final two 64-byte slots for distinct per-thread results.
    if (!r.fs || r.fs % 4096 || r.fs > UINT64_MAX - 4095)
        throw std::runtime_error("invalid_scoped_time_fs");
    const uint64_t address = r.fs + (nid == universal ? 0xf80 : 0xfc0);
    const uint64_t zone = address + sizeof(GuestTm);
    const GuestTm result{calendar.tm_sec, calendar.tm_min, calendar.tm_hour, calendar.tm_mday,
                         calendar.tm_mon, int32_t(year), calendar.tm_wday, calendar.tm_yday,
                         0, 0, 0, zone};
    if (nid == make) {
        // Preserve any extension already present, including when converting
        // a localtime result in place. Do not touch the thread's zone name.
        if (r.rdi <= zone + 3 && zone <= r.rdi + fields - 1) return fault();
        const auto bytes = std::bit_cast<Bytes>(result);
        if (memory.write(r.rdi, std::span(bytes).first<fields>()) != cpu::CopyResult::ok) return fault();
        return uint64_t(stamp);
    }
    struct Slot { GuestTm result; std::array<uint8_t, 4> name, reserved; };
    static_assert(sizeof(Slot) == 64);
    const Slot slot{result, utc, {}};
    if (memory.write(address, std::bit_cast<std::array<uint8_t, 64>>(slot)) != cpu::CopyResult::ok)
        throw std::runtime_error("scoped_time_write_denied");
    return address;
}
}
