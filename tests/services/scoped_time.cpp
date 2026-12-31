#include "services/scoped_time.hpp"

#include <cstring>
#include <string>

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::runtime_error("scoped_time_test_failed line " + std::to_string(line));
}

struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 12288> bytes{};
    uint64_t denied = UINT64_MAX;
    cpu::CopyResult read(uint64_t address, std::span<uint8_t> out) override {
        if (address > bytes.size() || out.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), bytes.data() + address, out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t address, std::span<const uint8_t> in) override {
        if (address == denied) return cpu::CopyResult::protected_access;
        if (address > bytes.size() || in.size() > bytes.size() - address) return cpu::CopyResult::unmapped;
        std::memcpy(bytes.data() + address, in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    template<class T> T load(uint64_t address) {
        std::array<uint8_t, sizeof(T)> value{};
        check(read(address, value) == cpu::CopyResult::ok);
        return std::bit_cast<T>(value);
    }
};
}

int main() {
    Memory m;
    constexpr uint64_t timer = 16, error = 32, main_fs = 4096, child_fs = 8192;
    auto call = [&](std::string_view nid, uint64_t input = 16, uint64_t fs = 4096) {
        return services::scoped_time(nid, m, {.fs = fs, .rdi = input}, error);
    };
    const auto& [seconds, utc, local, ticks, make] = services::scoped_time_nids;
    check(make == "n7AepwR0s34");
    check(seconds == "wLlFkwG9UcQ" && utc == "1mecP7RgI2A" && local == "efhK-YSUYYQ" && ticks == "Cj+Fw5q1tUo");
    const auto before = call(seconds);
    check(before == m.load<uint64_t>(timer));
    const auto micros = call(ticks);
    const auto after = call(seconds, 0);
    check(before <= micros / 1000000 && micros / 1000000 <= after && before == m.load<uint64_t>(timer));
    check(!m.load<uint32_t>(error) && call(seconds, UINT64_MAX) == UINT64_MAX && m.load<uint32_t>(error) == 14);
    check(call(seconds, m.bytes.size()) == UINT64_MAX);
    check(!call(utc, 0) && !call(local, 0));

    using Fields = std::array<int32_t, 9>;
    auto convert = [&](std::string_view nid, int64_t stamp, uint64_t fs, Fields expected) {
        check(m.write(timer, std::bit_cast<std::array<uint8_t, 8>>(stamp)) == cpu::CopyResult::ok);
        const auto p = call(nid, timer, fs);
        check(p >= fs && p <= fs + 4096 - 64 && m.load<Fields>(p) == expected);
        check(!m.load<int64_t>(p + 40) && m.load<uint64_t>(p + 48) == p + 56);
        check(m.load<std::array<char, 4>>(p + 56) == std::array<char, 4>{'U','T','C',0});
        return p;
    };
    constexpr Fields epoch{0, 0, 0, 1, 0, 70, 4, 0, 0};
    constexpr Fields prior{59, 59, 23, 31, 11, 69, 3, 364, 0};
    constexpr Fields leap{0, 0, 0, 29, 1, 100, 2, 59, 0};
    const auto a = convert(utc, 0, main_fs, epoch);
    const auto b = convert(local, -1, main_fs, prior);
    const auto c = convert(utc, 951782400, child_fs, leap);
    check(a != b && m.load<Fields>(a) == epoch);
    check(convert(utc, -1, main_fs, prior) == a && m.load<Fields>(c) == leap);
    check(convert(local, 0, main_fs, epoch) == b && m.load<Fields>(a) == prior);
    auto reject = [&](uint64_t input, uint64_t fs, std::string_view reason) {
        const auto snapshot = m.bytes;
        try { call(utc, input, fs); }
        catch (const std::runtime_error& e) {
            check(reason == e.what() && snapshot == m.bytes);
            return;
        }
        throw std::runtime_error("missing_scoped_time_error");
    };
    reject(UINT64_MAX, main_fs, "scoped_time_read_denied");
    reject(timer, 0, "invalid_scoped_time_fs");
    reject(timer, m.bytes.size(), "scoped_time_write_denied");

    // Carry signed fields through a leap day and across the Unix epoch.
    constexpr uint64_t arg = 256;
    auto prepare = [&](Fields fields) {
        std::memset(m.bytes.data() + arg, 0xff, 57); // includes an invalid incoming zone pointer
        check(m.write(arg, std::bit_cast<std::array<uint8_t, 36>>(fields)) == cpu::CopyResult::ok);
        m.bytes[error] = 7;
    };
    prepare({60, -1, 24, 28, 13, 99, 55, 77, 1});
    // The caller keeps its timestamp beside the aligned calendar, then
    // compares it with mktime's result to find a UTC offset.
    check(m.write(arg + 40, std::bit_cast<std::array<uint8_t, 8>>(int64_t{951782400})) == cpu::CopyResult::ok);
    const auto before_make = m.bytes;
    check(call(make, arg, child_fs) == 951782400 && m.load<Fields>(arg) == leap);
    check(m.load<int64_t>(arg + 40) == 951782400);
    for (size_t i = sizeof(Fields); i <= 56; ++i) check(m.bytes[arg + i] == before_make[arg + i]);
    check(m.load<Fields>(c) == leap && m.load<uint64_t>(c + 48) == c + 56);
    // A nine-field object at the end of a mapping must need no extra storage.
    const auto end = m.bytes.size() - sizeof(Fields);
    check(m.write(end, std::bit_cast<std::array<uint8_t, 36>>(leap)) == cpu::CopyResult::ok);
    check(call(make, end) == 951782400 && m.load<Fields>(end) == leap && m.load<uint32_t>(error) == 7);
    check(call(make, b) == 0 && m.load<Fields>(b) == epoch && m.load<uint64_t>(b + 48) == b + 56);
    prepare({-1, 0, 0, 32, -1, 70, 0, 0, -1});
    check(call(make, arg) == UINT64_MAX && m.load<Fields>(arg) == prior && m.load<uint32_t>(error) == 7);

    prepare({0, 0, 0, 1, 12, INT32_MAX});
    const auto overflow = m.bytes;
    check(call(make, arg) == UINT64_MAX && overflow == m.bytes);
    prepare(epoch);
    const auto zone = child_fs + 0xff8;
    m.bytes[zone] = 'X';
    auto failed = [&](uint64_t input, uint64_t deny) {
        m.bytes[error] = 7;
        auto expected = m.bytes;
        expected[error] = 14;
        m.denied = deny;
        check(call(make, input, child_fs) == UINT64_MAX && m.bytes == expected);
        m.denied = UINT64_MAX;
    };
    failed(0, UINT64_MAX);
    failed(UINT64_MAX - 10, UINT64_MAX);
    failed(end + 1, UINT64_MAX);
    failed(zone - 32, UINT64_MAX);
    m.denied = zone;
    check(call(make, arg, child_fs) == 0 && m.bytes[zone] == 'X');
    m.denied = UINT64_MAX;
    failed(arg, arg);
}
