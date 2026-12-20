#include "services/scoped_integer.hpp"

#include <algorithm>
#include <cstring>

using namespace ps5;
namespace {
constexpr uint64_t input = 0x123456780000, output = input + 4096, error = output + 8;
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("integer check " + std::to_string(line));
}
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 4108> bytes{};
    uint64_t denied{};
    cpu::CopyResult read(uint64_t addr, std::span<uint8_t> out) override {
        const auto i = addr - input;
        if (i > bytes.size() || out.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + i, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t addr, std::span<const uint8_t> data) override {
        if (addr == denied) return cpu::CopyResult::protected_access;
        const auto i = addr - input;
        if (i > bytes.size() || data.size() > bytes.size() - i) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + i, data.data(), data.size());
        return cpu::CopyResult::ok;
    }
    template<class T> T get(uint64_t at) const {
        T value;
        std::memcpy(&value, bytes.data() + (at - input), sizeof(value));
        return value;
    }
};
}

int main() {
    Memory m;
    constexpr uint32_t prior = 0xabababab;
    auto convert = [&](std::string_view id, std::string_view text, uint64_t base,
                       uint64_t expected, size_t consumed, uint32_t code = prior) {
        for (uint64_t dest : {output, uint64_t{0}}) {
            m.bytes.fill(0xab);
            std::copy(text.begin(), text.end(), m.bytes.begin());
            m.bytes[text.size()] = 0;
            const auto result = services::scoped_integer(id, m, {.rdi=input, .rsi=dest, .rdx=base}, error);
            check(result == expected && m.get<uint32_t>(error) == code);
            check(m.get<uint64_t>(output) == (dest ? input + consumed : 0xababababababababull));
        }
    };
    for (auto id : services::scoped_integer_nids) {
        const bool internal = id == "zlfEH8FmyUA" || id == "7pNKcscKrf8" || id == "q+9E0X3aWpU";
        const bool sign = id == "7pNKcscKrf8" || id == "VOBg+iNwB-4" || id == "mXlxhmLNMPg";
        convert(id, " \t+0X2a!", 0, 42, 7);
        convert(id, " -0xg", 16, 0, 0);
        convert(id, "- 1", 10, 0, 0);
        convert(id, "078", 0, 7, 2);
        convert(id, "-0B11", 2, 0, 2);
        convert(id, "0b11", 16, 0xb11, 4);
        convert(id, "zZ", 36, 1295, 2);
        convert(id, "-1", 0xffffffff0000000aull, UINT64_MAX, 2);
        for (int base : {-1, 1, 37}) convert(id, "42", uint64_t(base), 0, 0, internal ? prior : 22);
        if (sign) {
            convert(id, "-9223372036854775808", 10, uint64_t(INT64_MIN), 20);
            convert(id, "-9223372036854775809", 10, uint64_t(INT64_MIN), 20, 34);
            convert(id, "92233720368547758080!", 10, INT64_MAX, 20, 34);
        } else {
            convert(id, "18446744073709551615", 10, UINT64_MAX, 20);
            convert(id, "-18446744073709551615", 10, 1, 21);
            convert(id, "-18446744073709551616", 10, UINT64_MAX, 21, 34);
        }
    }
    auto reject = [&](std::string_view why, uint64_t src, uint64_t dst, uint32_t base) {
        const auto before = m.bytes;
        try { services::scoped_integer("mXlxhmLNMPg", m, {.rdi=src, .rsi=dst, .rdx=base}, error); }
        catch (const std::runtime_error& e) { check(e.what() == why && m.bytes == before); return; }
        throw std::logic_error("unexpected integer conversion");
    };
    m.bytes.fill('9');
    reject("scoped_integer_limit", input, output, 10);
    reject("scoped_integer_read_denied", 0, output, 10);
    reject("scoped_integer_read_denied", error + 3, output, 10);
    reject("scoped_integer_write_denied", input, UINT64_MAX, 37);
    reject("scoped_integer_overlap", input, error - 4, 37);
    m.denied = error;
    reject("scoped_errno_write_denied", input, output, 37);
    m.denied = output;
    reject("scoped_integer_write_denied", input, output, 37);
}
