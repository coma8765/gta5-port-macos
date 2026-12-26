#include "services/scoped_posix.hpp"

#include <set>

using namespace ps5;
using namespace ps5::services;
using namespace ps5::services::scoped_posix;

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::logic_error(message);
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 128> bytes{};
    bool writable = true;
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (addr > bytes.size() || out.size() > bytes.size() - addr) return cpu::CopyResult::unmapped;
        std::copy_n(bytes.data() + addr, out.size(), out.data());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (!writable) return cpu::CopyResult::protected_access;
        if (addr > bytes.size() || in.size() > bytes.size() - addr) return cpu::CopyResult::unmapped;
        std::copy(in.begin(), in.end(), bytes.data() + addr);
        return cpu::CopyResult::ok;
    }
    uint64_t word(uint64_t slot) {
        std::array<uint8_t, 8> value{};
        require(read(slot, value) == cpu::CopyResult::ok, "read fixture");
        return std::bit_cast<uint64_t>(value);
    }
    void put(uint64_t slot, uint64_t value) {
        require(write(slot, std::bit_cast<std::array<uint8_t, 8>>(value)) == cpu::CopyResult::ok, "write fixture");
    }
};
}

int main() {
    {
        Memory m;
        m.put(32, UINT64_MAX);
        require(!scoped_gettimeofday(m, 8, 32, 64) && m.word(8) && m.word(16) < 1000000 &&
                !m.word(32) && !m.word(64), "gettimeofday UTC");
        require(!scoped_gettimeofday(m, 0, 0, 64), "optional outputs");
        m.put(8, 0);
        require(scoped_gettimeofday(m, 8, 121, 64) == UINT32_MAX && m.word(8) && m.word(64) == 14,
                "late timezone fault");
        m.put(32, 17);
        require(scoped_gettimeofday(m, 113, 32, 64) == UINT32_MAX && m.word(32) == 17, "timeval fault");
    }
    {
        Memory m;
        ScopedPosix p;
        const auto [yield, maximum, minimum] = scoped_scheduler_nids;
        require(scoped_scheduler(yield, m, 0, 64) == 0 && scoped_scheduler(minimum, m, 1, 64) == 256 &&
                scoped_scheduler(maximum, m, 3, 64) == 767 && !m.word(64), "priority range");
        require(scoped_scheduler(maximum, m, 2, 64) == UINT32_MAX && m.word(64) == 22, "priority errno");
        auto op = [&](auto nid, uint64_t id) {
            return p.dispatch(nid, m, {.rdi = nid == mutex_lock || nid == mutex_unlock ||
                nid == mutex_destroy ? 8ull : 16ull, .rsi = nid == cond_wait ? 8ull : 0ull}, id);
        };
        auto blocked = [&](uint64_t id, std::string_view expected) {
            try { op(cond_wait, id); }
            catch (const std::runtime_error& e) { if (e.what() == expected) return; throw; }
            throw std::logic_error("unexpected wake");
        };
        require(!op(cond_signal, 3) && !op(mutex_lock, 1) && op(cond_wait, 2) == 1, "ownership");
        blocked(1, "scoped_cond_release");
        require(op(mutex_destroy, 3) == 16 && op(cond_destroy, 3) == 16 && !op(mutex_lock, 2), "use");
        blocked(2, "scoped_cond_release");
        for (auto slot : {8, 16}) {
            auto token = m.word(slot);
            m.put(slot, 0);
            blocked(1, "changed_condition_wait");
            m.put(slot, token);
        }
        blocked(1, "scoped_lock_wait");
        require(!op(mutex_lock, 3) && !op(cond_signal, 3), "signal");
        blocked(1, "scoped_lock_wait");
        require(!op(mutex_unlock, 3) && !op(cond_wait, 1) && !op(mutex_unlock, 1), "reacquire");
        blocked(2, "scoped_lock_wait");
        require(!op(cond_broadcast, 3) && !op(cond_wait, 2) && !op(mutex_unlock, 2) &&
                !op(cond_destroy, 3) && !op(mutex_destroy, 3), "broadcast");
    }
    {
        Memory m;
        ScopedPosix p;
        auto op = [&](auto nid, uint64_t id) {
            return p.dispatch(nid, m, {.rdi = nid == mutex_lock || nid == mutex_unlock ? 8ull : 16ull,
                                       .rsi = 8, .rdx = 40}, id);
        };
        auto block = [&](std::string_view reason) {
            try { op(cond_timedwait, 1); }
            catch (const std::runtime_error& e) { if (e.what() == reason) return; throw; }
            throw std::logic_error("timed wait continued");
        };
        require(!op(mutex_lock, 1), "lock");
        m.put(48, 1000000000);
        require(op(cond_timedwait, 1) == 22 && !p.condition_deadline(1), "invalid nanoseconds");
        m.put(48, 0);
        block("scoped_cond_release");
        require(p.condition_deadline(1).has_value() && !op(mutex_lock, 2), "timed unlock");
        require(!op(cond_signal, 2) && !p.condition_signalled(1), "late signal");
        block("scoped_lock_wait");
        require(!op(mutex_unlock, 2) && op(cond_timedwait, 1) == 60, "timeout");
        m.put(40, INT64_MAX);
        block("scoped_cond_release");
        m.put(48, UINT64_MAX);
        require(!op(cond_broadcast, 2) && p.condition_signalled(1) && !op(cond_timedwait, 1) &&
                !op(mutex_unlock, 1) && !p.condition_deadline(1), "timed signal");
    }
    std::set<std::string_view> nids;
    for (auto nid : scoped_posix_nids)
        require(nid.size() == 11 && nids.insert(nid).second, "invalid POSIX catalog");

    ScopedPosix session;
    Memory memory;
    constexpr uint64_t self = 104;
    auto call = [&](std::string_view nid, uint64_t slot, uint64_t arg = 0) {
        return session.dispatch(nid, memory, {.rdi = slot, .rsi = arg}, self);
    };
    constexpr uint64_t attr = 8, mutex = 24, other = 48, rw = 72;
    memory.bytes.fill(0xa5); // Explicit init overwrites uninitialized stack and heap slots.
    require(!call("dQHWEsJtoE4", attr) && !call("mDmgMOGVUqg", attr, 2) &&
            !call("5txKfcMUAok", attr, 1) && !call("ttHNfU+qDBU", mutex, attr) &&
            !call("HF7lK46xzjY", attr), "recursive constructor");
    const auto original = memory.word(mutex);
    require(!memory.word(attr) && original > 2 && memory.bytes[mutex - 1] == 0xa5 &&
            memory.bytes[mutex + 8] == 0xa5, "slot boundaries");
    require(!call(mutex_lock, mutex) && !call(mutex_try, mutex) && call(mutex_destroy, mutex) == 16 &&
            !call(mutex_unlock, mutex) && call(mutex_destroy, mutex) == 16 &&
            !call(mutex_unlock, mutex) && call(mutex_unlock, mutex) == 1, "recursive depth");
    require(call(attr_type, attr, 1) == 22 && call(mutex_init, mutex) == 16, "invalid reinit");
    memory.put(other, original);
    require(call(mutex_lock, other) == 22 && call(rw_write, mutex) == 22, "copied or wrong-kind handle");
    ScopedPosix separate;
    require(separate.dispatch(mutex_lock, memory, {.rdi = mutex}) == 22, "session leak");

    memory.writable = false;
    require(call(mutex_destroy, mutex) == 14 && memory.word(mutex) == original &&
            call(attr_init, attr) == 14 && !memory.word(attr), "denied publication");
    memory.writable = true;
    require(!call(mutex_destroy, mutex) && memory.word(mutex) == 2 && call(mutex_lock, mutex) == 22,
            "destroyed sentinel");
    require(!call(attr_init, attr) && call(attr_protocol, attr, 3) == 22 &&
            call(attr_type, attr, 0) == 22 && !call(attr_type, attr, 0x100000001) &&
            !call(mutex_init, mutex, attr) && !call(attr_destroy, attr), "attribute validation");
    auto fresh = memory.word(mutex);
    memory.put(mutex, original);
    require(call(mutex_lock, mutex) == 22, "retired handle reused");
    memory.put(mutex, fresh);
    require(!call(mutex_lock, mutex) && call(mutex_try, mutex) == 16 && call(mutex_lock, mutex) == 11 &&
            !call(mutex_unlock, mutex) && !call(mutex_destroy, mutex), "error-check mutex");

    memory.put(other, 0);
    memory.writable = false;
    require(call(mutex_lock, other) == 14 && !memory.word(other), "static init permission");
    memory.writable = true;
    require(!call(mutex_try, other) && !call(mutex_unlock, other) && !call(mutex_destroy, other),
            "lazy mutex");
    memory.put(other, 1);
    require(!call(mutex_lock, other) && call(mutex_try, other) == 22 && !call(mutex_unlock, other) &&
            !call(mutex_destroy, other), "adaptive mutex");

    require(!call(rw_init, rw) && !call(rw_write, rw) && call(rw_read, rw) == 11 &&
            !call(rw_unlock, rw) && !call(rw_read, rw) && !call(rw_read, rw) &&
            call(rw_write, rw) == 11 && !call(rw_unlock, rw) && !call(rw_unlock, rw) &&
            call(rw_unlock, rw) == 1 && !call(rw_destroy, rw) && memory.word(rw) == 1 &&
            call(rw_write, rw) == 22, "rwlock lifecycle");
    require(call(mutex_init, 0) == 14 && call(attr_init, 129) == 14 &&
            call(mutex_init, mutex, UINT64_MAX) == 14, "invalid guest address");
    try {
        call("9UK1vLZQft4", mutex);
        throw std::logic_error("SCE NID accepted as POSIX");
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()) == "unsupported_scoped_posix", "wrong unsupported error");
    }

    constexpr uint64_t cond = 120;
    require(scoped_posix_nids[14] == thread_self && scoped_posix_nids.size() == 21 && scoped_posix_nids[19] == "Op8TBGY5KHg" &&
            scoped_posix_nids[15] == "0TyVk4MSLt0" && scoped_posix_nids[16] == "RXXqi4CtF8w" &&
            scoped_posix_nids[17] == "2MOy+rUfuhQ" && scoped_posix_nids[18] == "mkx2fVhNMsg",
            "condition NIDs must append to existing catalog");
    for (auto nid : {cond_init, cond_destroy, cond_signal, cond_broadcast})
        require(call(nid, 0) == 22 && call(nid, 121) == 14 && call(nid, 128) == 14,
                "invalid condition slot");
    memory.put(cond, 0);
    memory.writable = false;
    require(!call(cond_destroy, cond) && call(cond_signal, cond) == 14 &&
            call(cond_init, cond) == 14 && !memory.word(cond), "static condition publication");
    memory.writable = true;
    require(!call(cond_broadcast, cond), "lazy broadcast");
    const auto lazy = memory.word(cond);
    require(lazy > 2 && !call(cond_signal, cond) && memory.word(cond) == lazy &&
            call(mutex_lock, cond) == 22 && call(rw_destroy, cond) == 22 &&
            call(attr_init, cond) == 16, "condition ownership");
    memory.put(other, lazy);
    require(call(cond_signal, other) == 22 && call(cond_destroy, other) == 22 &&
            separate.dispatch(cond_broadcast, memory, {.rdi = cond}) == 22, "copied condition");
    require(!call(attr_init, attr) && call(cond_init, attr) == 16 && call(cond_signal, attr) == 22 &&
            call(cond_init, cond, attr) == 22 && call(cond_init, cond, 128) == 14 &&
            !call(attr_destroy, attr), "attribute and condition kind isolation");
    memory.writable = false;
    require(call(cond_destroy, cond) == 14 && call(cond_init, cond) == 14 &&
            !call(cond_broadcast, cond) && memory.word(cond) == lazy, "denied replacement or destroy");
    memory.writable = true;
    require(!call(cond_init, cond, attr) && memory.word(cond) != lazy, "default attribute replacement");
    const auto replacement = memory.word(cond);
    memory.put(cond, lazy);
    require(call(cond_destroy, cond) == 22 && call(cond_init, cond) == 22, "stale condition");
    memory.put(cond, replacement);
    require(!call(cond_destroy, cond) && memory.word(cond) == 1 && call(cond_destroy, cond) == 22 &&
            call(cond_signal, cond) == 22 && call(cond_broadcast, cond) == 22, "destroyed condition sentinel");
    require(!call(cond_init, cond) && !call(cond_destroy, cond), "explicit condition reinit");
    memory.put(cond, 0);
    require(!call(cond_signal, cond) && memory.word(cond) > 2 && !call(cond_destroy, cond) &&
            memory.bytes[cond - 1] == 0xa5, "lazy signal and exact slot width");

    for (auto nid : scoped_pthread_nids)
        require(nid.size() == 11 && nids.insert(nid).second, "duplicate pthread NID");
    auto kernel = [&](std::string_view nid, uint64_t slot, uint64_t arg = 0) {
        return session.dispatch_kernel(nid, memory, {.rdi = slot, .rsi = arg}, self);
    };
    auto before = memory.bytes;
    require(session.dispatch("EotR8a3ASf4", memory, {}, self) == self &&
            kernel("aI+OeCz8xrQ", UINT64_MAX) == self && before == memory.bytes,
            "guest thread identity mismatch");
    for (auto address : {uint64_t{0}, uint64_t{128}}) {
        try {
            session.dispatch_kernel("aI+OeCz8xrQ", memory, {}, address);
            throw std::logic_error("unmapped identity returned");
        } catch (const std::runtime_error& e) {
            require(std::string_view(e.what()) == "invalid_scoped_pthread_self", "identity failure");
        }
    }
    require(!kernel("F8bUHwAG284", attr) && !kernel("iMp8QpE+XO4", attr, 2) &&
            !kernel("1FGvU0i9saQ", attr, 1) && !kernel("cmo1RIYva9o", mutex, attr) &&
            !kernel("smWEktiyyG0", attr), "SCE constructor");
    require(!call(mutex_lock, mutex) && !kernel("upoVrzMHFeE", mutex) &&
            kernel("2Of0f+3mhhE", mutex) == 0x80020010 && !call(mutex_unlock, mutex) &&
            !kernel("tn3VlD0hG60", mutex) && !kernel("2Of0f+3mhhE", mutex),
            "mixed POSIX and SCE recursion");
    require(!call(mutex_init, mutex) && !kernel("9UK1vLZQft4", mutex) &&
            kernel("9UK1vLZQft4", mutex) == 0x8002000b && call(mutex_try, mutex) == 16 &&
            !call(mutex_unlock, mutex) && !call(mutex_destroy, mutex), "SCE on POSIX mutex");
    memory.put(other, 0);
    require(kernel("tn3VlD0hG60", other) == 0x80020001 && !memory.word(other) &&
            !kernel("2Of0f+3mhhE", other) && memory.word(other) == 2 &&
            kernel("9UK1vLZQft4", other) == 0x80020016 &&
            kernel("F8bUHwAG284", 128) == 0x8002000e, "SCE static or error convention");
    try {
        kernel(mutex_lock, other);
        throw std::logic_error("POSIX NID accepted as SCE");
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()) == "unsupported_scoped_pthread", "wrong kernel rejection");
    }

    constexpr uint64_t peer = 88, third = 96;
    auto another = [&](std::string_view nid, uint64_t slot) {
        return session.dispatch(nid, memory, {.fs = peer, .rdi = slot});
    };
    auto peer_kernel = [&](std::string_view nid) {
        return session.dispatch_kernel(nid, memory, {.rdi = mutex}, peer);
    };
    auto writer = [&] { return session.dispatch(rw_write, memory, {.rdi = rw}, third); };
    auto blocked = [&](auto attempt) {
        const auto snapshot = memory.bytes;
        try {
            attempt();
            throw std::logic_error("contended lock did not yield");
        } catch (const std::runtime_error& e) {
            require(std::string_view(e.what()) == "scoped_lock_wait" && memory.bytes == snapshot,
                    "wrong scheduler signal or changed slot");
        }
    };
    auto posix_lock = [&] { return session.dispatch_result(mutex_lock, memory, {.fs = peer, .rdi = mutex}); };
    auto sce_lock = [&] { return session.dispatch_kernel_result("9UK1vLZQft4", memory, {.rdi = mutex}, peer); };
    require(!call(attr_init, attr) && !call(attr_type, attr, 2) &&
            !call(mutex_init, mutex, attr) && !call(attr_destroy, attr) &&
            !call(mutex_lock, mutex) && !kernel("upoVrzMHFeE", mutex), "nested recursive owner");
    require(another(mutex_try, mutex) == 16 && peer_kernel("upoVrzMHFeE") == 0x80020010 &&
            another(mutex_unlock, mutex) == 1 && peer_kernel("tn3VlD0hG60") == 0x80020001,
            "foreign recursive owner");
    blocked([&] { another(mutex_lock, mutex); });
    const auto before_retry = memory.bytes;
    require(!posix_lock() && !sce_lock() && memory.bytes == before_retry, "mutex wait result");
    const auto active_token = memory.word(mutex);
    memory.put(mutex, 0);
    require(posix_lock() == 22 && sce_lock() == 0x80020016u, "retry skipped token validation");
    memory.put(mutex, active_token);
    require(session.dispatch_result(mutex_lock, memory, {.rdi = 128}, peer) == 14 &&
            session.dispatch_kernel_result("9UK1vLZQft4", memory, {.rdi = 128}, peer) == 0x8002000eu,
            "missing guest slot treated as contention");
    require(!call(mutex_unlock, mutex) && !sce_lock(), "release one depth");
    blocked([&] { peer_kernel("9UK1vLZQft4"); });
    require(!call(mutex_unlock, mutex) && sce_lock() == 0 &&
            !peer_kernel("9UK1vLZQft4") && !another(mutex_unlock, mutex) &&
            call(mutex_unlock, mutex) == 1 && !another(mutex_unlock, mutex) &&
            !call(mutex_destroy, mutex), "recursive ownership transfer");

    memory.put(mutex, 1);
    require(!call(mutex_lock, mutex) && call(mutex_try, mutex) == 22 &&
            another(mutex_try, mutex) == 16, "adaptive contention vs self");
    blocked([&] { another(mutex_lock, mutex); });
    require(!call(mutex_unlock, mutex) && posix_lock() == 0 && !another(mutex_unlock, mutex) &&
            !another(mutex_lock, mutex) && !another(mutex_unlock, mutex) &&
            !call(mutex_destroy, mutex), "adaptive retry");

    require(!call(rw_init, rw) && !call(rw_read, rw) && !call(rw_read, rw) &&
            !another(rw_read, rw) && another(rw_write, rw) == 11 &&
            session.dispatch(rw_unlock, memory, {.rdi = rw}, third) == 1, "per-thread read depths");
    blocked(writer);
    blocked([&] { session.dispatch_result(rw_write, memory, {.rdi = rw}, third); });
    require(!another(rw_unlock, rw) && another(rw_unlock, rw) == 1 &&
            !call(rw_unlock, rw) && call(rw_destroy, rw) == 16, "reader ownership preserved");
    blocked(writer);
    require(!call(rw_unlock, rw) && !writer() && call(rw_unlock, rw) == 1 && writer() == 11,
            "writer acquisition and ownership");
    blocked([&] { another(rw_read, rw); });
    blocked([&] { session.dispatch_result(rw_read, memory, {.rdi = rw}, peer); });
    blocked([&] { call(rw_write, rw); });
    require(!session.dispatch(rw_unlock, memory, {.rdi = rw}, third) &&
            !another(rw_read, rw) && !another(rw_unlock, rw) && !call(rw_destroy, rw),
            "reader retry after writer release");
}
