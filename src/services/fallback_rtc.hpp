#pragma once
#include "services/guest_clock.hpp"
#include "ps5/cpu.hpp"
#include <bit>
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <string_view>

namespace ps5::services {
// ps5rs 6122a08e libSceRtc.txt. AnyPS5 7251c7a8 libSceRtc/Export.cpp
// lines 32-41, 100-112, 502-552. Ticks are UTC microseconds since 0001.
// Only GetCurrentClockLocalTime applies the host timezone.
inline constexpr std::array<std::string_view, 3> fallback_rtc_nids{
    "ZPD1YOKI+Kw", "18B2NS1y9UU", "ueega6v3GUw"
};

inline uint32_t fallback_rtc(std::string_view nid, cpu::GuestMemory& memory, const cpu::Registers& r,
                             std::chrono::system_clock::time_point now = GuestClock::realtime_now()) {
    using namespace std::chrono;
    constexpr uint32_t bad_pointer = 0x80b50002, bad_value = 0x80b50003;
    constexpr int64_t epoch = 719162ll * 86400000000;
    constexpr int64_t end = 3652059ll * 86400000000;
    if (!r.rdi) return bad_pointer;
    auto store = [&](auto value) -> uint32_t {
        auto bytes = std::bit_cast<std::array<uint8_t, sizeof(value)>>(value);
        if (r.rdi > UINT64_MAX - (bytes.size() - 1) || memory.write(r.rdi, bytes) != cpu::CopyResult::ok)
            return bad_pointer;
        return 0;
    };
    auto us = floor<microseconds>(now);
    if (nid == fallback_rtc_nids[2]) {
        std::array<uint8_t, 8> bytes{};
        if (!r.rsi || r.rsi > UINT64_MAX - 7 || memory.read(r.rsi, bytes) != cpu::CopyResult::ok)
            return bad_pointer;
        auto tick = std::bit_cast<uint64_t>(bytes);
        if (tick >= end) return bad_value;
        us = sys_time<microseconds>{microseconds{int64_t(tick) - epoch}};
    } else if (nid == fallback_rtc_nids[1]) {
        auto elapsed = us.time_since_epoch().count();
        if (elapsed < -epoch || elapsed >= end - epoch) return bad_value;
        return store(uint64_t(elapsed + epoch));
    } else if (nid == fallback_rtc_nids[0]) {
        const std::time_t sec = floor<seconds>(us).time_since_epoch().count();
        // macOS can recheck timezone files on every localtime_r. Cache only
        // this UTC second so DST boundaries and backwards jumps refresh it.
        struct ZoneOffset { std::time_t at; seconds offset; bool valid; };
        static thread_local ZoneOffset zone{};
        if (!zone.valid || zone.at != sec) {
            std::tm local{};
            if (!localtime_r(&sec, &local)) return bad_value;
            zone = {sec, seconds{local.tm_gmtoff}, true};
        }
        us += zone.offset;
    } else throw std::runtime_error("unsupported_fallback_rtc");
    const auto date = floor<days>(us);
    if (date.time_since_epoch().count() < -719162 || date.time_since_epoch().count() >= 3652059 - 719162)
        return bad_value;
    const year_month_day civil{date};
    const hh_mm_ss clock{us - date};
    struct Date { uint16_t year, month, day, hour, minute, second; uint32_t micros; };
    static_assert(sizeof(Date) == 16);
    return store(Date{uint16_t(int(civil.year())), uint16_t(unsigned(civil.month())), uint16_t(unsigned(civil.day())),
                      uint16_t(clock.hours().count()), uint16_t(clock.minutes().count()),
                      uint16_t(clock.seconds().count()), uint32_t(clock.subseconds().count())});
}
}
