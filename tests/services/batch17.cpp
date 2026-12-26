#include "services/fallback_rtc.hpp"
#include "services/scoped_network.hpp"
#include "services/scoped_offline.hpp"
#include "services/scoped_pad.hpp"
#include "services/scoped_posix.hpp"

#include <cstdio>
#include <cstring>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("batch17 failure at " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 1024> bytes{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t a, std::span<uint8_t> out) override {
        if (a > bytes.size() || out.size() > bytes.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + a, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t a, std::span<const uint8_t> in) override {
        if (a == denied) return cpu::CopyResult::protected_access;
        if (a > bytes.size() || in.size() > bytes.size() - a) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + a, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    template<class T = uint64_t> T get(size_t a) const {
        T result;
        std::memcpy(&result, bytes.data() + a, sizeof(T));
        return result;
    }
};

#ifdef BATCH17_TIMING
void benchmark(int index, auto call) {
    constexpr unsigned n = 200000;
    timespec start{}, end{};
    uint64_t total{};
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start));
    for (unsigned i = 0; i < n; ++i) {
        asm volatile("" ::: "memory");
        total += call();
    }
    check(!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &end));
    std::printf("%d %.2f %llu\n", index,
                ((end.tv_sec - start.tv_sec) * 1e9 + end.tv_nsec - start.tv_nsec) / n,
                static_cast<unsigned long long>(total));
}
#endif
}

int main() {
    Memory m;
    ScopedWeb web;
    ScopedNetwork network;
    auto poll = [&](uint64_t count, uint64_t timeout) {
        return network.dispatch("T8fER+tIGgk", m,
            {.rdi=count, .rsi=64, .rdx=192, .rcx=320, .r8=timeout}, 8, web);
    };
    auto error = [&](uint64_t count, uint64_t timeout, uint32_t code) {
        check(poll(count, timeout) == UINT32_MAX && m.get<uint32_t>(8) == code);
    };
    error(0, 0, 78);
    error(0, UINT64_MAX, 14);
    error(UINT32_MAX, 16, 22);
    error(1025, 16, 78);
    m.bytes[16] = 1;
    error(0, 16, 78);
    m.bytes[26] = 16;
    error(0, 16, 22);
    m.bytes[16] = m.bytes[26] = 0;
    check(!poll(0, 16));
    m.bytes[64] = m.bytes[192] = m.bytes[320] = 255;
    check(poll(3, 0) == 2 && !m.get(64) && m.get(192) == 6 && !m.get(320));
    m.bytes[72] = 1;
    error(65, 16, 9);
    check(m.bytes[72] == 1 && m.bytes[192] == 6);
    m.bytes[72] = 0;
    m.denied = 192;
    error(3, 16, 14);
    m.denied = 0;
    check(poll(1024, 16) == 2);

    ScopedOffline offline;
    auto unmount = [&](uint64_t point) { return offline.unmount(m, {.rsi=point}); };
    for (auto mode : {0u, 1u, 2u, 0x10000u, 0x10001u})
        check(offline.unmount(m, {.rdi=mode, .rsi=512}) == 0x809f0004);
    try {
        offline.unmount(m, {.rdi=3, .rsi=512});
        check(false);
    } catch (const std::runtime_error& e) {
        check(std::string_view(e.what()) == "unsupported_save_unmount");
    }
    check(!offline.extra_save.initialize());
    check(unmount(0) == 0x809f0000 && unmount(UINT64_MAX) == 0x809f0000);
    std::memset(m.bytes.data() + 512, 'a', 16);
    check(unmount(512) == 0x809f0000);
    m.bytes[527] = 0;
    check(unmount(512) == 0x809f0004);

    ScopedPad pad;
    auto controller = [&](std::string_view nid, uint64_t p = 0) {
        return pad.dispatch(nid, m, {.rdi=1, .rsi=p});
    };
    check(!pad.dispatch(pad_init_nid, m, {}));
    auto open = [&] { return pad.dispatch(pad_open_nid, m, {.rdi=ScopedUser::initial_user}); };
    check(open() == 1);
    check(!controller(pad_controller_information_nid, 544) && m.bytes[556] == 1);
    m.bytes[600] = 3;
    m.bytes[608] = 6;
    m.bytes[664] = 7;
    check(controller("2JgFB2n9oUM", 600) == 0x80920001);
    m.bytes[664] = 2;
    check(!controller("2JgFB2n9oUM", 600));
    check(!controller(pad_set_vibration_nid, 608) && !controller(pad_set_light_bar_nid, 608));
    check(!controller(pad_reset_light_bar_nid));
    check(!controller("6ncge5+l5Qs") && open() == 1);

    using namespace std::chrono;
    const auto stamp = system_clock::time_point{} - microseconds{1};
    check(!fallback_rtc("18B2NS1y9UU", m, {.rdi=768}, stamp));
    check(m.get(768) == 62135596799999999ull);
    check(!fallback_rtc("ZPD1YOKI+Kw", m, {.rdi=768}, stamp));
    check(m.get<uint32_t>(780) == 999999);
    // Compare both sides of a DST transition, repeat within a second,
    // then jump backwards. Works with a fixed-offset host zone as well.
    for (std::time_t sec : {1710053999, 1710054000, 1710054000, 1710053999}) {
        std::tm local{};
        check(localtime_r(&sec, &local));
        const auto now = system_clock::from_time_t(sec) + microseconds{123};
        check(!fallback_rtc("ZPD1YOKI+Kw", m, {.rdi=768}, now));
        check(m.get<uint16_t>(774) == local.tm_hour && m.get<uint16_t>(776) == local.tm_min &&
              m.get<uint16_t>(778) == local.tm_sec && m.get<uint32_t>(780) == 123);
    }
    for (auto nid : {"18B2NS1y9UU", "ZPD1YOKI+Kw"})
        check(fallback_rtc(nid, m, {.rdi=1020}, stamp) == 0x80b50002);

    ScopedPosix posix;
    auto mutex = [&](std::string_view nid) { return posix.dispatch(nid, m, {.rdi=800}, 824); };
    using namespace scoped_posix;
    check(mutex(thread_self) == 824 && !mutex(mutex_init));
    check(!mutex(mutex_lock) && !mutex(mutex_unlock));
#ifdef BATCH17_TIMING
    benchmark(212, [&] { return poll(3, 16); });
    benchmark(238, [&] { return controller(pad_controller_information_nid, 544); });
    benchmark(241, [&] { return controller("2JgFB2n9oUM", 600); });
    benchmark(36, [&] { return fallback_rtc("18B2NS1y9UU", m, {.rdi=768}); });
    benchmark(210, [&] { return fallback_rtc("ZPD1YOKI+Kw", m, {.rdi=768}); });
    benchmark(651, [&] { return mutex(thread_self); });
    benchmark(646, [&] { auto lock = mutex(mutex_lock); return lock + mutex(mutex_unlock); });
#endif
    check(!mutex(mutex_destroy));
}
