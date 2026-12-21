#include "services/scoped_web_setters.hpp"

using namespace ps5;
namespace {
void check(bool ok, int line = __builtin_LINE()) {
    if (!ok) throw std::logic_error("web setters at " + std::to_string(line));
}
constexpr uint64_t base = 0x120000000, self = base + 8, input = base + 328, cloud = base + 128;
constexpr uint64_t pattern = 0x76543210fedcba01ull;
struct Memory final : cpu::GuestMemory {
    std::array<uint8_t, 336> data{};
    bool denied{};
    cpu::CopyResult read(uint64_t at, std::span<uint8_t> out) override {
        if (at - base > data.size() || out.size() > data.size() - (at - base))
            return cpu::CopyResult::unmapped;
        std::memcpy(out.data(), data.data() + (at - base), out.size());
        return cpu::CopyResult::ok;
    }
    cpu::CopyResult write(uint64_t at, std::span<const uint8_t> in) override {
        if (denied) return cpu::CopyResult::protected_access;
        if (at - base > data.size() || in.size() > data.size() - (at - base))
            return cpu::CopyResult::unmapped;
        std::memcpy(data.data() + (at - base), in.data(), in.size());
        return cpu::CopyResult::ok;
    }
    void put(uint64_t at, uint64_t word) {
        std::memcpy(data.data() + (at - base), &word, 8);
    }
};
}

int main() {
    Memory m;
    auto call = [&](std::string_view nid, uint64_t out, uint64_t in) {
        return services::scoped_web_setters(nid, m, {.rdi=out, .rsi=in});
    };
    auto reject = [&](std::string_view nid, uint64_t out, uint64_t in, std::string_view reason) {
        const auto before = m.data;
        try { (void)call(nid, out, in); }
        catch (const std::runtime_error& e) {
            check(e.what() == reason && m.data == before);
            return;
        }
        check(false);
    };
    auto field = [&](std::string_view nid, size_t offset, size_t width, uint64_t result,
                     bool indirect = false) {
        m.data.fill(0xab);
        m.put(input, pattern);
        m.put(self + 8, cloud);
        const auto arg = indirect ? pattern : input;
        auto expected = m.data;
        auto dst = expected.data() + ((indirect ? cloud : self) - base) + offset;
        std::memcpy(dst, &pattern, width);
        dst[width] = 1;
        check(call(nid, self, arg) == result && m.data == expected);
        m.denied = true;
        reject(nid, self, arg, "unwritable_web_setter_model");
        m.denied = false;
        reject(nid, UINT64_MAX, arg, "invalid_web_setter_address");
        if (indirect) {
            m.put(self + 8, 0);
            const auto before = m.data;
            check(call(nid, self, arg) == 0 && m.data == before);
        } else {
            reject(nid, self, input + 8, "unreadable_web_setter_value");
            reject(nid, input + 8 - width - offset, input, "unwritable_web_setter_model");
        }
    };
    for (auto nid : {"SyilEZ5n3wU", "+oqyRiwxW18"}) field(nid, 0x14, 4, uint32_t(pattern));
    for (auto nid : {"bCCKHTeKetw", "GzqrUd4brhA", "pBSgMrf0tnM"}) field(nid, 0x18, 4, uint32_t(pattern));
    for (auto nid : {"fqF2T3M8uxk", "puesPxZFDaQ"}) field(nid, 0x74, 4, uint32_t(pattern));
    field("SQMjAiGtsiI", 0x70, 4, uint32_t(pattern));
    field("63mPNKdUOZY", 0x78, 4, uint32_t(pattern));
    field("8C36kDPJiS0", 0x119, 1, 1);
    field("wJWqKZOj4Ts", 0x10, 8, pattern);
    field("vx4I6uMoiww", 0x28, 4, 0);
    field("m5DU6GnjSlo", 0x44, 4, 0);
    field("9KX8MktrvHA", 0x24, 4, 0, true);
    field("Uy+spyud5AY", 0x74, 4, 0, true);
    field("yU4-BCjWhHo", 0x84, 4, 0, true);
    for (auto nid : {"kWH76XkadNY", "cxh9Tu8zj+0"}) {
        m.put(self + 8, 0);
        check(call(nid, self, 0) == 0x80553502);
        m.put(self + 8, cloud);
        const auto before = m.data;
        check(call(nid, self, 0) == 0x80553503);
        check(call(nid, self, UINT64_MAX) == 0 && m.data == before);
        reject(nid, 0, input, "invalid_web_setter_address");
    }
    m.put(self + 0x11, pattern);
    check(call("wJWqKZOj4Ts", self, self + 0x11) == pattern);
    reject("unknown", self, input, "unsupported_web_setter");
}
