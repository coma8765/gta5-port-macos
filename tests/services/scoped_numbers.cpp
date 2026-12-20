#include "services/scoped_numbers.hpp"
#include "services/scoped_split_math.hpp"

#include <limits>

using namespace ps5;

namespace {
constexpr uint64_t input = 0x123456780000, output = 0x2000;
struct Memory final : cpu::GuestMemory {
    std::u16string_view text;
    uint64_t end{};
    unsigned writes{};
    size_t width = 8;
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> bytes) override {
        const auto offset = addr - input;
        if (bytes.size() != 2 || offset % 2 || offset / 2 >= text.size()) return cpu::CopyResult::unmapped;
        const auto unit = text[offset / 2];
        bytes[0] = static_cast<uint8_t>(unit);
        bytes[1] = static_cast<uint8_t>(unit >> 8);
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> bytes) override {
        if (addr == output + 8) return cpu::CopyResult::protected_access;
        if (addr != output || bytes.size() != width) return cpu::CopyResult::unmapped;
        ++writes;
        end = 0;
        for (size_t i = 0; i < bytes.size(); ++i) end |= uint64_t{bytes[i]} << (8 * i);
        return cpu::CopyResult::ok;
    }
};

void check(std::string_view nid, std::u16string_view text, uint64_t base, uint64_t expected, size_t consumed) {
    Memory memory;
    const std::u16string terminated(text);
    memory.text = {terminated.c_str(), terminated.size() + 1};
    for (uint64_t dest : {uint64_t{0}, output}) {
        const auto result = services::scoped_numbers(nid, memory, {.rdi = input, .rsi = dest, .rdx = base});
        if (result != expected || memory.writes != (dest != 0) || (dest && memory.end != input + 2 * consumed))
            throw std::logic_error("incorrect conversion or guest end pointer");
    }
}

template<class T>
void check_split(std::string_view mod, std::string_view fraction, std::string_view scale) {
    Memory m;
    auto call = [&](std::string_view nid, T x, uint64_t arg = output) {
        return services::scoped_split(nid, m, {.rdi = arg, .rsi = UINT64_MAX}, x);
    };
    using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
    m.width = sizeof(T);
    if (call(mod, -3.75) != -0.75 || m.end != std::bit_cast<Bits>(T{-3}) ||
        !std::signbit(call(mod, -2)) || m.end != std::bit_cast<Bits>(T{-2}) ||
        call(mod, -0.5) != -0.5 || m.end != std::bit_cast<Bits>(-T{0}))
        throw std::logic_error("modf sign or output width");
    m.width = 4;
    if (call(fraction, -0.125) != -0.5 || m.end != uint32_t(-2) ||
        !std::signbit(call(fraction, -T{0})) || m.end || m.writes != 5 ||
        call(scale, 8, 0xabcd0000fffffffeull) != 2 || call(scale, 0.5, 4) != 8 || m.writes != 5)
        throw std::logic_error("frexp/ldexp exponent or output width");
    auto reject = [&](std::string_view nid, T x, uint64_t arg, std::string_view expected) {
        try { call(nid, x, arg); }
        catch (const std::runtime_error& error) {
            if (expected == error.what() && m.writes == 5) return;
            throw;
        }
        throw std::logic_error("split math unexpectedly succeeded");
    };
    for (auto addr : {uint64_t{0}, output + 8, UINT64_MAX})
        reject(fraction, 1, addr, "scoped_split_write_denied");
    reject(mod, 1, output + 8, "scoped_split_write_denied");
    reject(mod, std::numeric_limits<T>::infinity(), output, "unsupported_split_math_arguments");
    reject(scale, 1, 2048, "unsupported_split_math_result");
    reject(services::scoped_split_nids[sizeof(T) == 4 ? 0 : 1], 1, output, "unsupported_split_math_nid");
}

template<class T>
void check_float(T (*parse)(cpu::GuestMemory&, const cpu::Registers&), std::u16string_view text,
                 T expected, size_t consumed) {
    using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
    Memory memory;
    const std::u16string terminated(text);
    memory.text = {terminated.c_str(), terminated.size() + 1};
    for (uint64_t dest : {uint64_t{0}, output}) {
        errno = EDOM;
        const auto actual = parse(memory, {.rdi = input, .rsi = dest, .rdx = UINT64_MAX});
        if (errno != EDOM || std::bit_cast<Bits>(actual) != std::bit_cast<Bits>(expected) ||
            memory.writes != (dest != 0) || (dest && memory.end != input + 2 * consumed))
            throw std::logic_error("incorrect wide float or end pointer");
    }
}
}

int main() {
    check_split<double>("0WMHDb5Dt94", "kA-TdiOCsaY", "JrwFIMzKNr0");
    check_split<float>("3+UPM-9E6xY", "aaDMGGkXFxo", "kn0yiYeExgA");
    using services::scoped_wcstod;
    using services::scoped_wcstof;
    static_assert(services::wcstod_nid == "7-a7sBHeUQ8" && services::wcstof_nid == "7SXNu+0KBYQ");
    check_float(scoped_wcstod, u" \t-1.25e+2!", -125., 10);
    check_float(scoped_wcstof, u"+0X1.8p2!", 6.f, 8);
    check_float(scoped_wcstod, u"1.5\u0661", 1.5, 3);
    check_float(scoped_wcstof, u"\u300012", 0.f, 0);
    check_float(scoped_wcstod, u" -!", 0., 0);
    check_float(scoped_wcstof, u" -!", -0.f, 0);
    check_float(scoped_wcstof, u"-", 0.f, 0);
    check_float(scoped_wcstod, u"-0", -0., 2);
    check_float(scoped_wcstod, u"1e9999", std::bit_cast<double>(uint64_t{0x7ff0000000000000}), 6);
    check_float(scoped_wcstof, u"-1e-9999", -0.f, 8);
    check_float(scoped_wcstod, u"-NaN(10)!", std::bit_cast<double>(uint64_t{0xfff8000000000010}), 8);
    check_float(scoped_wcstof, u"nan(0x23)", std::bit_cast<float>(uint32_t{0x7fc00023}), 9);
    // Just above the float midpoint. Parsing as double first would round down.
    constexpr std::u16string_view midpoint = u"1.0000000596046447753906250001";
    check_float(scoped_wcstof, midpoint, 0x1.000002p0f, midpoint.size());
    check_float(scoped_wcstod, std::u16string(4095, u'0'), 0., 4095);
    constexpr std::string_view u = "DAbZ-Vfu6lQ";
    for (auto nid : {"d3dMyWORw8A", "34nH7v2xvNQ"}) {
        check(nid, u"  -42xyz", 10, uint64_t(-42), 5);
        check(nid, u"- 1", 10, UINT64_MAX, 3);
        check(nid, u"+\t-1", 10, INT64_MAX, 4);
        check(nid, u" - -1", 10, uint64_t(INT64_MIN), 5);
        check(nid, u"-9223372036854775808", 10, uint64_t(INT64_MIN), 20);
        check(nid, u"-9223372036854775809!", 10, uint64_t(INT64_MIN), 20);
        check(nid, u"9223372036854775808", 10, INT64_MAX, 19);
        check(nid, u"1844674407370955161600!", 10, INT64_MAX, 22);
    }
    check(u, u"-18446744073709551615!", 10, 1, 21);
    check(u, u"-18446744073709551616!", 10, UINT64_MAX, 21);
    check(u, u"0xffffffffffffffff", 0, UINT64_MAX, 18);
    check(u, u"-0x10000000000000000!", 16, UINT64_MAX, 20);
    check(u, u"- 1", 10, 0, 0);
    for (auto nid : services::scoped_numbers_nids) {
        check(nid, u"", 10, 0, 0);
        check(nid, u" \t-!", 10, 0, 0);
        check(nid, u"\u300012", 10, 0, 0);
        check(nid, u"12\u0661", 10, 12, 2);
        check(nid, u" -0x", 16, 0, 0);
        check(nid, u"0Xg", 0, 0, 0);
        check(nid, u"0X1f!", 0, 31, 4);
        check(nid, u"078", 0, 7, 2);
        check(nid, u"zZ", 36, 1295, 2);
        check(nid, u" -0b101", 0, 0, 3);
        check(nid, u"0b101", 2, 0, 1);
        check(nid, u"0b101", 16, 0xb101, 5);
        check(nid, u"101", 2, 5, 3);
        check(nid, u"10", 0xffffffff0000000aULL, 10, 2);
        for (int base : {-1, 1, 37}) check(nid, u"10", uint64_t(base), 0, 0);
    }
    check(u, std::u16string(4095, u'9'), 10, UINT64_MAX, 4095);
    Memory memory;
    memory.text = {u"1", 2};
    auto rejects = [&](std::string_view reason, uint64_t src, uint64_t dest, std::string_view nid) {
        try {
            const cpu::Registers r{.rdi = src, .rsi = dest, .rdx = 10};
            if (nid == services::wcstod_nid) scoped_wcstod(memory, r);
            else if (nid == services::wcstof_nid) scoped_wcstof(memory, r);
            else services::scoped_numbers(nid, memory, r);
        } catch (const std::runtime_error& error) {
            if (error.what() == reason && !memory.writes) return;
            throw;
        }
        throw std::logic_error("unexpected conversion");
    };
    rejects("unsupported_scoped_numbers", input, output, "DAbZ-Vfu6lQ#A#B");
    const std::u16string long_text(4096, u'0');
    for (auto nid : {u, services::wcstod_nid, services::wcstof_nid}) {
        memory.text = {u"1", 2};
        rejects("scoped_numbers_read_denied", 0, output, nid);
        rejects("scoped_numbers_read_denied", UINT64_MAX, output, nid);
        for (auto dest : {output + 1, output + 8, UINT64_MAX})
            rejects("scoped_numbers_write_denied", input, dest, nid);
        memory.text = u"1";
        rejects("scoped_numbers_read_denied", input, output, nid);
        memory.text = long_text;
        rejects("scoped_numbers_limit", input, output, nid);
    }
}
