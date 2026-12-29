#pragma once
#include "services/guest_clock.hpp"

#include "ps5/cpu.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <vector>

namespace ps5::services {
// ps5rs 6122a08e libkernel.txt, Create, Delete, Set, Wait.
inline constexpr std::array<std::string_view, 4> scoped_event_flag_nids{
    "BpFoboUJoZU", "8mql9OcQnd4", "IOnSvHzqu6A", "JTvBflhYazQ"};
inline constexpr std::string_view scoped_clear_event_flag_nid = "7uhBFWRAS60";
inline constexpr std::string_view scoped_cancel_event_flag_nid = "PZku4ZrXJqg";

// AnyPS5 7251c7a8 libkernel/EventFlag/src/EventFlag.cpp.
// The scoped scheduler retries a parked import with its original registers.
// Resolve matching waiters in arrival order before another guest can run.
class ScopedEventFlag {
    using Clock = std::chrono::steady_clock;
    using Deadline = std::optional<Clock::time_point>;
    static constexpr uint32_t base = 0x80020000, denied = base + 1, missing = base + 3,
        exhausted = base + 12, deleted = base + 13, fault = base + 14, invalid = base + 22,
        expired = base + 60, long_name = base + 63, canceled = base + 85;
    struct Flag {
        uint64_t bits;
        uint32_t attr;
        std::array<uint8_t, 32> name;
    };
    struct Wait {
        uint64_t fs, handle, mask, output, timeout;
        uint32_t mode;
        Deadline until{};
        std::optional<uint32_t> status{};
        uint64_t result{};
        bool elapsed(Clock::time_point now) const { return until && now >= *until; }
    };
    std::map<uint64_t, Flag> flags;
    std::vector<Wait> waits;
    uint64_t next = 0x4556460000000001ull;

    static bool read(cpu::GuestMemory& m, uint64_t address, auto& value) {
        std::array<uint8_t, sizeof(value)> bytes;
        if (!address || address > UINT64_MAX - (sizeof(value) - 1) ||
            m.read(address, bytes) != cpu::CopyResult::ok) return false;
        value = std::bit_cast<std::remove_reference_t<decltype(value)>>(bytes);
        return true;
    }
    static bool store(cpu::GuestMemory& m, uint64_t address, auto value) {
        return address && address <= UINT64_MAX - (sizeof(value) - 1) &&
            m.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value)) == cpu::CopyResult::ok;
    }
    static uint32_t report(cpu::GuestMemory& m, uint64_t output, uint64_t bits, uint32_t status) {
        return output && !store(m, output, bits) ? fault : status;
    }
    static bool matches(uint64_t bits, const Wait& w) {
        return (w.mode & 1) ? (bits & w.mask) == w.mask : (bits & w.mask) != 0;
    }
    static void consume(uint64_t& bits, const Wait& w) {
        if (w.mode & 0x10) bits = 0;
        if (w.mode & 0x20) bits &= ~w.mask;
    }
    uint32_t create(cpu::GuestMemory& m, const cpu::Registers& r) {
        Flag flag{r.rcx, uint32_t(r.rdx), {}};
        if (!r.rdi || !r.rsi || (flag.attr & ~0x133u) || (flag.attr & 3) == 3 ||
            (flag.attr & 0x30) == 0x30) return invalid;
        for (size_t i = 0; i < flag.name.size(); ++i) {
            if (r.rsi > UINT64_MAX - i || !read(m, r.rsi + i, flag.name[i])) return fault;
            if (!flag.name[i]) break;
        }
        if (flag.name.back()) return long_name;
        if (flag.attr & 0x100)
            for (const auto& [id, other] : flags)
                if ((other.attr & 0x100) && other.name == flag.name) return denied;
        if (flags.size() >= 4096 || next == UINT64_MAX) return exhausted;
        flags.emplace(next, flag);
        if (!store(m, r.rdi, next)) {
            flags.erase(next);
            return fault;
        }
        ++next;
        return 0;
    }
    std::optional<uint32_t> resume(cpu::GuestMemory& m, const Wait& request, std::vector<Wait>::iterator it) {
        if (it->handle != request.handle || it->mask != request.mask || it->mode != request.mode ||
            it->output != request.output || it->timeout != request.timeout)
            throw std::runtime_error("changed_event_flag_wait");
        const auto now = GuestClock::steady_now();
        if (!it->status) {
            if (!it->elapsed(now)) return std::nullopt;
            it->status = expired;
            it->result = flags.at(it->handle).bits;
        }
        const auto w = *it;
        waits.erase(it);
        uint32_t left = 0;
        if (w.until && now < *w.until)
            left = uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(*w.until - now).count());
        const bool stored = !w.timeout || store(m, w.timeout, left);
        const auto status = report(m, w.output, w.result, *w.status);
        return stored ? status : fault;
    }

public:
    template<class A> void checkpoint(A& ar) { ar(flags, waits, next); }

    uint32_t poll(cpu::GuestMemory& m, const cpu::Registers& r) {
        auto it = flags.find(r.rdi);
        if (it == flags.end()) return missing;
        auto& flag = it->second;
        Wait request{r.fs, r.rdi, r.rsi, r.rcx, 0, uint32_t(r.rdx)};
        const auto mode = request.mode;
        if (!request.mask || !(mode & 3) || (mode & 3) == 3 || (mode & 0x30) == 0x30) return invalid;
        if (!(flag.attr & 0x20) && std::ranges::any_of(waits, [&](auto& w) {
                return w.handle == r.rdi && !w.status && !w.elapsed(GuestClock::steady_now());
            })) return report(m, r.rcx, 0, denied);
        if (!matches(flag.bits, request)) return report(m, r.rcx, flag.bits, base + 16);
        if (report(m, r.rcx, flag.bits, 0)) return fault;
        consume(flag.bits, request);
        return 0;
    }
    bool ready(uint64_t fs) const {
        auto it = std::ranges::find(waits, fs, &Wait::fs);
        return it != waits.end() && (it->status || it->elapsed(GuestClock::steady_now()));
    }
    Deadline deadline(uint64_t fs) const {
        auto it = std::ranges::find(waits, fs, &Wait::fs);
        return it == waits.end() ? Deadline{} : it->until;
    }
    uint32_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r, uint64_t fs) {
        auto result = try_dispatch(nid, m, r, fs);
        if (!result) throw std::runtime_error("event_flag_wait");
        return *result;
    }

    // A parked import has no guest return value yet. A retry before its
    // wakeup reuses the same queue position and absolute deadline.
    std::optional<uint32_t> try_dispatch(std::string_view nid, cpu::GuestMemory& m,
                                         const cpu::Registers& r, uint64_t fs) {
        const auto& ids = scoped_event_flag_nids;
        if (nid == ids[0]) return create(m, r);
        Wait request{fs, r.rdi, r.rsi, r.rcx, r.r8, uint32_t(r.rdx)};
        if (nid == ids[3]) {
            auto w = std::ranges::find(waits, fs, &Wait::fs);
            if (w != waits.end()) return resume(m, request, w);
        } else if (nid != ids[1] && nid != ids[2] && nid != scoped_clear_event_flag_nid &&
                   nid != scoped_cancel_event_flag_nid) throw std::runtime_error("unknown_event_flag");
        auto it = flags.find(r.rdi);
        if (it == flags.end()) return missing;
        auto& flag = it->second;
        if (nid == scoped_clear_event_flag_nid) {
            flag.bits &= r.rsi;
            return 0;
        }
        const auto now = GuestClock::steady_now();
        const auto before = flag.bits;
        if (nid == ids[2]) flag.bits |= r.rsi;
        if (nid == scoped_cancel_event_flag_nid) {
            // Publish the count before changing the pattern or releasing waiters.
            if (r.rdx) {
                const auto count = std::ranges::count_if(waits, [&](const Wait& w) {
                    return w.handle == r.rdi && !w.status && !w.elapsed(now);
                });
                if (!store(m, r.rdx, uint32_t(count))) return fault;
            }
            flag.bits = r.rsi;
        }
        bool busy = false;
        for (auto& w : waits) {
            if (w.handle != r.rdi || w.status) continue;
            if (w.elapsed(now)) {
                w.status = expired;
                w.result = before;
            } else if (nid == ids[1]) {
                w.status = deleted;
            } else if (nid == scoped_cancel_event_flag_nid) {
                w.status = canceled;
            } else if (nid == ids[2] && matches(flag.bits, w)) {
                w.result = flag.bits;
                w.status = 0;
                consume(flag.bits, w);
            } else busy = true;
        }
        if (nid == ids[1]) flags.erase(it);
        if (nid != ids[3]) return 0;
        const auto mode = request.mode;
        if (!request.mask || !(mode & 3) || (mode & 3) == 3 || (mode & 0x30) == 0x30) return invalid;
        if (busy && !(flag.attr & 0x20)) return report(m, request.output, 0, denied);
        if (matches(flag.bits, request)) {
            if (report(m, request.output, flag.bits, 0)) return fault;
            consume(flag.bits, request);
            return 0;
        }
        // Validate both output locations before enqueuing a consumer.
        if (request.timeout) {
            uint32_t us{};
            if (!read(m, request.timeout, us)) return fault;
            if (!us) return report(m, request.output, flag.bits, expired);
            if (!store(m, request.timeout, us)) return fault;
            request.until = now + std::chrono::microseconds(us);
        }
        uint64_t previous{};
        if (request.output && (!read(m, request.output, previous) || !store(m, request.output, previous)))
            return fault;
        if (waits.size() >= 65) return exhausted;
        waits.push_back(request);
        return std::nullopt;
    }
};
}
