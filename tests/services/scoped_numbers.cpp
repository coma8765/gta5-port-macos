#include "services/scoped_numbers.hpp"

using namespace ps5;

namespace {
constexpr uint64_t input = 0x123456780000, output = 0x2000;
struct Memory final : cpu::GuestMemory {
    std::u16string_view text;
    uint64_t end{};
    unsigned writes{};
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
        if (addr != output || bytes.size() != 8) return cpu::CopyResult::unmapped;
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
}

int main() {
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
            services::scoped_numbers(nid, memory, {.rdi = src, .rsi = dest, .rdx = 10});
        } catch (const std::runtime_error& error) {
            if (error.what() == reason && !memory.writes) return;
            throw;
        }
        throw std::logic_error("unexpected conversion");
    };
    rejects("unsupported_scoped_numbers", input, output, "DAbZ-Vfu6lQ#A#B");
    rejects("scoped_numbers_read_denied", 0, output, u);
    rejects("scoped_numbers_read_denied", UINT64_MAX, output, u);
    for (auto dest : {output + 1, output + 8, UINT64_MAX})
        rejects("scoped_numbers_write_denied", input, dest, u);
    memory.text = u"1";
    rejects("scoped_numbers_read_denied", input, output, u);
    const std::u16string long_text(4096, u'0');
    memory.text = long_text;
    rejects("scoped_numbers_limit", input, output, u);
}
