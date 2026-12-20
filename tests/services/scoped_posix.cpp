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
    std::set<std::string_view> nids;
    for (auto nid : scoped_posix_nids)
        require(nid.size() == 11 && nids.insert(nid).second, "invalid POSIX catalog");

    ScopedPosix session;
    Memory memory;
    auto call = [&](std::string_view nid, uint64_t slot, uint64_t arg = 0) {
        return session.dispatch(nid, memory, {.rdi = slot, .rsi = arg});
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

    for (auto nid : scoped_pthread_nids)
        require(nid.size() == 11 && nids.insert(nid).second, "duplicate pthread NID");
    constexpr uint64_t self = 104;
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
}
