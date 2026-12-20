#include "services/scoped_atomic.hpp"

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("scoped atomic check " + std::to_string(line));
}
constexpr uint64_t target = 0x100000008, expected = target + 4;
struct Memory final : cpu::GuestMemory {
    std::array<uint32_t, 2> words{UINT32_MAX, 17};
    uint64_t denied{};
    unsigned writes{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        if (addr != target && addr != expected) return cpu::CopyResult::unmapped;
        check(out.size() == 4);
        const auto word = words[addr == expected];
        for (unsigned i = 0; i < 4; ++i) out[i] = uint8_t(word >> (i * 8));
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> in) override {
        if (addr == denied) return cpu::CopyResult::protected_access;
        check((addr == target || addr == expected) && in.size() == 4);
        auto& word = words[addr == expected];
        word = 0;
        for (unsigned i = 0; i < 4; ++i) word |= uint32_t(in[i]) << (i * 8);
        ++writes;
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    Memory m;
    const auto& [load, cas, add, sub] = services::scoped_atomic_nids;
    check(load == "cjZEuzHkgng" && cas == "0AgCOypbQ90" && add == "iPBqs+YUUFw" && sub == "2HnmKiLmV6s");
    auto call = [&](std::string_view nid, uint64_t a, uint64_t b, uint64_t c = 0,
                    uint64_t d = 5, uint64_t e = 5) {
        return services::scoped_atomic(nid, m, {.rdi=a, .rsi=b, .rdx=c, .rcx=d, .r8=e});
    };
    auto reject = [&](std::string_view reason, auto action) {
        const auto before = m.words;
        const auto count = m.writes;
        try { action(); }
        catch (const std::runtime_error& ex) {
            check(reason == ex.what() && m.words == before && count == m.writes);
            return;
        }
        throw std::logic_error("unexpected atomic success");
    };
    check(call(load, target, 0xffffffff00000002ull) == UINT32_MAX && !m.writes);
    check(call(add, target, 0x100000002, 4) == UINT32_MAX && m.words[0] == 1);
    check(call(sub, target, 2, 3) == 1 && m.words[0] == UINT32_MAX);
    check(!call(cas, target, expected, 19, 2, 2) && m.words[1] == UINT32_MAX && m.writes == 3);
    check(call(cas, target, expected, 0x100000013) == 1 && m.words[0] == 19 &&
          m.words[1] == UINT32_MAX && m.writes == 4);
    reject("unsupported_scoped_atomic", [&] { call("cjZEuzHkgng#z#x", target, 0); });
    for (auto addr : {uint64_t{0}, target + 1, UINT64_MAX}) {
        reject("scoped_atomic_address", [&] { call(add, addr, 1); });
        reject("scoped_atomic_address", [&] { call(cas, target, addr); });
    }
    reject("scoped_atomic_read_denied", [&] { call(load, UINT64_MAX - 3, 0); });
    reject("scoped_atomic_read_denied", [&] { call(cas, target, expected + 4); });
    reject("scoped_atomic_alias", [&] { call(cas, target, target); });
    reject("scoped_atomic_order", [&] { call(load, target, 3); });
    reject("scoped_atomic_order", [&] { call(sub, target, 9, 6); });
    reject("scoped_atomic_order", [&] { call(cas, target, expected, 9, 5, 4); });
    reject("scoped_atomic_order", [&] { call(cas, target, expected, 9, UINT64_MAX, 0); });
    m.denied = expected;
    reject("scoped_atomic_write_denied", [&] { call(cas, target, expected, 9); });
    m.denied = target;
    m.words[1] = 19;
    reject("scoped_atomic_write_denied", [&] { call(cas, target, expected, 9); });
    reject("scoped_atomic_write_denied", [&] { call(add, target, 1); });
    check(call(load, target, 5) == 19);
}
