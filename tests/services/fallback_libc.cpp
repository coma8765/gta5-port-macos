#include "services/fallback_libc.hpp"

#include <set>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("fallback libc check at line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    static constexpr uint64_t base = 0x100000000ull;
    std::array<uint8_t, 8192> bytes{};
    unsigned writes{};
    bool writable{true};
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        const auto offset = address - base;
        if (offset > bytes.size() || out.size() > bytes.size() - offset)
            return cpu::CopyResult::unmapped;
        std::copy_n(bytes.begin() + offset, out.size(), out.begin());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> data) override {
        if (!writable) return cpu::CopyResult::protected_access;
        const auto offset = address - base;
        if (offset > bytes.size() || data.size() > bytes.size() - offset)
            return cpu::CopyResult::unmapped;
        ++writes;
        std::copy(data.begin(), data.end(), bytes.begin() + offset);
        return cpu::CopyResult::ok;
    }
};
}

int main() {
    std::set<std::string_view> names;
    for (auto nid : services::fallback_libc_nids)
        check(nid.size() == 11 && names.insert(nid).second);
    Memory memory;
    constexpr auto a = Memory::base, b = a + 16, last = a + 8191;
    auto call = [&](std::string_view nid, uint64_t x, uint64_t y, uint64_t n = 0) {
        check(names.contains(nid));
        return services::fallback_libc(nid, memory, {.rdi = x, .rsi = y, .rdx = n});
    };
    auto rejects = [&](std::string_view why, auto fn) {
        const auto before = memory.bytes;
        const auto writes = memory.writes;
        try { fn(); }
        catch (const std::runtime_error& error) {
            check(error.what() == why && memory.bytes == before && memory.writes == writes);
            return;
        }
        throw std::logic_error("unexpected fallback success");
    };
    rejects("unsupported_fallback_libc", [&] {
        services::fallback_libc("DfivPArhucg#A#B", memory, {});
    });
    for (auto nid : {"DfivPArhucg", "8u8lPzUEq+U", "aesyjrHVWy4", "5jNubw4vlAA", "E8wCoUEbfzk"})
        check(call(nid, 0, 0, 0) == 0);
    check(call("6sJWiWSRuqk", a, 0, 0) == a && !memory.writes);

    auto& bytes = memory.bytes;
    bytes[0] = bytes[16] = 0xff;
    bytes[2] = 3;
    bytes[18] = 255;
    check(call("DfivPArhucg", a, b, 3) == uint32_t(-252));
    check(call("DfivPArhucg", b, a, 3) == 252);
    check(!call("Ovb2dSJOAuE", a, b));
    check(call("8u8lPzUEq+U", a, 0x103, 3) == a + 2);
    check(!call("8u8lPzUEq+U", a, 3, 2));
    bytes[16] = 1;
    check(call("Ovb2dSJOAuE", a, b) == 254 && call("aesyjrHVWy4", b, a, 1) == uint32_t(-254));
    bytes[1] = 1;
    bytes[2] = 255;
    check(call("ob5xAW4ln-0", a, 0x1ff) == a && call("9yDWMxEFdJU", a, 255) == a + 2);
    for (auto nid : {"ob5xAW4ln-0", "9yDWMxEFdJU"}) {
        check(call(nid, a, 0) == a + 3 && !call(nid, a, 'x'));
        check(call(nid, last, 0) == last);
    }
    check(call("5jNubw4vlAA", a, 2) == 2 && call("5jNubw4vlAA", a, UINT64_MAX) == 3);
    bytes[0] = 0; bytes[1] = 0x80;
    bytes[16] = 255; bytes[17] = 0x7f;
    check(call("pNtJdE3x49E", a, b) == 1 && call("pNtJdE3x49E", b, a) == UINT32_MAX);
    bytes[16] = 0; bytes[17] = 0x80; bytes[2] = 0;
    check(!call("E8wCoUEbfzk", a, b, 1) && call("pNtJdE3x49E", a, b) == UINT32_MAX);
    rejects("fallback_libc_read_denied", [&] { call("pNtJdE3x49E", last, b); });
    rejects("fallback_libc_read_denied", [&] { call("DfivPArhucg", UINT64_MAX, b, 2); });
    rejects("fallback_libc_read_denied", [&] { call("Ovb2dSJOAuE", 0, a); });
    rejects("fallback_libc_limit", [&] { call("8u8lPzUEq+U", a, 0, UINT64_MAX); });

    bytes.fill(0xa5);
    check(call("5jNubw4vlAA", last, 1) == 1 && !call("aesyjrHVWy4", last, a, 1));
    rejects("fallback_libc_limit", [&] { call("9yDWMxEFdJU", a, 0xa5); });
    rejects("fallback_libc_limit", [&] { call("Ovb2dSJOAuE", a, a); });
    rejects("fallback_libc_limit", [&] { call("6sJWiWSRuqk", b, a, 4097); });
    rejects("fallback_libc_read_denied", [&] { call("6sJWiWSRuqk", b, last, 2); });
    rejects("fallback_libc_overlap", [&] { call("6sJWiWSRuqk", a + 1, a, 4); });
    rejects("fallback_libc_overlap", [&] { call("6sJWiWSRuqk", a, a + 1, 4); });
    rejects("fallback_libc_write_denied", [&] { call("6sJWiWSRuqk", last, a, 2); });
    memory.writable = false;
    rejects("fallback_libc_write_denied", [&] { call("6sJWiWSRuqk", b, a, 2); });
    memory.writable = true;
    bytes[0] = 'a'; bytes[1] = 'b'; bytes[2] = 'c';
    check(call("6sJWiWSRuqk", b, a, 2) == b && bytes[16] == 'a' && bytes[17] == 'b' && bytes[18] == 0xa5);
    bytes.back() = 0;
    check(call("6sJWiWSRuqk", b, last, 4) == b && memory.writes == 2);
    check(!bytes[16] && !bytes[17] && !bytes[18] && !bytes[19] && bytes[20] == 0xa5);
}
