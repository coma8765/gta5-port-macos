#include "services/scoped_equeue.hpp"
#include <cstring>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("equeue check at " + std::to_string(line));
}

constexpr uint64_t base = 1ull << 33, name = base + 8, timeout = base + 40, count = base + 44, events = base + 64;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 256> bytes{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        const auto i = addr - base;
        if (i > bytes.size() || out.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.begin() + i, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        const auto i = addr - base;
        if (i > bytes.size() || in.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.begin() + i);
        return cpu::CopyResult::ok;
    }
    template<class T> T get(uint64_t addr) const {
        T result;
        std::memcpy(&result, bytes.data() + (addr - base), sizeof(result));
        return result;
    }
};
}

int main() {
    Memory m;
    services::ScopedEqueue q, other;
    const auto& [create, destroy, add_ampr, add_user, trigger, get_id, get_data, wait] = services::scoped_equeue_nids;
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b = 0, uint64_t c = 0,
                    uint64_t d = 0, uint64_t e = 0) {
        return q.dispatch(nid, m, {.rdi = a, .rsi = b, .rdx = c, .rcx = d, .r8 = e});
    };
    constexpr uint64_t err = 0x80020000;
    check(call(create, 0, name) == err + 22 && call(create, base, 0) == err + 22);
    check(call(create, base - 1, name) == err + 14 && call(create, base, base - 1) == err + 14);
    std::fill_n(m.bytes.begin() + 8, 32, 'q');
    check(call(create, base, name) == err + 63);
    m.bytes[39] = 0;
    check(call(create, base, name) == 0);
    const auto handle = m.get<uint64_t>(base);
    check(handle > UINT32_MAX && other.trigger_ampr(handle, 1, 0) == err + 9);
    check(call(add_user, uint32_t(handle), 1) == err + 9);
    auto poll = [&](uint64_t n) { return call(wait, handle, events, n, count, timeout); };
    check(poll(0) == err + 22 && poll(UINT32_MAX) == err + 22);
    check(call(wait, handle, 0, 1, count, timeout) == err + 14);
    check(call(wait, handle, events, 1, 0, timeout) == err + 22);
    check(call(wait, handle, events, 1, count, base - 1) == err + 14);
    check(call(trigger, handle, 7) == err + 2 && q.trigger_ampr(handle, 7, 0) == err + 2);
    check(!call(add_user, handle, 7) && !call(add_ampr, handle, 7, 0x1234));
    check(poll(2) == err + 60 && m.get<uint32_t>(count) == 0);
    cpu::Registers wait_regs{.rdi=handle, .rsi=events, .rdx=1, .rcx=count};
    check(!q.try_wait(m, wait_regs) && !q.has_timed_waits());
    wait_regs.r8 = timeout;
    check(q.try_wait(m, wait_regs) == err + 60);
    const uint32_t micros = 60000000;
    std::memcpy(m.bytes.data() + 40, &micros, sizeof(micros));
    check(!q.try_wait(m, wait_regs));
    const auto original = q.deadline(wait_regs.fs);
    std::fill_n(m.bytes.data() + 40, 4, 0);
    check(q.has_timed_waits() && !q.try_wait(m, wait_regs) && q.deadline(wait_regs.fs) == original);
    check(!call(trigger, handle, 7, 2) && q.try_wait(m, wait_regs) == 0 && !q.has_timed_waits());
    check(m.get<uint32_t>(count) == 1 && call(get_data, events) == 2);
    m.bytes[40] = 1;
    for (uint64_t address : {uint64_t{0}, timeout}) {
        bool stopped = false;
        try { call(wait, handle, events, 1, count, address); }
        catch (const std::runtime_error& ex) { stopped = std::string_view(ex.what()) == "equeue_would_block"; }
        check(stopped);
    }
    m.bytes[40] = 0;
    check(!q.can_resume(handle));
    constexpr uint64_t token = 0xfedcba9876543210ull;
    check(!call(trigger, handle, 7, 1) && !call(trigger, handle, 7, token));
    check(q.can_resume(handle));
    check(!call(wait, handle, events, 3, count) && m.get<uint32_t>(count) == 1);
    check(!q.can_resume(handle));
    check(call(get_id, events) == 7 && call(get_data, events) == token);
    check(m.get<int16_t>(events + 8) == -11 && m.get<uint16_t>(events + 10) == 0x21);
    check(!m.get<uint32_t>(events + 12) && m.get<uint64_t>(events + 24) == token);
    check(poll(1) == err + 60 && !m.get<uint32_t>(count));
    for (unsigned i = 0; i < 3; ++i) check(!q.trigger_ampr(handle, 7, token + i));
    check(q.can_resume(handle));
    check(!call(add_ampr, handle, 7, 0x6789));
    check(!poll(2) && m.get<uint32_t>(count) == 2);
    for (unsigned i = 0; i < 2; ++i) {
        const auto at = events + 32 * i;
        check(call(get_id, at) == 7 && call(get_data, at) == token + i);
        check(m.get<int16_t>(at + 8) == -25 && m.get<uint64_t>(at + 24) == 0x6789);
    }
    check(!poll(2) && m.get<uint32_t>(count) == 1 && call(get_data, events) == token + 2);
    check(!call(add_user, handle, UINT32_MAX) && !call(trigger, handle, UINT32_MAX, 0));
    check(!poll(1) && call(get_id, events) == UINT64_MAX && !call(get_data, events));
    constexpr auto add_graphics = services::scoped_agc_add_eq_event_nid;
    static_assert(noexcept(q.trigger_graphics(0, 0)));
    q.trigger_graphics(0, 0);
    check(!call(add_graphics, handle, 0, token));
    check(!call(add_graphics, handle, 0x20, token + 1));
    check(!call(add_user, handle, 0) && !call(add_ampr, handle, 0));
    check(!call(create, base, name));
    const auto second = m.get<uint64_t>(base);
    check(!call(add_graphics, second, 0, token + 2));
    q.trigger_graphics(1, 0);
    other.trigger_graphics(0, 0);
    check(!q.can_resume(handle) && !q.can_resume(second));
    q.trigger_graphics(0, 0);
    q.trigger_graphics(0, 0);
    check(q.can_resume(handle) && q.can_resume(second));
    check(!poll(4) && m.get<uint32_t>(count) == 1);
    check(!call(get_id, events) && !call(get_data, events));
    check(m.get<int16_t>(events + 8) == -14 && m.get<uint16_t>(events + 10) == 0x21);
    check(!m.get<uint32_t>(events + 12) && m.get<uint64_t>(events + 24) == token);
    check(!q.can_resume(handle) && q.can_resume(second));
    check(!call(wait, second, events, 2, count, timeout) && m.get<uint32_t>(count) == 1);
    check(m.get<uint64_t>(events + 24) == token + 2 && !q.can_resume(second));
    q.trigger_graphics(0x20, 0x38);
    q.trigger_graphics(0x20, 0x1234567);
    check(!call(add_graphics, handle, 0x20, token + 3));
    check(!q.can_resume(second) && !poll(2) && m.get<uint32_t>(count) == 1);
    check(call(get_id, events) == 0x20 && call(get_data, events) == 0x12345670020ull);
    check(m.get<uint64_t>(events + 24) == token + 3 && poll(1) == err + 60);
    const auto& [trace, capture, type, remove, context, start, stop, request] = services::scoped_driver_nids;
    check(!call(trace, 0) && !call(capture, 0));
    for (auto nid : {start, stop, request}) check(call(nid, 0) == 0x8a6c1000u);
    check(call(type, events) == 0x45670020 && call(context, events) == 0x1234567);
    check(!call(remove, handle, 0x20));
    q.trigger_graphics(0x20, 1);
    check(!q.can_resume(handle));
    check(!call(destroy, second));
    q.trigger_graphics(0, 0);
    check(!poll(1) && !call(get_id, events) && !q.can_resume(handle));
    check(!call(destroy, handle) && call(destroy, handle) == err + 9);
    check(q.can_resume(handle));
    check(poll(1) == err + 9 && !m.get<uint32_t>(count));
    check(!call(create, base, name) && m.get<uint64_t>(base) != handle);
    check(q.trigger_ampr(handle, 7, 1) == err + 9);
}
