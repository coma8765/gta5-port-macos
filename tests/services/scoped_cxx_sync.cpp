#include "services/scoped_cxx_sync.hpp"
#include <cstring>

using namespace ps5;
using namespace ps5::services;

namespace {
void check(bool ok) {
    if (!ok) throw std::logic_error("scoped_cxx_sync_test_failed");
}
void expect(std::string_view reason, auto fn) {
    try { fn(); }
    catch (const std::runtime_error& e) {
        if (e.what() == reason) return;
        throw;
    }
    throw std::logic_error("missing_scoped_cxx_sync_stop");
}

struct Memory final : cpu::GuestMemory {
    std::array<uint64_t, 8> words{};
    bool writable = true;
    cpu::CopyResult read(uint64_t slot, std::span<uint8_t> bytes) override {
        if (slot % 8 || slot > sizeof(words) || bytes.size() > sizeof(words) - slot)
            return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data(), &words[slot / 8], bytes.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t slot, std::span<const uint8_t> bytes) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (slot % 8 || slot >= sizeof(words) || bytes.size() != 8) return cpu::CopyResult::unmapped;
        std::memcpy(&words[slot / 8], bytes.data(), 8);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    const auto& [signal, destroy_mutex, destroy_cond, init_cond, broadcast,
                 init_mutex, unlock, lock, init_named, wait, sys_lock, sys_unlock] = scoped_cxx_sync_nids;
    ScopedCxxSync sync;
    Memory m;
    constexpr uint64_t mutex = 8, cond = 16;
    auto call = [&](auto nid, uint64_t fs, uint64_t slot, uint64_t arg = 0) {
        return sync.dispatch(nid, m, {.fs = fs, .rax = 77, .rdi = slot, .rsi = arg, .rdx = UINT64_MAX}, fs);
    };
    auto park = [&](uint64_t fs, std::string_view reason) {
        expect(reason, [&] { call(wait, fs, cond, mutex); });
    };
    expect("unsupported_scoped_mutex_type", [&] { call(init_mutex, 0, mutex, 0x202); });
    m.writable = false;
    expect("invalid_scoped_cxx_write", [&] { call(init_mutex, 0, mutex, 1); });
    m.writable = true;
    check(!call(init_mutex, 0, mutex, 1) && !call(init_cond, 0, cond));
    check(sys_lock == "kALvdgEv5ME" && sys_unlock == "9nf8joUTSaQ");
    const auto slots = m.words;
    m.writable = false;
    check(call(sys_lock, 0, UINT64_MAX) == 77 && call(sys_lock, 0, 0) == 77);
    check(ScopedCxxSync{}.dispatch(sys_lock, m, {.rax = 99}, 1) == 99);
    expect("invalid_scoped_syslock_unlock", [&] { call(sys_unlock, 1, mutex); });
    expect("scoped_lock_wait", [&] { call(sys_lock, 1, 0); });
    expect("changed_cxx_sync_wait", [&] { call(lock, 1, mutex); });
    check(call(sys_unlock, 0, UINT64_MAX) == 77);
    expect("scoped_lock_wait", [&] { call(sys_lock, 1, 0); });
    check(call(sys_unlock, 0, 0) == 77 && call(sys_lock, 1, 0) == 77);
    check(call(sys_unlock, 1, 0) == 77 && m.words == slots);
    expect("invalid_scoped_syslock_unlock", [&] { call(sys_unlock, 1, 0); });
    m.writable = true;
    check(!call(unlock, 0, mutex)); // already unlocked
    check(!call(lock, 0, mutex) && call(lock, 0, mutex) == 3);
    check(!call(unlock, 2, mutex) && !call(wait, 2, cond, mutex));
    expect("scoped_mutex_locked", [&] { call(destroy_mutex, 0, mutex); });
    expect("scoped_lock_wait", [&] { call(lock, 2, mutex); });
    check(!call(unlock, 0, mutex) && !call(lock, 2, mutex));
    check(!call(signal, 0, cond)); // notifications are not sticky
    park(2, "scoped_cond_release");
    park(2, "scoped_lock_wait");
    expect("cxx_sync_in_use", [&] { call(destroy_mutex, 0, mutex); });
    expect("cxx_sync_in_use", [&] { call(destroy_cond, 0, cond); });
    for (uint64_t id : {3, 4}) {
        check(!call(lock, id, mutex));
        park(id, "scoped_cond_release");
    }
    check(!call(lock, 1, mutex) && !call(signal, 1, cond));
    check(sync.condition_signalled(2) && !sync.condition_signalled(3) && !sync.condition_signalled(4));
    park(2, "scoped_lock_wait"); // signalled, mutex still held
    check(!call(unlock, 1, mutex));
    park(3, "scoped_lock_wait");
    const auto saved = m.words[1];
    m.words[1] = 0;
    expect("invalid_scoped_mutex", [&] { call(wait, 2, cond, mutex); });
    m.words[1] = saved;
    check(!call(wait, 2, cond, mutex) && call(lock, 2, mutex) == 3);
    check(!call(broadcast, 2, cond) && !call(unlock, 2, mutex));
    check(!sync.condition_signalled(2) && sync.condition_signalled(3) && sync.condition_signalled(4));
    check(!call(wait, 3, cond, mutex));
    park(4, "scoped_lock_wait");
    check(!call(unlock, 3, mutex) && !call(wait, 4, cond, mutex) && !call(unlock, 4, mutex));

    m.words[3] = saved;
    expect("invalid_scoped_mutex", [&] { call(lock, 1, 24); });
    expect("invalid_scoped_condition", [&] { call(signal, 1, mutex); });
    expect("invalid_scoped_cxx_read", [&] { call(lock, 1, UINT64_MAX); });
    expect("invalid_scoped_mutex", [&] { ScopedCxxSync{}.dispatch(lock, m, {.rdi = mutex}, 1); });
    m.writable = false;
    expect("invalid_scoped_cxx_write", [&] { call(destroy_mutex, 1, mutex); });
    m.writable = true;
    check(m.words[1] == saved && call(destroy_mutex, 1, mutex) == 77 && m.words[1] != saved);
    check(call(destroy_mutex, 1, mutex) == 77);
    for (uint64_t type : {0x101, 0x102}) {
        check(!call(init_named, 1, mutex, (1ull << 32) | type) && m.words[1] != saved);
        check(!call(lock, 1, mutex) && !call(lock, 1, mutex));
        check(!call(wait, 1, cond, mutex)); // depth two is a no-op
        check(!call(unlock, 1, mutex));
        expect("scoped_mutex_locked", [&] { call(destroy_mutex, 1, mutex); });
        check(!call(unlock, 1, mutex) && call(destroy_mutex, 1, mutex) == 77);
    }
    constexpr uint64_t lazy = 32, target = 48;
    auto timed = [&](uint64_t t) {
        return sync.dispatch(timed_condition_nid, m, {.rdi=cond, .rsi=lazy, .rdx=t}, 1);
    };
    check(call(mutex_try_nid, 1, lazy) == 0 && call(mutex_try_nid, 1, lazy) == 3);
    check(call(mutex_try_nid, 2, lazy) == 3);
    expect("invalid_cxx_xtime", [&] { timed(target + 8); });
    check(call(mutex_try_nid, 2, lazy) == 3); // Bad input never released the mutex.
    expect("scoped_cond_release", [&] { timed(target); });
    check(sync.condition_deadline(1) <= GuestClock::steady_now());
    check(!call(mutex_try_nid, 2, lazy) && !call(signal, 2, cond));
    check(!sync.condition_signalled(1)); // A late signal cannot cancel a timeout.
    expect("scoped_lock_wait", [&] { timed(target); });
    check(!call(unlock, 2, lazy) && timed(target) == 2 && call(mutex_try_nid, 2, lazy) == 3);
    m.words[6] = INT64_MAX;
    m.words[7] = 1000000000;
    expect("invalid_cxx_xtime", [&] { timed(target); });
    m.words[7] = 0;
    expect("scoped_cond_release", [&] { timed(target); });
    check(sync.condition_deadline(1) == std::chrono::steady_clock::time_point::max());
    check(!call(signal, 2, cond) && sync.condition_signalled(1));
    check(!timed(0) && !sync.condition_deadline(1)); // Target was copied before suspension.
    check(!call(unlock, 1, lazy) && call(destroy_mutex, 1, lazy) == 77);
    check(call(mutex_try_nid, 1, lazy) == 4);
    check(call(destroy_cond, 1, cond) == 77 && !m.words[2]);
    check(call(destroy_cond, 1, cond) == 77);
}
