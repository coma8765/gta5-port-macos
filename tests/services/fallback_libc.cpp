#include "services/fallback_libc.hpp"

#include <set>

using namespace ps5;

namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("fallback libc check at line " + std::to_string(line));
}

template<size_t N = 8192>
struct Memory final : cpu::GuestMemory {
    static constexpr uint64_t base = 0x100000000ull;
    std::array<uint8_t, N> bytes{};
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
    constexpr auto a = Memory<>::base, b = a + 16, last = a + 8191;
    {
        Memory<16388> large;
        large.bytes.fill(0xff);
        large.bytes[0] = 'A';
        large.bytes[1] = large.bytes[2] = large.bytes[3] = 0;
        check(services::fallback_libc("0nV21JjYCH8", large, {.rdi = a+4, .rsi = a, .rdx = 8192}) == a+4);
        check(large.writes == 1 && large.bytes[4] == 'A' &&
              std::all_of(large.bytes.begin()+5, large.bytes.end(), [](auto b) { return b == 0; }));
    }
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
    rejects("fallback_libc_limit", [&] { call("0nV21JjYCH8", b, a, UINT64_MAX); });
    rejects("fallback_libc_write_denied", [&] { call("0nV21JjYCH8", b, a, 4097); });
    rejects("unsupported_fallback_libc", [&] {
        services::fallback_libc("DfivPArhucg#A#B", memory, {});
    });
    for (auto nid : {"DfivPArhucg", "8u8lPzUEq+U", "aesyjrHVWy4", "5jNubw4vlAA", "E8wCoUEbfzk"})
        check(call(nid, 0, 0, 0) == 0);
    check(call("6sJWiWSRuqk", a, 0, 0) == a && !memory.writes);

    auto& bytes = memory.bytes;
    bytes[8190] = '%';
    check(call("YQ0navp+YIc", last - 1, 0) == 0 && !memory.writes);
    bytes.back() = 1;
    rejects("fallback_libc_read_denied", [&] { call("YQ0navp+YIc", last, 0); });
    bytes.fill(0);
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

    constexpr auto copy = "kiZSXIWd9vg", cat = "Ls4tzzhimqQ";
    bytes.fill(0xa5);
    rejects("fallback_libc_limit", [&] { call(copy, b, a); });
    rejects("fallback_libc_limit", [&] { call(cat, a, b); });
    bytes[0] = 'A'; bytes[1] = 0xff; bytes[2] = 0;
    check(call(copy, b, a) == b && bytes[16] == 'A' && bytes[17] == 0xff && !bytes[18]);
    check(call(cat, b, a) == b && bytes[17] == 0xff && bytes[18] == 'A' &&
          bytes[19] == 0xff && !bytes[20] && bytes[21] == 0xa5);
    for (auto nid : {copy, cat}) {
        rejects("fallback_libc_overlap", [&] { call(nid, a, a + 1); });
        rejects("fallback_libc_overlap", [&] { call(nid, a + 1, a); });
        rejects("fallback_libc_read_denied", [&] { call(nid, b, last); });
        memory.writable = false;
        rejects("fallback_libc_write_denied", [&] { call(nid, b, a); });
        memory.writable = true;
    }
    bytes.back() = 0;
    check(call(copy, last, a + 2) == last && !bytes.back());
    rejects("fallback_libc_write_denied", [&] { call(cat, last, a); });
    bytes.fill('x');
    bytes[4095] = bytes.back() = 0;
    check(call(copy, a + 4096, a) == a + 4096 && !bytes.back());
    rejects("fallback_libc_limit", [&] { call(cat, a, a + 4096); });

    constexpr auto sub = "viiwFMaNamA", icmp = "AV6ipCNa4Rw", icmp_n = "pXvbDfchu6k", cat_n = "kHg45qPC6f0";
    rejects("fallback_libc_limit", [&] { call(cat_n, a, a + 4096, 1); });
    bytes.fill(0);
    bytes[0] = 'a'; bytes[1] = 'A'; bytes[2] = 'z'; bytes[3] = 'A'; bytes[4] = 'z';
    bytes[16] = 'A'; bytes[17] = 'z';
    check(call(sub, a, b) == a + 1 && !call(sub, b, a) && call(sub, a, last) == a);
    check(!call(icmp, a + 3, b) && call(icmp, a, b) == UINT32_MAX && call(icmp, b, a) == 1);
    check(!call(icmp_n, a, b, 1) && call(icmp_n, a, b, 2) == UINT32_MAX && !call(icmp_n, 0, 0, 0));
    bytes.back() = 'a';
    check(!call(icmp_n, last, b, 1));
    rejects("fallback_libc_read_denied", [&] { call(icmp, last, b); });
    rejects("fallback_libc_read_denied", [&] { call(sub, a, last); });
    bytes.back() = 0xff;
    check(call(icmp, last, b) == 1 && call(cat_n, b, 0, 0) == b);
    check(call(cat_n, b, last, 1) == b && bytes[18] == 0xff && !bytes[19]);
    check(call(cat_n, b, a, UINT64_MAX) == b && bytes[19] == 'a' && bytes[23] == 'z' && !bytes[24]);
    rejects("fallback_libc_overlap", [&] { call(cat_n, a, a + 1, 1); });
    rejects("fallback_libc_overlap", [&] { call(cat_n, a + 1, a, 2); });
    rejects("fallback_libc_read_denied", [&] { call(cat_n, b, last, 2); });
    memory.writable = false;
    rejects("fallback_libc_write_denied", [&] { call(cat_n, b, a, 1); });
    memory.writable = true;

    // AnyPS5 7251c7a8 FormattingWide.cpp:440-460 uses UTF-16 code units.
    constexpr std::string_view vsw = "u0XOsuOmOzc";
    check(names.contains(vsw));
    constexpr auto va = a + 64, save = a + 128, overflow = a + 192;
    constexpr auto fmt = a + 256, text = a + 384, dest = a + 512;
    auto put = [&](uint64_t addr, uint64_t value, unsigned size) {
        for (unsigned i = 0; i < size; ++i)
            bytes.at(addr - a + i) = uint8_t(value >> (8 * i));
    };
    auto wide = [&](uint64_t addr, std::u16string_view value) {
        for (auto unit : value) {
            put(addr, unit, 2);
            addr += 2;
        }
        put(addr, 0, 2);
    };
    auto prepare = [&] {
        bytes.fill(0xa5);
        // The last SysV GP slot holds the string pointer. The int spills to the stack.
        put(va, 40, 4);
        put(va + 4, 48, 4);
        put(va + 8, overflow, 8);
        put(va + 16, save, 8);
        put(save + 40, text, 8);
        put(overflow, 37, 8);
        wide(text, u"\u03a9X");
        wide(fmt, u"%ls:%04d%%");
    };
    auto format = [&](uint64_t capacity, uint64_t args) {
        return services::fallback_libc(vsw, memory,
            {.rdi = dest, .rsi = capacity, .rdx = fmt, .rcx = args});
    };
    auto output = [&](std::u16string_view expected) {
        auto i = dest - a;
        check(bytes[i - 1] == 0xa5);
        for (auto unit : expected) {
            check(bytes[i] == uint8_t(unit) && bytes[i + 1] == uint8_t(unit >> 8));
            i += 2;
        }
        check(!bytes[i] && !bytes[i + 1] && bytes[i + 2] == 0xa5);
    };
    bytes.fill(0xa5);
    wide(text, u"ΩXΩ");
    check(call("FM5NPnLqBc8", dest, text) == dest);
    output(u"ΩXΩ");
    check(call("KZm8HUIX2Rw", dest, text) == dest);
    output(u"ΩXΩΩXΩ");
    check(call("Ezzq78ZgHPs", dest, 0x103a9) == dest);
    check(call("g3ShSirD50I", dest, 0x3a9) == dest + 10);
    check(call("g3ShSirD50I", dest, 0) == dest + 12);
    check(call("WDpobjImAb4", dest, text + 2) == dest + 2);
    check(call("WDpobjImAb4", dest, text + 6) == dest);
    rejects("fallback_libc_overlap", [&] { call("FM5NPnLqBc8", dest + 2, dest); });
    rejects("fallback_libc_write_denied", [&] { call("FM5NPnLqBc8", last, text); });
    rejects("fallback_libc_read_denied", [&] { call("KZm8HUIX2Rw", dest, last); });
    check(call("0nV21JjYCH8", dest, text, 1) == dest && bytes[dest - a + 2] == 'X');
    check(call("0nV21JjYCH8", dest, text, 6) == dest);
    for (unsigned i = 6; i < 12; ++i) check(!bytes[dest - a + i]);
    prepare();
    check(format(9, va) == 8);
    output(u"\u03a9X:0037%");
    prepare();
    check(format(5, va) == uint32_t(-1));
    output(u"\u03a9X:0");

    prepare();
    wide(fmt, u"%.*f:%+.3d");
    put(save + 40, 2, 8);
    put(save + 48, 0x4004000000000000ull, 8); // 2.5, first FP register
    check(format(16, va) == 9);
    output(u"2.50:+037");

    auto reject_format = [&](uint64_t args) {
        auto before = bytes;
        auto writes = memory.writes;
        try { format(32, args); }
        catch (const std::runtime_error&) {
            check(bytes == before && memory.writes == writes);
            return;
        }
        throw std::logic_error("unexpected vswprintf success");
    };
    prepare();
    reject_format(last - 7);
    put(va + 8, last + 1, 8);
    reject_format(va);
    prepare();
    wide(fmt, u"prefix%n");
    reject_format(va);

    // Direct swprintf passes the first three variadic words in RCX, R8, R9.
    // The stack starts with a return address, followed by eight-byte slots.
    auto direct = [&](const cpu::Registers& regs) { return services::guest_swprintf(memory, regs); };
    cpu::Registers regs{.rsp = overflow, .rdi = dest, .rsi = 7, .rdx = fmt,
                        .rcx = text, .r8 = 11, .r9 = 22};
    auto jump = [&] {
        bytes.fill(0xa5);
        wide(fmt, u"Jump %ls");
        wide(text, u"Ω");
    };
    jump();
    check(direct(regs) == 6);
    output(u"Jump Ω");
    jump();
    regs.rsi = 5;
    check(direct(regs) == UINT32_MAX);
    output(u"Jump");

    bytes.fill(0xa5);
    regs.rsi = 32;
    wide(fmt, u"%ls:%d:%d:%d:%ls");
    wide(text, u"Ω");
    put(overflow, 0xdeadbeef, 8);
    put(overflow + 8, 33, 8);
    put(overflow + 16, text, 8);
    check(direct(regs) == 12);
    output(u"Ω:11:22:33:Ω");

    regs.rsp = last - 7;
    rejects("fallback_format_read_denied", [&] { direct(regs); });
    jump();
    regs.rcx = last;
    rejects("fallback_format_read_denied", [&] { direct(regs); });
    regs.rcx = text;
    regs.rsp = overflow;
    wide(fmt, u"%ls %.2f");
    rejects("unsupported_swprintf_arguments", [&] { direct(regs); });
}
