#pragma once
#include "services/guest_clock.hpp"

#include "ps5/cpu.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <list>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace ps5::services {
// ps5rs libkernel.txt. Create/Delete, AddAmpr, AddUserEdge, TriggerUser,
// GetEventId/Data and Wait.
inline constexpr std::array<std::string_view, 8> scoped_equeue_nids{
    "D0OdFMjp46I", "jpFjmgAC5AE", "bBfz7kMF2Ho", "WDszmSbWuDk",
    "F6e0kwo4cnk", "mJ7aghmgvfc", "kwGyyjohI50", "fzyMKs9kim0"
};

inline constexpr std::string_view scoped_agc_add_eq_event_nid = "w2rJhmD+dsE";
inline constexpr std::string_view scoped_event_filter_nid = "23CPPI1tyBY";
inline constexpr std::string_view scoped_delete_user_event_nid = "LJDwdSNTnDg";

// AnyPS5 7251c7a8 libSceAgcDriver/State/src/Status.cpp and Eq/src/{Query,Event}.cpp.
inline constexpr std::array<std::string_view, 8> scoped_driver_nids{
    "+TN0oRTBxJQ", "Ddwk4gLT5j0", "5CdQTZIQPxM", "DL2RXaXOy88",
    "Zw7uUVPulbw", "SAfhzJPcjuk", "FOwvmNlFLjM", "Xq5WmbwPTnQ"};

// AnyPS5 7251c7a8 libkernel/Equeue/Equeue.cpp:314,528,732-848,869,943.
// Serialized session. No host descriptors, wall-clock waits or implicit completions.
class ScopedEqueue {
    friend struct Batch4;
    static constexpr uint32_t error = 0x80020000, bad = error + 9, fault = error + 14, invalid = error + 22;
    static constexpr int16_t user = -11, graphics = -14, ampr = -25;
    struct Event {
        uint64_t id;
        int16_t filter;
        uint16_t flags;
        uint32_t fflags;
        uint64_t data, udata;
    };
    static_assert(sizeof(Event) == 32 && std::endian::native == std::endian::little);
    struct Registration {
        uint64_t id;
        int16_t filter;
        uint64_t udata;
        std::vector<uint64_t> pending;
        // Zero is valid interrupt data on graphics queue 0.
        std::optional<uint64_t> graphics_data{};
    };
    using Queue = std::list<Registration>;
    std::map<uint64_t, Queue> queues;
    uint32_t next = 1;
    using Clock = std::chrono::steady_clock;
    struct TimedWait { uint64_t handle; Clock::time_point until; };
    std::map<uint64_t, TimedWait> timed; // One suspended call per guest FS.

    static bool store(cpu::GuestMemory& m, uint64_t address, auto value) {
        return address && address <= UINT64_MAX - (sizeof(value) - 1) &&
               m.write(address, std::bit_cast<std::array<uint8_t, sizeof(value)>>(value)) == cpu::CopyResult::ok;
    }

    static auto find(Queue& q, uint64_t id, int16_t filter) {
        return std::find_if(q.begin(), q.end(), [&](const auto& e) { return e.id == id && e.filter == filter; });
    }

public:
    // A pending wait yields to the scheduler without completing the import.
    std::optional<uint32_t> try_wait(cpu::GuestMemory& m, const cpu::Registers& r) {
        // Copy the timeout only once. Another waiter can consume the event
        // between notification and retry, so keep the original deadline.
        auto previous = timed.extract(r.fs);
        if (previous && !r.r8) previous = {}; // A fresh untimed call has no deadline.
        if (previous && previous.mapped().handle != r.rdi)
            throw std::runtime_error("changed_equeue_wait");
        auto fail = [&](uint32_t status) {
            if (r.rcx) store(m, r.rcx, uint32_t{0});
            return status;
        };
        if (int32_t(r.rdx) < 1) return fail(invalid);
        auto it = queues.find(r.rdi);
        if (it == queues.end()) return fail(bad);
        if (!r.rsi) return fail(fault);
        if (!r.rcx) return invalid;
        std::array<uint8_t, 4> timeout{};
        if (!previous && r.r8 && (r.r8 > UINT64_MAX - 3 || m.read(r.r8, timeout) != cpu::CopyResult::ok))
            return fail(fault);
        const auto cap = std::min<uint32_t>(uint32_t(r.rdx), 1024);
        auto& queue = it->second;
        std::vector<Event> events;
        if (!queue.empty()) events.reserve(cap);
        Queue requeued;
        // Like CollectTriggered, dequeue before guest copyout and move serviced
        // registrations behind those that still await their first turn.
        for (auto pos = queue.begin(); pos != queue.end() && events.size() < cap;) {
            auto entry = pos++;
            if (entry->graphics_data) {
                events.push_back({entry->id, graphics, 0x21, 0, *entry->graphics_data, entry->udata});
                entry->graphics_data.reset();
                requeued.splice(requeued.end(), queue, entry);
                continue;
            }
            if (entry->pending.empty()) continue;
            const auto n = std::min(entry->pending.size(), cap - events.size());
            for (size_t i = 0; i < n; ++i)
                events.push_back({entry->id, entry->filter, uint16_t(entry->filter == -13 ? 1 : 0x21),
                                  entry->filter == -13 ? uint32_t(entry->pending[i] >> 12) & 15u : 0u,
                                  entry->pending[i], entry->udata});
            entry->pending.erase(entry->pending.begin(), entry->pending.begin() + n);
            requeued.splice(requeued.end(), queue, entry);
        }
        queue.splice(queue.end(), requeued);
        if (events.empty()) {
            if (!r.r8) return std::nullopt;
            const auto now = GuestClock::steady_now();
            const auto until = previous ? previous.mapped().until :
                now + std::chrono::microseconds(std::bit_cast<uint32_t>(timeout));
            if (until > now) {
                if (timed.size() >= 65) return fail(error + 35);
                timed.emplace(r.fs, TimedWait{r.rdi, until});
                return std::nullopt;
            }
            return store(m, r.rcx, uint32_t{0}) ? error + 60 : fault;
        }
        const size_t bytes = events.size() * sizeof(Event);
        if (r.rsi > UINT64_MAX - (bytes - 1) ||
            m.write(r.rsi, {reinterpret_cast<const uint8_t*>(events.data()), bytes}) != cpu::CopyResult::ok)
            return fail(fault);
        return store(m, r.rcx, uint32_t(events.size())) ? 0 : fault;
    }

    template<class A> void checkpoint(A& ar) { ar(queues, next, timed); }

    bool has_timed_waits() const { return !timed.empty(); }
    Clock::time_point deadline(uint64_t fs) const { return timed.at(fs).until; }
    bool timed_ready(uint64_t fs) const {
        auto it = timed.find(fs);
        return it != timed.end() && can_resume(it->second.handle);
    }

    // A destroyed queue must wake the waiter so it can report EBADF.
    bool can_resume(uint64_t handle) const {
        const auto it = queues.find(handle);
        return it == queues.end() || std::ranges::any_of(it->second, [](const auto& entry) {
            return entry.graphics_data.has_value() || !entry.pending.empty();
        });
    }

    // AnyPS5 7251c7a8 libSceAgcDriver/Eq/src/Event.cpp, AgcDriverDeliverEopInterrupt.
    // Caller supplies the guest queue index and validated untyped context
    // after label publication. EV_CLEAR keeps only the most recent interrupt.
    void trigger_graphics(uint32_t queue, uint32_t context) noexcept {
        const uint64_t data = uint8_t(queue) | (uint64_t(context) << 16);
        for (auto& [handle, registrations] : queues) {
            auto entry = find(registrations, queue, graphics);
            if (entry != registrations.end()) entry->graphics_data = data;
        }
    }

    uint32_t trigger_ampr(uint64_t handle, uint64_t ident, uint64_t data) {
        auto it = queues.find(handle);
        if (it == queues.end()) return bad;
        auto& queue = it->second;
        auto entry = find(queue, ident, ampr);
        if (entry == queue.end()) return error + 2;
        // One active event and up to 64 additional completions.
        auto& pending = entry->pending;
        if (pending.size() == 65) pending.erase(pending.begin() + 1);
        pending.push_back(data);
        return 0;
    }

    uint64_t dispatch(std::string_view nid, cpu::GuestMemory& m, const cpu::Registers& r) {
        const auto& [create, destroy, add_ampr, add_user, trigger, get_id, get_data, wait_id] = scoped_equeue_nids;
        if (nid == create) {
            if (!r.rdi || !r.rsi) return invalid;
            for (unsigned i = 0; i < 32; ++i) {
                uint8_t c{};
                if (r.rsi > UINT64_MAX - i || m.read(r.rsi + i, {&c, 1}) != cpu::CopyResult::ok)
                    return fault;
                if (!c) break;
                if (i == 31) return error + 63;
            }
            if (queues.size() >= 64 || next > INT32_MAX) return error + 24;
            const uint64_t handle = (uint64_t(next) << 32) | next;
            queues.try_emplace(handle);
            if (!store(m, r.rdi, handle)) {
                queues.erase(handle);
                return fault;
            }
            ++next;
            return 0;
        }
        if (nid == destroy) return queues.erase(r.rdi) ? 0 : bad;
        if (nid == wait_id) {
            const auto result = try_wait(m, r);
            if (!result) throw std::runtime_error("equeue_would_block");
            return *result;
        }
        if (nid == scoped_event_filter_nid) {
            std::array<uint8_t, 2> bytes{};
            if (!r.rdi || r.rdi > UINT64_MAX - 9 || m.read(r.rdi + 8, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_equeue_event");
            return uint32_t(std::bit_cast<int16_t>(bytes));
        }
        if (nid == get_id || nid == get_data) {
            const uint64_t at = nid == get_id ? 0 : 16;
            std::array<uint8_t, 8> bytes;
            if (!r.rdi || r.rdi > UINT64_MAX - at - 7 ||
                m.read(r.rdi + at, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_equeue_event");
            return std::bit_cast<uint64_t>(bytes);
        }
        // AnyPS5 7251c7a8 libSceAgcDriver/Eq/src/Event.cpp. Register a
        // single graphics queue by id. Only an EOP interrupt could signal it.
        const auto& [trace, capture, type, remove, context, start, stop, request] = scoped_driver_nids;
        if (nid == trace || nid == capture) return 0;
        if (nid == start || nid == stop || nid == request) return 0x8a6c1000u;
        if (nid == type || nid == context) {
            std::array<uint8_t, sizeof(Event)> bytes{};
            if (!r.rdi || r.rdi % alignof(Event) || r.rdi > UINT64_MAX - (bytes.size() - 1) ||
                m.read(r.rdi, bytes) != cpu::CopyResult::ok)
                throw std::runtime_error("invalid_equeue_event");
            const auto event = std::bit_cast<Event>(bytes);
            if (event.filter != graphics &&
                (nid == context || int64_t(event.data) != int32_t(event.data)))
                throw std::runtime_error("invalid_agc_event");
            return uint32_t(nid == context ? event.data >> 16 : event.data);
        }
        const bool agc = nid == scoped_agc_add_eq_event_nid || nid == remove;
        if (!agc && nid != add_ampr && nid != add_user && nid != trigger && nid != scoped_delete_user_event_nid)
            throw std::runtime_error("unsupported_equeue_call");
        if (agc && int32_t(r.rsi) < 0) throw std::runtime_error("invalid_agc_event_id");
        auto it = queues.find(r.rdi);
        if (agc && it == queues.end()) throw std::runtime_error("invalid_agc_equeue");
        if (it == queues.end()) return bad;
        auto& queue = it->second;
        const auto id = uint64_t(int32_t(r.rsi));
        const auto filter = agc ? graphics : nid == add_ampr ? ampr : user;
        auto entry = find(queue, id, filter);
        if (nid == scoped_delete_user_event_nid) {
            if (entry == queue.end()) return error + 2;
            queue.erase(entry);
            return 0;
        }
        if (nid == remove) {
            if (entry == queue.end()) throw std::runtime_error("unregistered_agc_event");
            queue.erase(entry);
            return 0;
        }
        if (nid == trigger) {
            if (entry == queue.end()) return error + 2;
            if (entry->pending.empty()) queue.splice(queue.end(), queue, entry);
            entry->pending.assign(1, r.rdx);
            entry->udata = r.rdx;
        } else {
            const auto udata = filter == user ? 0 : r.rdx;
            if (entry != queue.end()) entry->udata = udata;
            else {
                if (queue.size() >= 1024) {
                    if (agc) throw std::runtime_error("agc_equeue_limit");
                    return error + 12;
                }
                queue.push_back({id, filter, udata, {}});
            }
        }
        return 0;
    }
};
}
